/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! Tests of what we change in webrtc-rs (see ThirdParty/README.md): it uses the sockets that its embedder opens, and
//! opens none of its own.

use std::collections::{BTreeSet, HashMap};
use std::net::{Ipv4Addr, SocketAddr};
use std::sync::atomic::{AtomicU16, AtomicUsize, Ordering};
use std::sync::{Arc, Mutex};
use std::time::Duration;

use async_trait::async_trait;
use tokio::sync::mpsc;
use webrtc::api::APIBuilder;
use webrtc::api::setting_engine::SettingEngine;
use webrtc::ice::mdns::MulticastDnsMode;
use webrtc::ice::network_type::NetworkType;
use webrtc::ice_transport::ice_server::RTCIceServer;
use webrtc::mdns;
use webrtc::mdns::conn::DnsConn;
use webrtc::peer_connection::RTCPeerConnection;
use webrtc::peer_connection::configuration::RTCConfiguration;
use webrtc::peer_connection::sdp::session_description::RTCSessionDescription;
use webrtc::turn;
use webrtc::util::vnet::interface::Interface;
use webrtc::util::vnet::net::{Net, SocketProvider};
use webrtc::util::{self, Conn};

const HERE: Ipv4Addr = Ipv4Addr::new(192, 0, 2, 1);
const TURN_SERVER: Ipv4Addr = Ipv4Addr::new(192, 0, 2, 9);
const TURN_PORT: u16 = 3478;

fn multicast_group() -> SocketAddr {
    mdns::conn::DEFAULT_DEST_ADDR.parse().unwrap()
}

/// What was sent, and by whom.
type Datagram = (Vec<u8>, SocketAddr);

/// A network of addresses that are set aside for documentation, so no socket of this machine can have one of them.
#[derive(Default)]
struct Network {
    // Every member of a multicast group receives at the group's address.
    receivers: Mutex<HashMap<SocketAddr, Vec<mpsc::UnboundedSender<Datagram>>>>,
    sent_to_group: Mutex<Vec<Datagram>>,
    ports_given: AtomicU16,
}

impl Network {
    fn open(self: &Arc<Self>, address: SocketAddr, receives_at: SocketAddr) -> Arc<Socket> {
        let (sender, incoming) = mpsc::unbounded_channel();
        self.receivers
            .lock()
            .unwrap()
            .entry(receives_at)
            .or_default()
            .push(sender);
        Arc::new(Socket {
            network: self.clone(),
            address,
            incoming: incoming.into(),
            failures: AtomicUsize::new(0),
        })
    }

    /// Ends every socket.
    fn cut(&self) {
        self.receivers.lock().unwrap().clear();
    }
}

struct Socket {
    network: Arc<Network>,
    address: SocketAddr,
    incoming: tokio::sync::Mutex<mpsc::UnboundedReceiver<Datagram>>,
    failures: AtomicUsize,
}

#[async_trait]
impl Conn for Socket {
    async fn connect(&self, _: SocketAddr) -> util::Result<()> {
        Err(util::Error::Other("not connected".to_owned()))
    }

    async fn recv(&self, _: &mut [u8]) -> util::Result<usize> {
        Err(util::Error::Other("not connected".to_owned()))
    }

    async fn recv_from(&self, buffer: &mut [u8]) -> util::Result<(usize, SocketAddr)> {
        let Some((data, source)) = self.incoming.lock().await.recv().await else {
            self.failures.fetch_add(1, Ordering::SeqCst);
            return Err(util::Error::ErrUseClosedNetworkConn);
        };
        buffer[..data.len()].copy_from_slice(&data);
        Ok((data.len(), source))
    }

    async fn send(&self, _: &[u8]) -> util::Result<usize> {
        Err(util::Error::Other("not connected".to_owned()))
    }

