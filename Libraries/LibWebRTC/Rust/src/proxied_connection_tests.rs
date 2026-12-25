/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! Whole peer connections behind a proxy, which has a network inside it.

use std::net::{SocketAddr, SocketAddrV4};
use std::sync::Once;
use std::sync::atomic::AtomicUsize;

use async_trait::async_trait;
use libipc_rust::EndpointMessage;
use webrtc::api::APIBuilder;
use webrtc::api::setting_engine::SettingEngine;
use webrtc::ice::mdns::MulticastDnsMode;
use webrtc::ice::network_type::NetworkType;
use webrtc::ice_transport::ice_connection_state::RTCIceConnectionState;
use webrtc::mdns;
use webrtc::peer_connection::offer_answer_options::RTCOfferOptions;
use webrtc::util::vnet::net::{Net, SocketProvider};
use webrtc::util::{self, Conn};

use super::tests::{command, decode, new_state, post};
use super::*;
use crate::ipc::ClientMessage;
use crate::proxy::fake_proxy::{FakeProxy, Route, STUN_SERVER, Seen};
use crate::proxy::{Command, LocalAddresses};
use crate::socket_provider_tests::{candidates, describe, run_test_without_sockets, start_turn_server};

/// On the network of a user whose route is direct.
const HERE: Ipv4Addr = Ipv4Addr::new(192, 0, 2, 7);
const EXIT: Ipv4Addr = Ipv4Addr::new(198, 51, 100, 4);
const OTHER_EXIT: Ipv4Addr = Ipv4Addr::new(198, 51, 100, 5);
const SERVER: Ipv4Addr = Ipv4Addr::new(203, 0, 113, 9);

/// The multicast sockets of one helper. There is one provider for the whole process, and so for every test in it, but
/// each test has proxies and users of its own. So the provider asks the task that it runs on, which is the one that
/// makes an offer, or takes one with candidates in it.
struct Multicast {
    sockets: MulticastSockets,
    receive_count: AtomicUsize,
    failure_count: AtomicUsize,
}

tokio::task_local! {
    static MULTICAST: Arc<Multicast>;
}

impl Multicast {
    fn new(proxy: &Arc<ProxyClient>) -> Arc<Self> {
        static PROVIDER: Once = Once::new();
        PROVIDER.call_once(|| mdns::conn::set_socket_provider(Arc::new(MulticastOfTheTask)));

        Arc::new(Self {
            sockets: MulticastSockets(proxy.clone()),
            receive_count: AtomicUsize::new(0),
            failure_count: AtomicUsize::new(0),
        })
    }
}

struct MulticastOfTheTask;

impl mdns::conn::SocketProvider for MulticastOfTheTask {
    fn open(&self) -> Result<Arc<dyn Conn + Send + Sync>, mdns::Error> {
        let multicast = MULTICAST
            .try_with(Arc::clone)
            .map_err(|_| mdns::Error::ErrJoiningMulticastGroup)?;
        let socket = multicast.sockets.open()?;
        Ok(Arc::new(CountedSocket { multicast, socket }))
    }

    fn local_addr_for(&self, peer: SocketAddr) -> Result<SocketAddr, mdns::Error> {
        // This isn't asked on the task of a test. Both ends of these calls have the same address.
        Ok(peer)
    }
}

struct CountedSocket {
    multicast: Arc<Multicast>,
    socket: Arc<dyn Conn + Send + Sync>,
}

#[async_trait]
impl Conn for CountedSocket {
    async fn connect(&self, address: SocketAddr) -> util::Result<()> {
        self.socket.connect(address).await
    }

    async fn recv(&self, buffer: &mut [u8]) -> util::Result<usize> {
        self.socket.recv(buffer).await
    }

    async fn recv_from(&self, buffer: &mut [u8]) -> util::Result<(usize, SocketAddr)> {
        self.multicast.receive_count.fetch_add(1, Ordering::SeqCst);
        self.socket.recv_from(buffer).await.inspect_err(|_| {
            self.multicast.failure_count.fetch_add(1, Ordering::SeqCst);
        })
    }

    async fn send(&self, data: &[u8]) -> util::Result<usize> {
        self.socket.send(data).await
    }

    async fn send_to(&self, data: &[u8], target: SocketAddr) -> util::Result<usize> {
        self.socket.send_to(data, target).await
    }

    fn local_addr(&self) -> util::Result<SocketAddr> {
        self.socket.local_addr()
    }

