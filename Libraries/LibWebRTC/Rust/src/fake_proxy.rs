/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! A stand-in for the browser's proxy, with a network inside it that leads nowhere else.

use std::collections::HashMap;
use std::os::unix::net::UnixListener as StdUnixListener;

use tokio::net::UnixListener;
use tokio::sync::{oneshot, watch};
use tokio::task::JoinSet;

use super::tests::TemporaryDirectory;
use super::*;

/// Answers STUN by its name and by its address.
pub(crate) const STUN_SERVER: SocketAddrV4 = SocketAddrV4::new(Ipv4Addr::new(203, 0, 113, 1), 3478);
const STUN_COOKIE: [u8; 4] = [0x21, 0x12, 0xa4, 0x42];

/// The address that a user hears of whose datagrams go through a proxy.
const PLACEHOLDER: Ipv4Addr = Ipv4Addr::new(198, 18, 0, 1);

const NOT_ALLOWED: u8 = 2;

/// Where the datagrams of a user go. Other addresses than these don't exist.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Route {
    /// Straight to the network, from this address on a local network of 256.
    Direct(Ipv4Addr),
    /// Through another proxy, which has this address on the network.
    Proxied(Ipv4Addr),
    /// Nowhere, as WebRTC is switched off for the user.
    Off,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) enum Seen {
    Interfaces,
    Bind(SocketAddrV4),
    Multicast,
    /// A datagram to an address, or to a name.
    Sent(String),
}

struct User {
    route: Route,
    seen: Vec<Seen>,
    /// The command that gets no answer for now.
    held_command: Option<u8>,
    connection_count: usize,
}

/// One end of the network inside, for a connection to the proxy.
struct Socket {
    user: String,
    address: SocketAddrV4,
    is_multicast: bool,
    /// Frames on their way to the user.
    frames: mpsc::Sender<Vec<u8>>,
    /// What the user called the peers that it doesn't know by address.
    names: HashMap<SocketAddrV4, (String, u16)>,
}

#[derive(Default)]
pub(crate) struct Network {
    users: HashMap<String, User>,
    sockets: HashMap<u64, Socket>,
    names: HashMap<String, SocketAddrV4>,
    opened_count: u64,
}

impl Network {
    fn user(&mut self, name: &str) -> &mut User {
        self.users.get_mut(name).expect("a user of the proxy")
    }

    pub(crate) fn seen(&self, user: &str) -> &[Seen] {
        &self.users[user].seen
    }

    /// The connections of a user, whatever they are for, and whether or not they have had an answer.
    pub(crate) fn connection_count(&self, user: &str) -> usize {
        self.users[user].connection_count
    }

    /// The open multicast sockets of all users.
    pub(crate) fn multicast_count(&self) -> usize {
        self.sockets.values().filter(|socket| socket.is_multicast).count()
    }

    fn open(&mut self, user: &str, address: Ipv4Addr, is_multicast: bool) -> (u64, u16, mpsc::Receiver<Vec<u8>>) {
        self.opened_count += 1;
        let port = match is_multicast {
            true => MULTICAST_DNS_GROUP.port(),
            false => 40000 + self.opened_count as u16,
        };
        let (sender, frames) = mpsc::channel(MAX_QUEUED_DATAGRAMS);
        let socket = Socket {
            user: user.to_owned(),
            address: SocketAddrV4::new(address, port),
            is_multicast,
            frames: sender,
            names: HashMap::new(),
        };
        self.sockets.insert(self.opened_count, socket);
        (self.opened_count, port, frames)
    }

    /// Takes a datagram of the socket `id`.
    fn send(&mut self, id: u64, peer: Peer<'_>, data: &[u8]) {
        let socket = self.sockets.get_mut(&id).expect("the socket is open");
        let (source, is_multicast) = (socket.address, socket.is_multicast);
        let (shown, target) = match peer {
            Peer::Address(address) => (address.to_string(), Some(address)),
            Peer::Name(name, port) => {
                let shown = format!("{name}:{port}");
                let target = self.names.get(&shown).copied();
                if let Some(target) = target {
                    socket.names.insert(target, (name.to_owned(), port));
                }
                (shown, target)
            }
        };
        let user = socket.user.clone();
        self.user(&user).seen.push(Seen::Sent(shown));

        let Some(target) = target else {
            return;
        };
        if target == STUN_SERVER {
            if let Some(answer) = answer_binding_request(data, source) {
                self.sockets[&id].receive(STUN_SERVER, &answer);
            }
            return;
        }
        let network_of = |address: &SocketAddrV4| address.ip().to_bits() >> 8;
        for socket in self.sockets.values() {
            // Whoever sends to the group hears it too.
            let is_receiver = match is_multicast {
                true => {
                    target == MULTICAST_DNS_GROUP
                        && socket.is_multicast
                        && network_of(&socket.address) == network_of(&source)
                }
                false => socket.address == target && !socket.is_multicast,
            };
            if is_receiver {
                socket.receive(source, data);
            }
        }
    }
}