    async fn send_to(&self, data: &[u8], target: SocketAddr) -> util::Result<usize> {
        let datagram: Datagram = (data.to_vec(), self.address);
        if target == multicast_group() {
            self.network.sent_to_group.lock().unwrap().push(datagram.clone());
        }
        let receivers = self.network.receivers.lock().unwrap();
        for receiver in receivers.get(&target).into_iter().flatten() {
            let _ = receiver.send(datagram.clone());
        }
        Ok(data.len())
    }

    fn local_addr(&self) -> util::Result<SocketAddr> {
        Ok(self.address)
    }

    fn remote_addr(&self) -> Option<SocketAddr> {
        None
    }

    async fn close(&self) -> util::Result<()> {
        Ok(())
    }

    fn as_any(&self) -> &(dyn std::any::Any + Send + Sync) {
        self
    }
}

/// A machine on the network.
struct Host {
    network: Arc<Network>,
    address: Ipv4Addr,
}

impl Host {
    fn new_net(network: &Arc<Network>, address: Ipv4Addr) -> Arc<Net> {
        Arc::new(Net::Custom(Arc::new(Self {
            network: network.clone(),
            address,
        })))
    }
}

#[async_trait]
impl SocketProvider for Host {
    fn interfaces(&self) -> Vec<Interface> {
        let mask = SocketAddr::from(([255, 255, 255, 0], 0));
        let network = Interface::convert((self.address, 0).into(), Some(mask)).unwrap();
        vec![Interface::new("test0".to_owned(), vec![network])]
    }

    async fn bind(&self, address: SocketAddr) -> util::Result<Arc<dyn Conn + Send + Sync>> {
        if !address.ip().is_unspecified() && address.ip() != self.address {
            return Err(util::Error::ErrCantAssignRequestedAddr);
        }
        let port = match address.port() {
            0 => 40000 + self.network.ports_given.fetch_add(1, Ordering::SeqCst),
            port => port,
        };
        let address = (self.address, port).into();
        Ok(self.network.open(address, address))
    }
}

/// The multicast sockets of the machine at [`HERE`].
#[derive(Default)]
struct MulticastSockets {
    network: Arc<Network>,
    opened: Mutex<Vec<Arc<Socket>>>,
    is_refusing: bool,
    asked_for: Mutex<Vec<SocketAddr>>,
}

impl MulticastSockets {
    // An address of its own, to tell it from the one that the questions come from.
    const ANSWER: Ipv4Addr = Ipv4Addr::new(192, 0, 2, 77);
}

impl mdns::conn::SocketProvider for MulticastSockets {
    fn open(&self) -> Result<Arc<dyn Conn + Send + Sync>, mdns::Error> {
        if self.is_refusing {
            return Err(mdns::Error::ErrJoiningMulticastGroup);
        }
        let group = multicast_group();
        let socket = self.network.open((HERE, group.port()).into(), group);
        self.opened.lock().unwrap().push(socket.clone());
        Ok(socket)
    }

    fn local_addr_for(&self, peer: SocketAddr) -> Result<SocketAddr, mdns::Error> {
        self.asked_for.lock().unwrap().push(peer);
        Ok((Self::ANSWER, 0).into())
    }
}

/// Runs a test in a process of its own, which the kernel ends as soon as it makes a socket that isn't a UNIX one. The
/// interfaces of a machine are listed through such a socket too. Besides, the provider of multicast sockets is one for
/// the whole process, and other tests must not get ours.
///
/// `module` is the `module_path!()` of the test, and `name` its own.
pub(crate) fn run_test_without_sockets(module: &str, name: &str, test: impl Future<Output = ()>) {
    const IS_CHILD: &str = "LADYBIRD_TEST_RUNS_WITHOUT_SOCKETS";
    if std::env::var_os(IS_CHILD).is_none() {
        let path = format!("{}::{name}", module.split_once("::").unwrap().1);
        let output = std::process::Command::new(std::env::current_exe().unwrap())
            .args(["--exact", &path, "--nocapture"])
            .env(IS_CHILD, "1")
            .output()
            .unwrap();
        let stdout = String::from_utf8_lossy(&output.stdout);
        assert!(
            output.status.success() && stdout.contains("1 passed"),
            "{} (SIGSYS: it made a socket)\n{stdout}\n{}",
            output.status,
            String::from_utf8_lossy(&output.stderr)
        );
        return;
    }

    // The threads of the runtime inherit the filter of the thread that starts them.
    #[cfg(target_os = "linux")]
    end_process_at_a_socket();
    tokio::runtime::Builder::new_multi_thread()
        .worker_threads(2)
        .enable_all()
        .build()
        .unwrap()
        .block_on(async { tokio::time::timeout(Duration::from_secs(30), test).await })
        .expect("the test takes too long");
}