    fn remote_addr(&self) -> Option<SocketAddr> {
        self.socket.remote_addr()
    }

    async fn close(&self) -> util::Result<()> {
        self.socket.close().await
    }

    fn as_any(&self) -> &(dyn std::any::Any + Send + Sync) {
        self
    }
}

/// Waits for what comes within a few seconds, unless other programs keep the machine busy.
async fn soon<T>(future: impl Future<Output = T>) -> T {
    tokio::time::timeout(Duration::from_secs(30), future)
        .await
        .expect("this takes too long")
}

fn configuration(urls: &[&str], ice_transport_policy: &str, host_candidates: &str) -> String {
    serde_json::json!({
        "ice_servers": [{ "urls": urls, "username": "user", "credential": "password" }],
        "ice_transport_policy": ice_transport_policy,
        "bundle_policy": "balanced",
        "ice_candidate_pool_size": 0,
        "host_candidates": host_candidates,
    })
    .to_string()
}

/// What the service has for one renderer, without the loop that takes its messages.
struct Helper {
    proxy: Arc<ProxyClient>,
    state: Arc<State>,
    multicast: Arc<Multicast>,
    _renderer: Transport,
}

impl Helper {
    fn new(proxy: &FakeProxy, user: &str) -> Self {
        let proxy = proxy.client(user);
        let (state, renderer) = new_state(NetworkAccess::ThroughProxy(proxy.clone()));
        Self {
            multicast: Multicast::new(&proxy),
            proxy,
            state,
            _renderer: renderer,
        }
    }

    /// Whatever makes an ICE agent has to run in this.
    async fn run<T>(&self, future: impl Future<Output = T>) -> T {
        MULTICAST.scope(self.multicast.clone(), future).await
    }

    async fn create(&self, pc_id: u64, configuration: String) -> Arc<RTCPeerConnection> {
        let configuration = configuration.into();
        command(&self.state, Server::CreatePeerConnection { pc_id, configuration }).await;
        find_pc(&self.state, pc_id).await.unwrap()
    }

    /// Makes an offer with every candidate in it.
    async fn offer(&self, pc: &RTCPeerConnection) -> RTCSessionDescription {
        soon(self.run(async { describe(pc, pc.create_offer(None).await.unwrap()).await })).await
    }

    fn sockets(&self) -> Arc<ProxySockets> {
        ProxySockets::new(self.proxy.clone(), LocalAddresses::default(), &mut Vec::new())
    }
}

/// One end of a call.
struct End {
    helper: Helper,
    pc: Arc<RTCPeerConnection>,
}

impl End {
    async fn new(proxy: &FakeProxy, user: &str, configuration: String) -> Self {
        let helper = Helper::new(proxy, user);
        let pc = helper.create(1, configuration).await;
        Self { helper, pc }
    }

    /// Doesn't come from the service, so that it takes seconds and not half a minute until it gives a connection up.
    async fn that_soon_gives_up(proxy: &FakeProxy, user: &str) -> Self {
        let helper = Helper::new(proxy, user);
        let local_addresses = helper.proxy.local_addresses().await.unwrap();
        let sockets = ProxySockets::new(helper.proxy.clone(), local_addresses, &mut Vec::new());
        let mut settings = SettingEngine::default();
        settings.set_vnet(Some(Arc::new(Net::Custom(sockets))));
        settings.set_network_types(vec![NetworkType::Udp4]);
        settings.set_ice_multicast_dns_mode(MulticastDnsMode::Disabled);
        let (disconnected, failed) = (Duration::from_secs(1), Duration::from_secs(1));
        settings.set_ice_timeouts(Some(disconnected), Some(failed), Some(Duration::from_millis(100)));
        let api = APIBuilder::new().with_setting_engine(settings).build();
        let pc = api.new_peer_connection(RTCConfiguration::default()).await.unwrap();
        Self {
            helper,
            pc: Arc::new(pc),
        }
    }

    async fn close(self) {
        command(&self.helper.state, Server::ClosePeerConnection { pc_id: 1 }).await;
    }
}