impl Socket {
    fn receive(&self, source: SocketAddrV4, data: &[u8]) {
        let peer = match self.names.get(&source) {
            Some((name, port)) => Peer::Name(name, *port),
            None => Peer::Address(source),
        };
        let _ = self.frames.try_send(encode_frame(peer, data));
    }
}

/// Tells who sends a STUN request its own address (RFC 8489).
fn answer_binding_request(request: &[u8], source: SocketAddrV4) -> Option<Vec<u8>> {
    let header = request.first_chunk::<20>()?;
    if header[..2] != [0, 1] || header[4..8] != STUN_COOKIE {
        return None;
    }
    // A response with one attribute, XOR-MAPPED-ADDRESS
    let mut answer = vec![1, 1, 0, 12];
    answer.extend(&header[4..]);
    answer.extend([0, 0x20, 0, 8, 0, 1]);
    let address = [&source.port().to_be_bytes()[..], &source.ip().octets()].concat();
    let mask = STUN_COOKIE[..2].iter().chain(&STUN_COOKIE);
    answer.extend(address.iter().zip(mask).map(|(byte, mask)| byte ^ mask));
    Some(answer)
}

/// Listens on a UNIX socket until it is dropped, on a thread of its own, so that it goes on while a test blocks.
pub(crate) struct FakeProxy {
    network: Arc<watch::Sender<Network>>,
    directory: TemporaryDirectory,
    stop: Option<oneshot::Sender<()>>,
    thread: Option<std::thread::JoinHandle<()>>,
}

impl FakeProxy {
    /// The password of each user is its name and "-password".
    pub(crate) fn start(users: &[(&str, Route)]) -> Self {
        let directory = TemporaryDirectory::new();
        let listener = StdUnixListener::bind(directory.path().join("p.sock")).unwrap();
        listener.set_nonblocking(true).unwrap();
        let users = users.iter().map(|(name, route)| {
            let user = User {
                route: *route,
                seen: Vec::new(),
                held_command: None,
                connection_count: 0,
            };
            ((*name).to_owned(), user)
        });
        let network = Arc::new(watch::Sender::new(Network {
            users: users.collect(),
            names: HashMap::from([("stun.test:3478".to_owned(), STUN_SERVER)]),
            ..Default::default()
        }));

        let (stop, stopped) = oneshot::channel();
        let thread = std::thread::spawn({
            let network = network.clone();
            move || {
                let runtime = tokio::runtime::Builder::new_current_thread().enable_io().build();
                runtime.unwrap().block_on(async {
                    let listener = UnixListener::from_std(listener).unwrap();
                    tokio::select! {
                        () = accept(&listener, &network) => {}
                        _ = stopped => {}
                    }
                });
            }
        });
        Self {
            network,
            directory,
            stop: Some(stop),
            thread: Some(thread),
        }
    }

    pub(crate) fn client(&self, user: &str) -> Arc<ProxyClient> {
        let path = self.directory.path().join("p.sock");
        ProxyClient::new(path, &format!("{user}:{user}-password")).unwrap()
    }

    pub(crate) fn seen(&self, user: &str) -> Vec<Seen> {
        self.network.borrow().seen(user).to_vec()
    }

    /// Waits until the network looks like this.
    pub(crate) async fn wait_for(&self, is_there: impl FnMut(&Network) -> bool) {
        tokio::time::timeout(Duration::from_secs(20), self.network.subscribe().wait_for(is_there))
            .await
            .expect("the proxy never saw this")
            .unwrap();
    }

    /// Gives an address a name, with a port each.
    pub(crate) fn add_name(&self, name: &str, address: SocketAddrV4) {
        self.network.send_modify(|network| {
            network.names.insert(name.to_owned(), address);
        });
    }

    /// Ends the sockets of the user, if this is another route than before.
    pub(crate) fn set_route(&self, user: &str, route: Route) {
        self.network.send_modify(|network| network.user(user).route = route);
    }

    /// Leaves this command of the user without an answer, until this is called with nothing.
    pub(crate) fn hold_answers(&self, user: &str, command: Option<Command>) {
        let command = command.map(|command| command as u8);
        self.network
            .send_modify(|network| network.user(user).held_command = command);
    }
}

impl Drop for FakeProxy {
    fn drop(&mut self) {
        drop(self.stop.take());
        if let Some(thread) = self.thread.take()
            && thread.join().is_err()
            && !std::thread::panicking()
        {
            panic!("the proxy failed");
        }
    }
}

async fn accept(listener: &UnixListener, network: &Arc<watch::Sender<Network>>) {
    let mut connections = JoinSet::new();
    loop {
        tokio::select! {
            stream = listener.accept() => {
                let network = network.clone();
                connections.spawn(async move { serve(stream.unwrap().0, &network).await });
            }
            Some(ended) = connections.join_next() => ended.unwrap(),
        }
    }
}

/// From the first byte to the last. The proxy hangs up on whoever it can't understand.
async fn serve(mut stream: UnixStream, network: &watch::Sender<Network>) {
    let Ok(Some(user)) = log_in(&mut stream, network).await else {
        return;
    };
    network.send_modify(|network| network.user(&user).connection_count += 1);
    let _ = carry_out(stream, network, &user).await;
    network.send_modify(|network| network.user(&user).connection_count -= 1);
}