fn run_without_sockets(name: &str, test: impl Future<Output = ()>) {
    run_test_without_sockets(module_path!(), name, test);
}

#[cfg(target_os = "linux")]
fn end_process_at_a_socket() {
    use libc::{BPF_ABS, BPF_JEQ, BPF_JMP, BPF_JUMP, BPF_K, BPF_LD, BPF_RET, BPF_STMT, BPF_W};

    let load = (BPF_LD | BPF_W | BPF_ABS) as u16;
    let jump_if_equal = (BPF_JMP | BPF_JEQ | BPF_K) as u16;
    let answer = (BPF_RET | BPF_K) as u16;
    let call = std::mem::offset_of!(libc::seccomp_data, nr) as u32;
    // The kernel takes the lower half of this argument, which comes first on a little-endian machine.
    let domain = std::mem::offset_of!(libc::seccomp_data, args) as u32;
    // SAFETY: These only fill in a structure.
    let mut filter = unsafe {
        [
            BPF_STMT(load, call),
            BPF_JUMP(jump_if_equal, libc::SYS_socket as u32, 0, 3),
            BPF_STMT(load, domain),
            BPF_JUMP(jump_if_equal, libc::AF_UNIX as u32, 1, 0),
            BPF_STMT(answer, libc::SECCOMP_RET_KILL_PROCESS),
            BPF_STMT(answer, libc::SECCOMP_RET_ALLOW),
        ]
    };
    let program = libc::sock_fprog {
        len: filter.len() as u16,
        filter: filter.as_mut_ptr(),
    };
    // SAFETY: The kernel copies the program before the second call returns.
    unsafe {
        assert_eq!(libc::prctl(libc::PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0), 0);
        assert_eq!(
            libc::prctl(libc::PR_SET_SECCOMP, libc::SECCOMP_MODE_FILTER, &raw const program),
            0
        );
    }
}

#[tokio::test]
async fn a_net_asks_its_provider_alone() {
    let net = Host::new_net(&Arc::default(), HERE);
    let interfaces = net.get_interfaces().await;
    assert_eq!(interfaces.len(), 1);
    assert_eq!(interfaces[0].addrs()[0].to_string(), "192.0.2.1/24");
    assert_eq!(net.get_interface("test0").await.unwrap().name(), "test0");
    assert!(net.get_interface("lo").await.is_none());
    assert!(!net.is_virtual());
    assert!(net.get_nic().is_err());

    let socket = net.bind((HERE, 0).into()).await.unwrap();
    assert!(socket.as_any().is::<Socket>());
    assert_eq!(socket.local_addr().unwrap().to_string(), "192.0.2.1:40000");
    assert!(net.bind(([127, 0, 0, 1], 0).into()).await.is_err());
    assert!(net.dial(true, "127.0.0.1:9").await.is_err());
}

#[tokio::test]
async fn a_net_with_a_provider_looks_no_name_up() {
    let net = Host::new_net(&Arc::default(), HERE);
    let ipv4 = net.resolve_addr(true, "192.0.2.9:3478").await.unwrap();
    assert_eq!(ipv4.to_string(), "192.0.2.9:3478");
    let ipv6 = net.resolve_addr(false, "[2001:db8::9]:3478").await.unwrap();
    assert_eq!(ipv6.to_string(), "[2001:db8::9]:3478");
    // A lookup would find localhost, also without a network.
    for address in ["localhost:3478", "[2001:db8::9]:3478", "2001:db8::9:3478", "192.0.2.9"] {
        assert!(net.resolve_addr(true, address).await.is_err(), "{address}");
    }
    assert!(net.resolve_addr(false, "192.0.2.9:3478").await.is_err());
}