/// Makes a call that says something in each direction. Returns the offer and the answer, with the candidates in them.
///
/// `multicast_counts` is how many of the ends have multicast DNS, of the caller alone and of both.
async fn call(
    proxy: &FakeProxy,
    caller: &End,
    callee: &End,
    multicast_counts: [usize; 2],
) -> [RTCSessionDescription; 2] {
    let (sender, mut said) = mpsc::unbounded_channel();
    let said_to_callee = sender.clone();
    callee.pc.on_data_channel(Box::new(move |channel| {
        let said_to_callee = said_to_callee.clone();
        let answering = Arc::downgrade(&channel);
        channel.on_message(Box::new(move |message| {
            let _ = said_to_callee.send(message.data);
            let answering = answering.upgrade();
            Box::pin(async move {
                answering.unwrap().send_text("and back").await.unwrap();
            })
        }));
        Box::pin(async {})
    }));
    let channel = caller.pc.create_data_channel("talk", None).await.unwrap();
    channel.on_message(Box::new(move |message| {
        let _ = sender.send(message.data);
        Box::pin(async {})
    }));
    let opened = Arc::downgrade(&channel);
    channel.on_open(Box::new(move || {
        Box::pin(async move {
            opened.upgrade().unwrap().send_text("there").await.unwrap();
        })
    }));

    // Whoever asks the local network for a name asks again only after a second, so the other end has to listen by then.
    let offer = caller.helper.offer(&caller.pc).await;
    proxy
        .wait_for(|network| network.multicast_count() == multicast_counts[0])
        .await;
    let answer = async {
        callee.pc.set_remote_description(offer.clone()).await.unwrap();
        describe(&callee.pc, callee.pc.create_answer(None).await.unwrap()).await
    };
    let answer = soon(callee.helper.run(answer)).await;
    proxy
        .wait_for(|network| network.multicast_count() == multicast_counts[1])
        .await;
    caller.pc.set_remote_description(answer.clone()).await.unwrap();

    assert_eq!(soon(said.recv()).await.unwrap(), "there");
    assert_eq!(soon(said.recv()).await.unwrap(), "and back");
    [offer, answer]
}

/// The types and addresses of the candidates, with "NAME.local" for every name that hides one.
fn shown(description: &RTCSessionDescription) -> Vec<(String, String)> {
    let hide = |(kind, address): (String, String)| match address.strip_suffix(".local") {
        Some(name) if name.len() == 36 => (kind, "NAME.local".to_owned()),
        _ => (kind, address),
    };
    candidates(description).into_iter().map(hide).collect()
}