async fn log_in(stream: &mut UnixStream, network: &watch::Sender<Network>) -> io::Result<Option<String>> {
    if read_array(stream).await? != [SOCKS_VERSION, 1, LOGIN_METHOD] {
        return Ok(None);
    }
    stream.write_all(&[SOCKS_VERSION, LOGIN_METHOD]).await?;
    let [LOGIN_VERSION, name_length] = read_array(stream).await? else {
        return Ok(None);
    };
    let mut name = vec![0; name_length.into()];
    stream.read_exact(&mut name).await?;
    let [password_length] = read_array(stream).await?;
    let mut password = vec![0; password_length.into()];
    stream.read_exact(&mut password).await?;

    let name = String::from_utf8_lossy(&name).into_owned();
    let is_known = network.borrow().users.contains_key(&name) && password == format!("{name}-password").as_bytes();
    stream.write_all(&[LOGIN_VERSION, u8::from(!is_known)]).await?;
    Ok(is_known.then_some(name))
}

async fn carry_out(mut stream: UnixStream, network: &watch::Sender<Network>, user: &str) -> io::Result<()> {
    let [SOCKS_VERSION, command, 0, IPV4_ADDRESS, a, b, c, d, 0, 0] = read_array(&mut stream).await? else {
        return Ok(());
    };
    let bind_to = Ipv4Addr::new(a, b, c, d);
    network.send_modify(|network| {
        network.user(user).seen.push(match command {
            0x05 => Seen::Bind(SocketAddrV4::new(bind_to, 0)),
            0x80 => Seen::Interfaces,
            0x81 => Seen::Multicast,
            _ => panic!("no such command: {command:#04x}"),
        });
    });
    let mut changes = network.subscribe();
    let has_answer = |network: &Network| network.users[user].held_command != Some(command);
    let route = changes.wait_for(has_answer).await.unwrap().users[user].route;

    let (address, is_multicast) = match (command, route) {
        (0x80, Route::Direct(address)) => {
            stream.write_all(&succeeded(ANY)).await?;
            let [a, b, c, d] = address.octets();
            return stream.write_all(&[0, 1, IPV4_ADDRESS, a, b, c, d, 24]).await;
        }
        (0x80, Route::Proxied(_)) => {
            stream.write_all(&succeeded(ANY)).await?;
            let [a, b, c, d] = PLACEHOLDER.octets();
            return stream.write_all(&[1, 1, IPV4_ADDRESS, a, b, c, d, 32]).await;
        }
        (0x05, Route::Direct(address)) if bind_to.is_unspecified() || bind_to == address => (address, false),
        (0x05, Route::Proxied(exit)) if bind_to.is_unspecified() || bind_to == PLACEHOLDER => (exit, false),
        (0x81, Route::Direct(address)) => (address, true),
        _ => {
            return stream
                .write_all(&[SOCKS_VERSION, NOT_ALLOWED, 0, IPV4_ADDRESS, 0, 0, 0, 0, 0, 0])
                .await;
        }
    };

    let mut opened = None;
    network.send_modify(|network| opened = Some(network.open(user, address, is_multicast)));
    let (id, port, frames) = opened.unwrap();
    let bound = match (is_multicast, route) {
        (true, _) => MULTICAST_DNS_GROUP,
        // The real port is nobody's business.
        (false, Route::Proxied(_)) => SocketAddrV4::new(bind_to, port + 10000),
        (false, _) => SocketAddrV4::new(bind_to, port),
    };
    let mut result = stream.write_all(&succeeded(bound)).await;
    if result.is_ok() {
        tokio::select! {
            biased;
            _ = changes.wait_for(|network| network.users[user].route != route) => {}
            ended = carry(stream, id, frames, network) => result = ended,
        }
    }
    network.send_modify(|network| {
        network.sockets.remove(&id);
    });
    result
}

fn succeeded(address: SocketAddrV4) -> Vec<u8> {
    let mut answer = vec![SOCKS_VERSION, SUCCEEDED, 0, IPV4_ADDRESS];
    answer.extend(address.ip().octets());
    answer.extend(address.port().to_be_bytes());
    answer
}

/// Carries datagrams until there is nothing more to read. A write that fails doesn't end it, because the last words of
/// the user may still be unread then.
async fn carry(
    stream: UnixStream,
    id: u64,
    mut frames: mpsc::Receiver<Vec<u8>>,
    network: &watch::Sender<Network>,
) -> io::Result<()> {
    let (mut read_half, mut write_half) = stream.into_split();
    let read = async {
        let mut pending = BytesMut::new();
        loop {
            while let Some(frame) = parse_frame(&pending)? {
                network.send_modify(|network| network.send(id, frame.peer, frame.data));
                let length = frame.length;
                pending.advance(length);
            }
            if read_half.read_buf(&mut pending).await? == 0 {
                return Ok(());
            }
        }
    };
    let write = async {
        while let Some(frame) = frames.recv().await
            && write_half.write_all(&frame).await.is_ok()
        {}
        std::future::pending().await
    };
    tokio::select! {
        result = read => result,
        () = write => Ok(()),
    }
}