struct Credentials;

impl turn::auth::AuthHandler for Credentials {
    fn auth_handle(&self, username: &str, realm: &str, _: SocketAddr) -> Result<Vec<u8>, turn::Error> {
        Ok(turn::auth::generate_auth_key(username, realm, "password"))
    }
}

/// A TURN server, which is a STUN server too. It knows a "user" with the password "password".
pub(crate) async fn start_turn_server(
    net: Arc<Net>,
    conn: Arc<dyn Conn + Send + Sync>,
    address: Ipv4Addr,
) -> turn::server::Server {
    turn::server::Server::new(turn::server::config::ServerConfig {
        conn_configs: vec![turn::server::config::ConnConfig {
            conn,
            relay_addr_generator: Box::new(turn::relay::relay_static::RelayAddressGeneratorStatic {
                relay_address: address.into(),
                address: "0.0.0.0".to_owned(),
                net,
            }),
        }],
        realm: "test".to_owned(),
        auth_handler: Arc::new(Credentials),
        channel_bind_timeout: Duration::ZERO,
        alloc_close_notify: None,
    })
    .await
    .unwrap()
}

async fn new_peer(network: &Arc<Network>) -> RTCPeerConnection {
    let mut settings = SettingEngine::default();
    settings.set_vnet(Some(Host::new_net(network, HERE)));
    settings.set_network_types(vec![NetworkType::Udp4]);
    settings.set_ice_multicast_dns_mode(MulticastDnsMode::QueryAndGather);
    let configuration = RTCConfiguration {
        ice_servers: vec![RTCIceServer {
            urls: vec![
                format!("stun:{TURN_SERVER}:{TURN_PORT}"),
                format!("turn:{TURN_SERVER}:{TURN_PORT}?transport=udp"),
            ],
            username: "user".to_owned(),
            credential: "password".to_owned(),
        }],
        ..Default::default()
    };
    let api = APIBuilder::new().with_setting_engine(settings).build();
    api.new_peer_connection(configuration).await.unwrap()
}

/// Sets the local description, and returns it with every candidate in it.
pub(crate) async fn describe(peer: &RTCPeerConnection, description: RTCSessionDescription) -> RTCSessionDescription {
    let mut gathered = peer.gathering_complete_promise().await;
    peer.set_local_description(description).await.unwrap();
    let _ = gathered.recv().await;
    peer.local_description().await.unwrap()
}

/// The type and the address of each candidate.
pub(crate) fn candidates(description: &RTCSessionDescription) -> BTreeSet<(String, String)> {
    let lines = description.sdp.lines().filter(|line| line.starts_with("a=candidate:"));
    lines
        .map(|line| line.split(' ').collect::<Vec<_>>())
        .map(|fields| (fields[7].to_owned(), fields[4].to_owned()))
        .collect()
}