fn candidate(kind: &str, address: impl ToString) -> (String, String) {
    (kind.to_owned(), address.to_string())
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn two_on_a_local_network_meet_by_name() {
    let proxy = FakeProxy::start(&[("here", Route::Direct(HERE))]);
    let configuration = configuration(&[], "all", "obfuscated");
    let caller = End::new(&proxy, "here", configuration.clone()).await;
    let callee = End::new(&proxy, "here", configuration).await;
    for description in call(&proxy, &caller, &callee, [1, 2]).await {
        assert_eq!(shown(&description), [candidate("host", "NAME.local")]);
    }
    caller.close().await;
    callee.close().await;
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_proxied_connection_meets_a_public_server() {
    let proxy = FakeProxy::start(&[("proxied", Route::Proxied(EXIT)), ("server", Route::Direct(SERVER))]);
    let configuration = configuration(&[], "all", "exposed");
    let caller = End::new(&proxy, "proxied", configuration.clone()).await;
    let callee = End::new(&proxy, "server", configuration).await;
    let [offer, answer] = call(&proxy, &caller, &callee, [0, 1]).await;
    // Nobody answers for this name. The server hears of the exit's address from the first check.
    assert_eq!(shown(&offer), [candidate("host", "NAME.local")]);
    assert_eq!(shown(&answer), [candidate("host", SERVER)]);
    assert!(!proxy.seen("proxied").contains(&Seen::Multicast));
    caller.close().await;
    callee.close().await;
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn two_proxied_connections_meet_with_stun() {
    let proxy = FakeProxy::start(&[("proxied", Route::Proxied(EXIT)), ("other", Route::Proxied(OTHER_EXIT))]);
    let configuration = configuration(&["stun:stun.test:3478"], "all", "obfuscated");
    let caller = End::new(&proxy, "proxied", configuration.clone()).await;
    let callee = End::new(&proxy, "other", configuration).await;
    let [offer, answer] = call(&proxy, &caller, &callee, [0, 0]).await;
    for (description, exit) in [(offer, EXIT), (answer, OTHER_EXIT)] {
        assert_eq!(
            shown(&description),
            [candidate("host", "NAME.local"), candidate("srflx", exit)]
        );
    }
    caller.close().await;
    callee.close().await;
}

/// Starts a TURN server at turn.test:3478, which is the user "server" of the proxy.
async fn start_turn_server_behind(proxy: &FakeProxy) -> webrtc::turn::server::Server {
    let net = Arc::new(Net::Custom(Helper::new(proxy, "server").sockets()));
    let conn = net.bind((Ipv4Addr::UNSPECIFIED, 0).into()).await.unwrap();
    let port = conn.local_addr().unwrap().port();
    proxy.add_name("turn.test:3478", SocketAddrV4::new(SERVER, port));
    start_turn_server(net, conn, SERVER).await
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn two_proxied_connections_meet_at_a_turn_server() {
    let proxy = FakeProxy::start(&[
        ("proxied", Route::Proxied(EXIT)),
        ("other", Route::Proxied(OTHER_EXIT)),
        ("server", Route::Direct(SERVER)),
    ]);
    let _turn_server = start_turn_server_behind(&proxy).await;
    let configuration = configuration(&["turn:turn.test:3478"], "relay", "obfuscated");
    let caller = End::new(&proxy, "proxied", configuration.clone()).await;
    let callee = End::new(&proxy, "other", configuration).await;
    for description in call(&proxy, &caller, &callee, [0, 0]).await {
        assert_eq!(shown(&description), [candidate("relay", SERVER)]);
    }
    // All of it goes by way of the server, whose name is up to the proxy.
    let at_the_server = Seen::Sent("turn.test:3478".to_owned());
    for user in ["proxied", "other"] {
        let mut seen = proxy.seen(user);
        seen.retain(|seen| matches!(seen, Seen::Sent(_)) && *seen != at_the_server);
        assert_eq!(seen, []);
    }
    caller.close().await;
    callee.close().await;
    proxy
        .wait_for(|network| network.connection_count("proxied") + network.connection_count("other") == 0)
        .await;
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_new_route_ends_every_socket() {
    let proxy = FakeProxy::start(&[("here", Route::Direct(HERE))]);
    let configuration = configuration(&[], "all", "exposed");
    let caller = End::new(&proxy, "here", configuration.clone()).await;
    let callee = End::new(&proxy, "here", configuration.clone()).await;
    call(&proxy, &caller, &callee, [1, 2]).await;
    let sockets = caller.helper.sockets();
    let socket = sockets.bind((HERE, 0).into()).await.unwrap();

    proxy.set_route("here", Route::Proxied(EXIT));
    soon(socket.recv_from(&mut [0; 100])).await.unwrap_err();
    socket.send_to(b"abc", STUN_SERVER.into()).await.unwrap();
    // What this machine's address was is of no use any more.
    sockets.bind((HERE, 0).into()).await.err().unwrap();
    for end in [&caller, &callee] {
        let multicast = &end.helper.multicast;
        soon(async {
            while multicast.failure_count.load(Ordering::SeqCst) == 0 {
                tokio::time::sleep(Duration::from_millis(5)).await;
            }
        })
        .await;
        // Nobody reads from it again, which would fail at once, and over and over.
        let receive_count = multicast.receive_count.load(Ordering::SeqCst);
        tokio::time::sleep(Duration::from_millis(200)).await;
        assert_eq!(multicast.receive_count.load(Ordering::SeqCst), receive_count);
    }

    let seen_before = proxy.seen("here").len();
    let pc = caller.helper.create(2, configuration).await;
    pc.create_data_channel("test", None).await.unwrap();
    let offer = caller.helper.offer(&pc).await;
    assert_eq!(shown(&offer), [candidate("host", "NAME.local")]);
    assert!(!proxy.seen("here")[seen_before..].contains(&Seen::Multicast));
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_restart_of_ice_brings_the_data_channels_back() {
    let proxy = FakeProxy::start(&[("here", Route::Direct(HERE))]);
    let caller = End::that_soon_gives_up(&proxy, "here").await;
    let callee = End::that_soon_gives_up(&proxy, "here").await;
    call(&proxy, &caller, &callee, [0, 0]).await;

    proxy.set_route("here", Route::Off);
    for end in [&caller, &callee] {
        soon(async {
            while end.pc.ice_connection_state() != RTCIceConnectionState::Failed {
                tokio::time::sleep(Duration::from_millis(5)).await;
            }
        })
        .await;
    }

    // ICE has closed its sockets by now. SCTP would end for good at an error in sending, so it gets the time to send.
    let (sender, mut said) = mpsc::unbounded_channel();
    let channel = caller.pc.create_data_channel("more", None).await.unwrap();
    channel.on_message(Box::new(move |message| {
        let _ = sender.send(message.data);
        Box::pin(async {})
    }));
    channel.send_text("still there?").await.unwrap();
    tokio::time::sleep(Duration::from_millis(100)).await;

    proxy.set_route("here", Route::Direct(HERE));
    let restart = RTCOfferOptions {
        ice_restart: true,
        ..Default::default()
    };
    let offer = caller.pc.create_offer(Some(restart)).await.unwrap();
    let offer = soon(describe(&caller.pc, offer)).await;
    callee.pc.set_remote_description(offer).await.unwrap();
    let answer = callee.pc.create_answer(None).await.unwrap();
    let answer = soon(describe(&callee.pc, answer)).await;
    caller.pc.set_remote_description(answer).await.unwrap();
    assert_eq!(soon(said.recv()).await.unwrap(), "and back");
    caller.pc.close().await.unwrap();
    callee.pc.close().await.unwrap();
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_closed_connection_leaves_no_socket_open() {
    let proxy = FakeProxy::start(&[("here", Route::Direct(HERE))]);
    let configuration = configuration(&["stun:stun.test:3478"], "all", "obfuscated");
    let helper = Helper::new(&proxy, "here");
    let pc = helper.create(1, configuration.clone()).await;
    pc.create_data_channel("test", None).await.unwrap();
    let offer = helper.offer(&pc).await;
    assert_eq!(
        shown(&offer),
        [candidate("host", "NAME.local"), candidate("srflx", HERE)]
    );
    // One for each candidate, and one for multicast DNS
    proxy.wait_for(|network| network.connection_count("here") == 3).await;
    command(&helper.state, Server::ClosePeerConnection { pc_id: 1 }).await;
    proxy.wait_for(|network| network.connection_count("here") == 0).await;

    // The proxy may take longer to open a socket than the page keeps the connection.
    proxy.hold_answers("here", Some(Command::Udp));
    let pc = helper.create(2, configuration).await;
    pc.create_data_channel("test", None).await.unwrap();
    helper
        .run(async {
            let offer = pc.create_offer(None).await.unwrap();
            pc.set_local_description(offer).await.unwrap();
        })
        .await;
    proxy.wait_for(|network| network.connection_count("here") == 3).await;
    command(&helper.state, Server::ClosePeerConnection { pc_id: 2 }).await;
    proxy.hold_answers("here", None);
    proxy.wait_for(|network| network.connection_count("here") == 0).await;
}

/// The whole service, with a renderer that has a page.
struct Service {
    renderer: Arc<Transport>,
    received: mpsc::UnboundedReceiver<Result<ClientMessage, Message>>,
    events: Vec<ClientMessage>,
    task: tokio::task::JoinHandle<Result<()>>,
}

/// What a page can learn from a peer connection that gathers candidates.
struct Page {
    candidates: Vec<String>,
    sdp: String,
    stats: String,
}

impl Service {
    fn start<Run>(run: impl FnOnce(Transport) -> Run) -> Self
    where
        Run: Future<Output = Result<()>> + Send + 'static,
    {
        let (service, renderer) = crate::ipc::create_paired_transports().unwrap();
        let task = tokio::spawn(run(service));
        let renderer = Arc::new(renderer);
        let (sender, received) = mpsc::unbounded_channel();
        // NB: Not a task, because the runtime would wait for one that blocks, also after the test failed.
        std::thread::spawn({
            let renderer = renderer.clone();
            move || {
                while renderer
                    .receive()
                    .is_some_and(|message| sender.send(decode(message)).is_ok())
                {}
            }
        });
        Self {
            renderer,
            received,
            events: Vec::new(),
            task,
        }
    }

    fn behind(proxy: &Arc<ProxyClient>) -> Self {
        let network_access = NetworkAccess::ThroughProxy(proxy.clone());
        let multicast = Multicast::new(proxy);
        Self::start(|transport| MULTICAST.scope(multicast, serve(transport, network_access)))
    }

    /// Waits for an answer, and keeps the events that come before it.
    async fn ask<M: EndpointMessage>(&mut self, message: M) -> Message {
        post(&self.renderer, message);
        loop {
            match soon(self.received.recv()).await.expect("the service hung up") {
                Ok(event) => self.events.push(event),
                Err(answer) => return answer,
            }
        }
    }

    async fn create(&mut self, configuration: String) {
        let configuration = configuration.into();
        let answer = self
            .ask(Server::CreatePeerConnection {
                pc_id: 1,
                configuration,
            })
            .await;
        let Message::CreatePeerConnectionResponse(answer) = answer else {
            panic!("expected to hear of the peer connection");
        };
        assert_eq!(to_string(answer.error), "");
    }

    async fn gather(&mut self, configuration: String) -> Page {
        self.create(configuration).await;
        post(
            &self.renderer,
            Server::AddDataChannel {
                pc_id: 1,
                channel_id: 1,
                label: "test".to_owned().into(),
                ordered: true,
                max_packet_life_time: None,
                max_retransmits: None,
                protocol: String::new().into(),
                negotiated: false,
                id: None,
            },
        );
        let offer = Server::CreateOffer {
            pc_id: 1,
            ice_restart: false,
        };
        let Message::CreateOfferResponse(offer) = self.ask(offer).await else {
            panic!("expected an offer");
        };
        assert!(offer.error.is_none());
        let description = Server::SetLocalDescription {
            pc_id: 1,
            sdp_type: offer.sdp_type,
            sdp: offer.sdp.clone(),
            is_modified: false,
        };
        let Message::SetLocalDescriptionResponse(answer) = self.ask(description).await else {
            panic!("expected to hear of the description");
        };
        assert!(answer.error.is_none());

        let mut candidates = Vec::new();
        let mut events = std::mem::take(&mut self.events).into_iter();
        loop {
            let event = match events.next() {
                Some(event) => event,
                None => match soon(self.received.recv()).await.expect("the service hung up") {
                    Ok(event) => event,
                    Err(_) => panic!("an answer that nobody waits for"),
                },
            };
            match event {
                ClientMessage::OnIceCandidate(event) => match event.candidate {
                    Some(candidate) => candidates.push(to_string(candidate)),
                    None => break,
                },
                ClientMessage::ResolveHost(_) => panic!("names are for the proxy to look up"),
                _ => {}
            }
        }
        let Message::GetStatsResponse(stats) = self.ask(Server::GetStats { pc_id: 1 }).await else {
            panic!("expected statistics");
        };
        Page {
            candidates,
            sdp: to_string(offer.sdp),
            stats: to_string(stats.reports),
        }
    }

    /// The renderer goes away, and the service with it.
    async fn end(self) {
        self.renderer.close();
        soon(self.task).await.unwrap().unwrap();
    }
}

/// See [`run_test_without_sockets()`]. This also finds a peer connection that lists the interfaces of the machine.
fn run_without_sockets(name: &str, test: impl Future<Output = ()>) {
    run_test_without_sockets(module_path!(), name, test);
}

#[test]
fn a_proxied_connection_shows_no_address_of_this_machine() {
    run_without_sockets("a_proxied_connection_shows_no_address_of_this_machine", async {
        let proxy = FakeProxy::start(&[("proxied", Route::Proxied(EXIT))]);
        let mut service = Service::behind(&proxy.client("proxied"));
        // A page that may use the microphone gets the addresses of the interfaces, if it is a direct route.
        let page = service
            .gather(configuration(&["stun:stun.test:3478"], "all", "exposed"))
            .await;
        let mut kinds = page.candidates.iter().map(|candidate| {
            let fields = candidate.split(' ').collect::<Vec<_>>();
            (fields[7], fields[4], fields[8..].join(" "))
        });
        let (host, srflx) = (kinds.next().unwrap(), kinds.next().unwrap());
        assert_eq!(kinds.next(), None);
        assert!(host.0 == "host" && host.1.ends_with(".local"), "{host:?}");
        assert_eq!((srflx.0, srflx.1), ("srflx", &*EXIT.to_string()));
        assert!(srflx.2.starts_with("raddr 0.0.0.0 "), "{srflx:?}");
        assert!(page.stats.contains(host.1), "{}", page.stats);
        // Neither are what the proxy made up for this machine, and what stands for the name of the STUN server.
        for text in [&page.candidates.join("\n"), &page.sdp, &page.stats] {
            assert!(!text.contains("198.18.") && !text.contains("198.19."), "{text}");
        }

        let mut seen = proxy.seen("proxied");
        assert_eq!(seen.remove(0), Seen::Interfaces);
        seen.sort_by_key(|seen| format!("{seen:?}"));
        assert_eq!(
            seen,
            [
                Seen::Bind(SocketAddrV4::new(Ipv4Addr::UNSPECIFIED, 0)),
                Seen::Bind(SocketAddrV4::new(Ipv4Addr::new(198, 18, 0, 1), 0)),
                Seen::Sent("stun.test:3478".to_owned()),
            ]
        );
        service.end().await;
    });
}

#[test]
fn a_connection_without_a_network_gathers_nothing() {
    run_without_sockets("a_connection_without_a_network_gathers_nothing", async {
        let proxy = FakeProxy::start(&[("off", Route::Off)]);
        let nowhere = ProxyClient::new("/nowhere".into(), "work:secret").unwrap();
        for mut service in [
            Service::start(|transport| serve(transport, NetworkAccess::Denied)),
            Service::behind(&proxy.client("off")),
            Service::behind(&nowhere),
        ] {
            let page = service
                .gather(configuration(&["stun:stun.test:3478"], "all", "exposed"))
                .await;
            assert_eq!(page.candidates, [""; 0]);
            service.end().await;
        }
        assert_eq!(proxy.seen("off"), [Seen::Interfaces]);
    });
}

#[test]
fn the_service_takes_its_multicast_sockets_from_the_proxy() {
    run_without_sockets("the_service_takes_its_multicast_sockets_from_the_proxy", async {
        let proxy = FakeProxy::start(&[("here", Route::Direct(HERE))]);
        let network_access = NetworkAccess::ThroughProxy(proxy.client("here"));
        let mut service = Service::start(|transport| run(transport, network_access));
        let page = service.gather(configuration(&[], "all", "exposed")).await;
        assert_eq!(page.candidates.len(), 1);
        assert!(page.candidates[0].contains(&HERE.to_string()));
        proxy.wait_for(|network| network.multicast_count() == 1).await;
        service.end().await;
    });
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_turn_server_hears_that_the_service_ends() {
    let proxy = FakeProxy::start(&[("proxied", Route::Proxied(EXIT)), ("server", Route::Direct(SERVER))]);
    let _turn_server = start_turn_server_behind(&proxy).await;
    let client = proxy.client("proxied");
    let (network_access, multicast) = (NetworkAccess::ThroughProxy(client.clone()), Multicast::new(&client));
    // The process of the helper ends with its runtime. This one has a single thread, so that nothing gets a turn that
    // isn't waited for.
    let mut service = Service::start(|transport| async move {
        let run = move || {
            let runtime = tokio::runtime::Builder::new_current_thread().enable_all().build();
            let service = serve(transport, network_access);
            runtime.unwrap().block_on(MULTICAST.scope(multicast, service))
        };
        tokio::task::spawn_blocking(run).await.unwrap()
    });
    let page = service
        .gather(configuration(&["turn:turn.test:3478"], "relay", "obfuscated"))
        .await;
    assert_eq!(page.candidates.len(), 1);
    // Its own socket, and the one of the relay
    proxy.wait_for(|network| network.connection_count("server") == 2).await;
    let started = std::time::Instant::now();
    service.end().await;
    let elapsed = started.elapsed();
    assert!(elapsed < TEARDOWN_TIMEOUT, "the service took {elapsed:?} to end");
    // This server closes its own socket too once a relay is given back.
    proxy.wait_for(|network| network.connection_count("server") == 0).await;
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn synchronous_requests_do_not_wait_for_the_proxy() {
    let proxy = FakeProxy::start(&[("here", Route::Direct(HERE))]);
    proxy.hold_answers("here", Some(Command::Interfaces));
    let mut service = Service::behind(&proxy.client("here"));
    let started = std::time::Instant::now();
    // Without an ICE server, so that there is no host lookup that would have the service go on meanwhile.
    service.create(configuration(&[], "all", "exposed")).await;
    proxy
        .wait_for(|network| network.seen("here").contains(&Seen::Interfaces))
        .await;
    let answer = service.ask(Server::GetSenderSsrc { sender_id: 1 }).await;
    assert!(matches!(answer, Message::GetSenderSsrcResponse(_)));
    let elapsed = started.elapsed();
    assert!(
        elapsed < crate::proxy::ANSWER_TIMEOUT / 2,
        "the answer waited {elapsed:?} for the proxy"
    );
    // The service doesn't wait for it either.
    service.end().await;
}