#[test]
fn a_call_opens_no_socket_itself() {
    run_without_sockets("a_call_opens_no_socket_itself", async {
        let network = Arc::<Network>::default();
        mdns::conn::set_socket_provider(Arc::new(MulticastSockets {
            network: network.clone(),
            ..Default::default()
        }));
        let net = Host::new_net(&network, TURN_SERVER);
        let conn = net.bind((TURN_SERVER, TURN_PORT).into()).await.unwrap();
        let turn_server = start_turn_server(net, conn, TURN_SERVER).await;
        let (caller, callee) = (new_peer(&network).await, new_peer(&network).await);

        let (message_sender, mut message) = mpsc::unbounded_channel();
        callee.on_data_channel(Box::new(move |channel| {
            let message_sender = message_sender.clone();
            channel.on_message(Box::new(move |message| {
                let _ = message_sender.send(message.data);
                Box::pin(async {})
            }));
            Box::pin(async {})
        }));
        let channel = caller.create_data_channel("test", None).await.unwrap();
        channel.on_open(Box::new({
            let channel = channel.clone();
            move || {
                Box::pin(async move {
                    channel.send_text("hello").await.unwrap();
                })
            }
        }));

        let offer = describe(&caller, caller.create_offer(None).await.unwrap()).await;
        callee.set_remote_description(offer.clone()).await.unwrap();
        let answer = describe(&callee, callee.create_answer(None).await.unwrap()).await;
        caller.set_remote_description(answer.clone()).await.unwrap();
        assert_eq!(message.recv().await.unwrap(), "hello");

        // There is one candidate for each way in which ICE opens a socket.
        for description in [&offer, &answer] {
            let candidates = candidates(description).into_iter().collect::<Vec<_>>();
            let [(host, name), relay, srflx] = &candidates[..] else {
                panic!("{candidates:?}");
            };
            assert!(host == "host" && name.ends_with(".local"), "{candidates:?}");
            assert_eq!(*relay, ("relay".to_owned(), TURN_SERVER.to_string()));
            assert_eq!(*srflx, ("srflx".to_owned(), HERE.to_string()));
        }
        assert!(!network.sent_to_group.lock().unwrap().is_empty());

        caller.close().await.unwrap();
        callee.close().await.unwrap();
        turn_server.close().await.unwrap();
    });
}

#[test]
fn a_name_is_answered_with_the_address_of_the_provider() {
    run_without_sockets("a_name_is_answered_with_the_address_of_the_provider", async {
        let network = Arc::<Network>::default();
        let sockets = Arc::new(MulticastSockets {
            network: network.clone(),
            ..Default::default()
        });
        mdns::conn::set_socket_provider(sockets.clone());
        let answering = mdns::config::Config {
            local_names: vec!["here.local".to_owned()],
            ..Default::default()
        };
        let answering = DnsConn::server(multicast_group(), answering).unwrap();
        let asking = DnsConn::server(multicast_group(), Default::default()).unwrap();

        let (_cancel, cancelled) = mpsc::channel(1);
        let (_, source) = asking.query("here.local", cancelled).await.unwrap();
        let here = SocketAddr::from((HERE, multicast_group().port()));
        assert_eq!(source, here);
        assert_eq!(sockets.asked_for.lock().unwrap()[0], here);
        // An answer ends with its address.
        let sent = network.sent_to_group.lock().unwrap().clone();
        assert!(sent[1].0.ends_with(&MulticastSockets::ANSWER.octets()), "{sent:?}");

        asking.close().await.unwrap();
        answering.close().await.unwrap();
    });
}

#[test]
fn a_multicast_socket_that_ended_is_not_read_again() {
    run_without_sockets("a_multicast_socket_that_ended_is_not_read_again", async {
        let network = Arc::<Network>::default();
        let sockets = Arc::new(MulticastSockets {
            network: network.clone(),
            ..Default::default()
        });
        mdns::conn::set_socket_provider(sockets.clone());
        let conn = DnsConn::server(multicast_group(), Default::default()).unwrap();
        let socket = sockets.opened.lock().unwrap()[0].clone();

        network.cut();
        while socket.failures.load(Ordering::SeqCst) == 0 {
            tokio::time::sleep(Duration::from_millis(1)).await;
        }
        tokio::time::sleep(Duration::from_millis(100)).await;
        assert_eq!(socket.failures.load(Ordering::SeqCst), 1);
        assert_eq!(conn.close().await, Err(mdns::Error::ErrConnectionClosed));
    });
}

#[test]
fn a_refused_multicast_socket_is_not_replaced() {
    run_without_sockets("a_refused_multicast_socket_is_not_replaced", async {
        mdns::conn::set_socket_provider(Arc::new(MulticastSockets {
            is_refusing: true,
            ..Default::default()
        }));
        let error = DnsConn::server(multicast_group(), Default::default()).err();
        assert_eq!(error, Some(mdns::Error::ErrJoiningMulticastGroup));
    });
}
