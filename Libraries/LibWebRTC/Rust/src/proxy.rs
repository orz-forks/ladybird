/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! The network of a helper that may only talk to the browser's proxy.
//!
//! The proxy listens on a UNIX socket and speaks SOCKS5 (RFC 1928, and RFC 1929 for the login). Each UDP socket is a
//! connection to it, which the datagrams go through as well. In both directions a datagram follows a header with the
//! peer it is for or from:
//!
//! ```text
//! DATLEN(2) HDRLEN(1) ATYP(1) ADDR PORT(2) DATA(DATLEN)
//! ATYP 01: ADDR is an IPv4 address, HDRLEN = 10
//! ATYP 03: ADDR = LEN(1) NAME(LEN), LEN from 1 to 248, HDRLEN = 7 + LEN
//! ```
//!
//! Where the proxy refuses something, or makes no sense, there is no network. Nothing here may open a socket of its own
//! instead: that would show the real address to a peer that the user hides it from.

use std::fmt;
use std::io::{self, ErrorKind};
use std::net::{IpAddr, Ipv4Addr, SocketAddr, SocketAddrV4};
use std::path::PathBuf;
use std::sync::{Arc, Mutex, MutexGuard, PoisonError};
use std::time::Duration;

use anyhow::{Result, anyhow};
use async_trait::async_trait;
use bytes::{Buf, BytesMut};
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::UnixStream;
use tokio::net::unix::{OwnedReadHalf, OwnedWriteHalf};
use tokio::sync::{Mutex as AsyncMutex, OnceCell, mpsc, watch};
use webrtc::ice::url::Url;
use webrtc::ice_transport::ice_server::RTCIceServer;
use webrtc::mdns;
use webrtc::util::vnet::interface::Interface;
use webrtc::util::vnet::net::SocketProvider;
use webrtc::util::{self, Conn};

const SOCKS_VERSION: u8 = 5;
const LOGIN_VERSION: u8 = 1;
const LOGIN_METHOD: u8 = 2;
const SUCCEEDED: u8 = 0;
const IPV4_ADDRESS: u8 = 1;
const NAME: u8 = 3;

/// What an IPv4 packet has room for.
const MAX_DATAGRAM_SIZE: usize = 65507;
// The length of a header is one byte.
const MAX_NAME_LENGTH: usize = 248;
const MAX_INTERFACES: usize = 64;
// The length of an interface's address, as the proxy lists them.
const INTERFACE_LENGTH: usize = 6;

/// Datagrams that wait for the proxy to read them. Past this, new ones are dropped, as a network does.
const MAX_QUEUED_DATAGRAMS: usize = 256;
const MAX_DATAGRAMS_PER_WRITE: usize = 64;
const READ_SIZE: usize = 16 * 1024;

/// For what the proxy can answer by itself.
pub(crate) const ANSWER_TIMEOUT: Duration = Duration::from_secs(5);
/// For what may need a server far away, or a program that the proxy has to have started first. The proxy gives up
/// earlier than this.
const SOCKET_TIMEOUT: Duration = Duration::from_secs(90);
/// How long the proxy may read nothing before its connection is given up.
const WRITE_TIMEOUT: Duration = Duration::from_secs(10);

const ANY: SocketAddrV4 = SocketAddrV4::new(Ipv4Addr::UNSPECIFIED, 0);
const MULTICAST_DNS_GROUP: SocketAddrV4 = SocketAddrV4::new(Ipv4Addr::new(224, 0, 0, 251), 5353);

/// The first of the addresses that stand for names. They are in a range that RFC 2544 sets aside for benchmarks.
const FIRST_NAME_ADDRESS: Ipv4Addr = Ipv4Addr::new(198, 19, 0, 1);

/// UDP ASSOCIATE of RFC 1928 is not among them, as it wants a UDP socket on this side.
#[derive(Clone, Copy, Debug)]
#[repr(u8)]
pub(crate) enum Command {
    Udp = 0x05,
    Interfaces = 0x80,
    MulticastDns = 0x81,
}

fn lock<T>(mutex: &Mutex<T>) -> MutexGuard<'_, T> {
    mutex.lock().unwrap_or_else(PoisonError::into_inner)
}

fn refused(what: &str, code: u8) -> io::Error {
    io::Error::new(
        ErrorKind::ConnectionRefused,
        format!("the proxy refused {what}: {code:#04x}"),
    )
}

fn makes_no_sense(what: &str) -> io::Error {
    io::Error::new(ErrorKind::InvalidData, format!("{what} of the proxy makes no sense"))
}

/// The browser's proxy, and who this helper is to it.
pub struct ProxyClient {
    path: PathBuf,
    /// The first two messages of every connection, which have the password in them.
    login: Vec<u8>,
    /// What the proxy answered last, or nothing if it didn't.
    local_addresses: Mutex<Option<LocalAddresses>>,
    /// Whether the sockets are to end. Each has a receiver while it may have something to send.
    is_over: watch::Sender<bool>,
}

impl fmt::Debug for ProxyClient {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        formatter
            .debug_struct("ProxyClient")
            .field("path", &self.path)
            .finish_non_exhaustive()
    }
}

/// What a peer connection may take for the addresses of this machine, with the lengths of their network prefixes.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct LocalAddresses {
    /// Whether datagrams go on to another proxy. The addresses are made up then. They may still be real ones of some
    /// machine, so only this tells.
    pub is_proxied: bool,
    pub addresses: Vec<(Ipv4Addr, u8)>,
}

fn netmask(prefix_length: u8) -> Ipv4Addr {
    let host_bits = 32 - u32::from(prefix_length);
    Ipv4Addr::from_bits(u32::MAX.checked_shl(host_bits).unwrap_or(0))
}

impl LocalAddresses {
    /// `MODE(1) COUNT(1)`, then `ATYP(1) ADDR(4) PREFIX(1)` for each address.
    fn parse(bytes: &[u8]) -> Option<Self> {
        let (&[mode, count], entries) = bytes.split_first_chunk()?;
        let is_proxied = match mode {
            0 => false,
            1 => true,
            _ => return None,
        };
        if entries.len() != usize::from(count) * INTERFACE_LENGTH {
            return None;
        }
        let addresses = entries
            .chunks_exact(INTERFACE_LENGTH)
            .map(|entry| match *entry {
                [IPV4_ADDRESS, a, b, c, d, prefix_length @ 0..=32] => Some((Ipv4Addr::new(a, b, c, d), prefix_length)),
                _ => None,
            })
            .collect::<Option<_>>()?;
        Some(Self { is_proxied, addresses })
    }

    /// The address on the network that `peer` is on, or any if it is on none of them.
    fn address_facing(&self, peer: Ipv4Addr) -> Option<Ipv4Addr> {
        let is_facing = |&&(address, prefix_length): &&(Ipv4Addr, u8)| {
            let netmask = netmask(prefix_length);
            address & netmask == peer & netmask
        };
        self.addresses
            .iter()
            .filter(is_facing)
            .max_by_key(|(_, prefix_length)| prefix_length)
            .or(self.addresses.first())
            .map(|(address, _)| *address)
    }
}

impl ProxyClient {
    /// Takes the credentials as "NAME:PASSWORD".
    pub fn new(path: PathBuf, credentials: &str) -> Result<Arc<Self>> {
        // NB: Whoever gets one of these errors may log it.
        let (name, password) = credentials
            .split_once(':')
            .ok_or_else(|| anyhow!("the proxy's credentials have no password"))?;
        let mut login = vec![SOCKS_VERSION, 1, LOGIN_METHOD, LOGIN_VERSION];
        for part in [name, password] {
            let length = u8::try_from(part.len()).ok().filter(|length| *length > 0);
            login.push(length.ok_or_else(|| anyhow!("the proxy's credentials are empty or too long"))?);
            login.extend(part.as_bytes());
        }
        Ok(Arc::new(Self {
            path,
            login,
            local_addresses: Mutex::new(None),
            is_over: watch::Sender::new(false),
        }))
    }

    /// Asks the proxy which addresses there are now. That depends on where it sends this session's datagrams, which
    /// may change at any time.
    pub async fn local_addresses(&self) -> io::Result<LocalAddresses> {
        let answer = tokio::time::timeout(ANSWER_TIMEOUT, self.ask_for_local_addresses())
            .await
            .unwrap_or_else(|elapsed| Err(elapsed.into()));
        *lock(&self.local_addresses) = answer.as_ref().ok().cloned();
        answer
    }

    async fn ask_for_local_addresses(&self) -> io::Result<LocalAddresses> {
        let (stream, _) = self.command(Command::Interfaces, ANY).await?;
        // A longer list than there may be isn't read to its end, and so makes no sense.
        let max_length = 2 + MAX_INTERFACES * INTERFACE_LENGTH;
        let mut answer = Vec::new();
        stream.take(max_length as u64 + 1).read_to_end(&mut answer).await?;
        LocalAddresses::parse(&answer).ok_or_else(|| makes_no_sense("the list of addresses"))
    }

    /// Asks for `command`, and returns the connection with the address that the proxy answered with.
    async fn command(&self, command: Command, address: SocketAddrV4) -> io::Result<(UnixStream, SocketAddrV4)> {
        let mut stream = UnixStream::connect(&self.path).await?;
        let mut request = self.login.clone();
        request.extend([SOCKS_VERSION, command as u8, 0, IPV4_ADDRESS]);
        request.extend(address.ip().octets());
        request.extend(address.port().to_be_bytes());
        stream.write_all(&request).await?;

        // NB: A buffered reader would also take the first datagrams, which come right after these answers.
        match read_array(&mut stream).await? {
            [SOCKS_VERSION, LOGIN_METHOD] => {}
            [SOCKS_VERSION, code] => return Err(refused("to take a login", code)),
            _ => return Err(makes_no_sense("the greeting")),
        }
        match read_array(&mut stream).await? {
            [LOGIN_VERSION, SUCCEEDED] => {}
            [LOGIN_VERSION, code] => return Err(refused("the login", code)),
            _ => return Err(makes_no_sense("the answer to the login")),
        }
        match read_array(&mut stream).await? {
            [
                SOCKS_VERSION,
                SUCCEEDED,
                0,
                IPV4_ADDRESS,
                a,
                b,
                c,
                d,
                port_high,
                port_low,
            ] => {
                let port = u16::from_be_bytes([port_high, port_low]);
                Ok((stream, SocketAddrV4::new(Ipv4Addr::new(a, b, c, d), port)))
            }
            [SOCKS_VERSION, code, ..] if code != SUCCEEDED => Err(refused(&format!("the command {command:?}"), code)),
            _ => Err(makes_no_sense("the answer")),
        }
    }

    async fn open(
        &self,
        command: Command,
        address: SocketAddrV4,
        names: Arc<Names>,
        time_limit: Duration,
    ) -> io::Result<FramedSocket> {
        let (stream, local_address) = tokio::time::timeout(time_limit, self.command(command, address)).await??;
        Ok(FramedSocket::new(
            stream,
            local_address,
            names,
            self.is_over.subscribe(),
        ))
    }

    /// Ends the sockets, once what they had to send is with the proxy. That is on its way then, also when this process
    /// ends, as it is with a UDP socket.
    pub async fn finish(&self) {
        self.is_over.send_replace(true);
        self.is_over.closed().await;
    }
}

async fn read_array<const LENGTH: usize>(stream: &mut UnixStream) -> io::Result<[u8; LENGTH]> {
    let mut bytes = [0; LENGTH];
    stream.read_exact(&mut bytes).await?;
    Ok(bytes)
}

/// Who a datagram is for, or who it is from.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Peer<'a> {
    Address(SocketAddrV4),
    Name(&'a str, u16),
}

#[derive(Debug, PartialEq, Eq)]
struct Frame<'a> {
    peer: Peer<'a>,
    data: &'a [u8],
    /// The length of the whole frame.
    length: usize,
}

/// NB: The name and the data may not be longer than a frame has room for, or the proxy can't read any frame after it.
fn encode_frame(peer: Peer<'_>, data: &[u8]) -> Vec<u8> {
    let (address_type, address, port) = match &peer {
        Peer::Address(address) => (IPV4_ADDRESS, &address.ip().octets()[..], address.port()),
        Peer::Name(name, port) => (NAME, name.as_bytes(), *port),
    };
    let name_length = (address_type == NAME).then_some(address.len() as u8);
    let header_length = 6 + usize::from(name_length.is_some()) + address.len();
    let mut frame = Vec::with_capacity(header_length + data.len());
    frame.extend((data.len() as u16).to_be_bytes());
    frame.extend([header_length as u8, address_type]);
    frame.extend(name_length);
    frame.extend(address);
    frame.extend(port.to_be_bytes());
    frame.extend(data);
    frame
}

/// Reads the frame at the start of `bytes`, or nothing if more of them are needed. After an error nothing that follows
/// can be read either.
fn parse_frame(bytes: &[u8]) -> io::Result<Option<Frame<'_>>> {
    let broken = || makes_no_sense("a frame");
    let Some(&[length_high, length_low, header_length, address_type]) = bytes.first_chunk() else {
        return Ok(None);
    };
    let data_length = usize::from(u16::from_be_bytes([length_high, length_low]));
    let header_length = usize::from(header_length);
    let is_possible = match address_type {
        IPV4_ADDRESS => header_length == 10,
        NAME => header_length > 7,
        _ => false,
    };
    if !is_possible || data_length > MAX_DATAGRAM_SIZE {
        return Err(broken());
    }
    let Some(header) = bytes.get(4..header_length) else {
        return Ok(None);
    };
    let (address, port) = header.split_last_chunk().ok_or_else(broken)?;
    let port = u16::from_be_bytes(*port);
    let peer = match (address_type, address) {
        (IPV4_ADDRESS, &[a, b, c, d]) => Peer::Address(SocketAddrV4::new(Ipv4Addr::new(a, b, c, d), port)),
        (NAME, [name_length, name @ ..]) if usize::from(*name_length) == name.len() => {
            Peer::Name(std::str::from_utf8(name).map_err(|_| broken())?, port)
        }
        _ => return Err(broken()),
    };
    let length = header_length + data_length;
    let data = bytes.get(header_length..length);
    Ok(data.map(|data| Frame { peer, data, length }))
}

/// The names of a peer connection's ICE servers, each with an address that stands for it. webrtc-rs only knows
/// addresses, and it is up to the proxy where a name is looked up.
///
/// NB: These addresses stay in this process. ICE answers whoever checks a connection with the address that the check
///     came from, so the proxy has to give us the address of a server that does so, and not its name.
#[derive(Debug, Default)]
struct Names(Vec<String>);

impl Names {
    /// Returns nothing for a name that the proxy wouldn't take.
    fn add(&mut self, name: &str) -> Option<Ipv4Addr> {
        let name = name.strip_suffix('.').unwrap_or(name).to_ascii_lowercase();
        let is_valid = (1..=MAX_NAME_LENGTH).contains(&name.len())
            && !name.ends_with('.')
            && name
                .bytes()
                .all(|byte| matches!(byte, b'a'..=b'z' | b'0'..=b'9' | b'.' | b'-' | b'_'));
        if !is_valid {
            return None;
        }
        if let Some(address) = self.address_of(&name) {
            return Some(address);
        }
        self.0.push(name);
        Some(Self::address_at(self.0.len() - 1))
    }

    fn address_at(index: usize) -> Ipv4Addr {
        Ipv4Addr::from_bits(FIRST_NAME_ADDRESS.to_bits() + index as u32)
    }

    fn address_of(&self, name: &str) -> Option<Ipv4Addr> {
        self.0.iter().position(|known| known == name).map(Self::address_at)
    }

    fn name_of(&self, address: Ipv4Addr) -> Option<&str> {
        let index = address.to_bits().checked_sub(FIRST_NAME_ADDRESS.to_bits())?;
        self.0.get(index as usize).map(String::as_str)
    }
}

struct Incoming {
    stream: OwnedReadHalf,
    /// What was read, but not handed out yet.
    pending: BytesMut,
}

/// A UDP socket of the proxy.
///
/// The end of the connection is the end of the socket. It isn't opened again, because it would have another address on
/// the outside than the one that the peer knows.
struct FramedSocket {
    local_address: SocketAddrV4,
    names: Arc<Names>,
    incoming: AsyncMutex<Incoming>,
    /// Whole frames, for [`write_frames()`]. Nothing else may keep a sender, as its end is what closes the connection.
    outgoing: Mutex<Option<mpsc::Sender<Vec<u8>>>>,
}

impl FramedSocket {
    fn new(stream: UnixStream, local_address: SocketAddrV4, names: Arc<Names>, is_over: watch::Receiver<bool>) -> Self {
        let (read_half, write_half) = stream.into_split();
        let (sender, receiver) = mpsc::channel(MAX_QUEUED_DATAGRAMS);
        tokio::spawn(write_frames(write_half, receiver, is_over, WRITE_TIMEOUT));
        Self {
            local_address,
            names,
            incoming: AsyncMutex::new(Incoming {
                stream: read_half,
                pending: BytesMut::new(),
            }),
            outgoing: Mutex::new(Some(sender)),
        }
    }

    fn address_of(&self, peer: Peer<'_>) -> Option<SocketAddr> {
        let address = match peer {
            Peer::Address(address) => address,
            Peer::Name(name, port) => SocketAddrV4::new(self.names.address_of(name)?, port),
        };
        Some(address.into())
    }
}

/// Writes until the socket is closed or dropped, or all of them are to end, and then what is still queued: TURN gives
/// back what it allocated with its last datagrams.
///
/// This is the only one to write, and it ends when a write fails or takes too long, because the proxy can't read
/// anything that follows a part of a frame.
async fn write_frames(
    mut stream: OwnedWriteHalf,
    mut frames: mpsc::Receiver<Vec<u8>>,
    mut is_over: watch::Receiver<bool>,
    time_limit: Duration,
) {
    let mut batch = Vec::with_capacity(MAX_DATAGRAMS_PER_WRITE);
    loop {
        let count = tokio::select! {
            biased;
            count = frames.recv_many(&mut batch, MAX_DATAGRAMS_PER_WRITE) => count,
            Ok(_) = is_over.wait_for(|is_over| *is_over) => 0,
        };
        if count == 0 {
            return;
        }
        let bytes = batch.concat();
        batch.clear();
        let written = tokio::time::timeout(time_limit, stream.write_all(&bytes)).await;
        if !matches!(written, Ok(Ok(()))) {
            return;
        }
    }
}

fn not_connected<T>() -> util::Result<T> {
    Err(util::Error::Other("the socket is not connected to a peer".to_owned()))
}

#[async_trait]
impl Conn for FramedSocket {
    async fn connect(&self, _: SocketAddr) -> util::Result<()> {
        not_connected()
    }

    async fn recv(&self, _: &mut [u8]) -> util::Result<usize> {
        not_connected()
    }

    /// NB: webrtc-rs drops this future whenever something else happens first, so what was read has to be in `pending`
    ///     at every await.
    async fn recv_from(&self, buffer: &mut [u8]) -> util::Result<(usize, SocketAddr)> {
        let mut incoming = self.incoming.lock().await;
        let Incoming { stream, pending } = &mut *incoming;
        loop {
            while let Some(frame) = parse_frame(pending)? {
                let source = self.address_of(frame.peer);
                // The rest of a datagram that is too long is lost, as it is with a UDP socket.
                let length = frame.data.len().min(buffer.len());
                buffer[..length].copy_from_slice(&frame.data[..length]);
                let frame_length = frame.length;
                pending.advance(frame_length);
                if let Some(source) = source {
                    return Ok((length, source));
                }
            }
            pending.reserve(READ_SIZE);
            if stream.read_buf(pending).await? == 0 {
                return Err(util::Error::ErrUseClosedNetworkConn);
            }
        }
    }

    async fn send(&self, _: &[u8]) -> util::Result<usize> {
        not_connected()
    }

    /// Never waits. A datagram that there is no room for is lost, and so is every one after the end of the connection:
    /// that ICE hears nothing any more is what tells it.
    ///
    /// NB: This holds after `close()` as well. ICE closes its sockets when it has failed, but still sends to its last
    ///     peer with them. SCTP would take an error for the end of its association, and then no restart of ICE could
    ///     bring the data channels back.
    async fn send_to(&self, data: &[u8], target: SocketAddr) -> util::Result<usize> {
        let SocketAddr::V4(target) = target else {
            return Err(util::Error::ErrAddrNotUdpAddr);
        };
        if data.len() > MAX_DATAGRAM_SIZE {
            return Err(util::Error::ErrPacketTooBig);
        }
        let peer = match self.names.name_of(*target.ip()) {
            Some(name) => Peer::Name(name, target.port()),
            None => Peer::Address(target),
        };
        if let Some(outgoing) = &*lock(&self.outgoing)
            && let Ok(room) = outgoing.try_reserve()
        {
            room.send(encode_frame(peer, data));
        }
        Ok(data.len())
    }

    fn local_addr(&self) -> util::Result<SocketAddr> {
        Ok(self.local_address.into())
    }

    fn remote_addr(&self) -> Option<SocketAddr> {
        None
    }

    async fn close(&self) -> util::Result<()> {
        lock(&self.outgoing).take();
        Ok(())
    }

    fn as_any(&self) -> &(dyn std::any::Any + Send + Sync) {
        self
    }
}

/// The sockets of one peer connection.
pub struct ProxySockets {
    proxy: Arc<ProxyClient>,
    local_addresses: LocalAddresses,
    names: Arc<Names>,
}

impl ProxySockets {
    /// Replaces the names in the URLs of `ice_servers` with the addresses that stand for them, and removes what can't
    /// be reached.
    pub fn new(
        proxy: Arc<ProxyClient>,
        local_addresses: LocalAddresses,
        ice_servers: &mut Vec<RTCIceServer>,
    ) -> Arc<Self> {
        let mut names = Names::default();
        for server in &mut *ice_servers {
            server.urls.retain_mut(|raw| {
                let Ok(mut url) = Url::parse_url(raw) else {
                    return false;
                };
                match url.host.parse::<IpAddr>() {
                    Ok(IpAddr::V4(_)) => true,
                    Ok(IpAddr::V6(_)) => {
                        log::warn!("ignoring ICE server '{raw}': ICE only gathers over IPv4");
                        false
                    }
                    Err(_) => {
                        let Some(address) = names.add(&url.host) else {
                            log::warn!("ignoring ICE server '{raw}': the proxy can't look its name up");
                            return false;
                        };
                        url.host = address.to_string();
                        *raw = url.to_string();
                        true
                    }
                }
            });
        }
        ice_servers.retain(|server| !server.urls.is_empty());
        Arc::new(Self {
            proxy,
            local_addresses,
            names: Arc::new(names),
        })
    }
}

#[async_trait]
impl SocketProvider for ProxySockets {
    fn interfaces(&self) -> Vec<Interface> {
        self.local_addresses
            .addresses
            .iter()
            .enumerate()
            .filter_map(|(index, (address, prefix_length))| {
                let netmask = SocketAddrV4::new(netmask(*prefix_length), 0);
                let network = Interface::convert(SocketAddrV4::new(*address, 0).into(), Some(netmask.into())).ok()?;
                Some(Interface::new(format!("proxy{index}"), vec![network]))
            })
            .collect()
    }

    async fn bind(&self, address: SocketAddr) -> util::Result<Arc<dyn Conn + Send + Sync>> {
        let SocketAddr::V4(address) = address else {
            return Err(util::Error::ErrAddrNotUdpAddr);
        };
        let socket = self
            .proxy
            .open(Command::Udp, address, self.names.clone(), SOCKET_TIMEOUT)
            .await?;
        Ok(Arc::new(socket))
    }
}

/// The multicast DNS sockets of every peer connection.
///
/// NB: These go by what the proxy answered last, whichever peer connection it was for, since webrtc-rs doesn't say
///     which one a socket is for. The proxy itself refuses a socket that its present route has no multicast for.
pub struct MulticastSockets(pub Arc<ProxyClient>);

impl mdns::conn::SocketProvider for MulticastSockets {
    fn open(&self) -> std::result::Result<Arc<dyn Conn + Send + Sync>, mdns::Error> {
        match &*lock(&self.0.local_addresses) {
            Some(LocalAddresses { is_proxied: false, .. }) => Ok(Arc::new(MulticastSocket {
                proxy: self.0.clone(),
                socket: OnceCell::new(),
            })),
            _ => Err(mdns::Error::ErrJoiningMulticastGroup),
        }
    }

    fn local_addr_for(&self, peer: SocketAddr) -> std::result::Result<SocketAddr, mdns::Error> {
        let address = match (peer, &*lock(&self.0.local_addresses)) {
            (SocketAddr::V4(peer), Some(local)) if !local.is_proxied => local.address_facing(*peer.ip()),
            _ => None,
        };
        let address = address.ok_or_else(|| mdns::Error::Other("no address to answer with".to_owned()))?;
        Ok(SocketAddrV4::new(address, 0).into())
    }
}

/// Connects when it is first used, because webrtc-mdns makes its sockets where it can't wait.
struct MulticastSocket {
    proxy: Arc<ProxyClient>,
    socket: OnceCell<Option<FramedSocket>>,
}

impl MulticastSocket {
    async fn socket(&self) -> Option<&FramedSocket> {
        let open = || async {
            self.proxy
                .open(Command::MulticastDns, ANY, Arc::default(), ANSWER_TIMEOUT)
                .await
                .inspect_err(|error| log::info!("there is no multicast DNS: {error}"))
                .ok()
        };
        self.socket.get_or_init(open).await.as_ref()
    }
}

#[async_trait]
impl Conn for MulticastSocket {
    async fn connect(&self, _: SocketAddr) -> util::Result<()> {
        not_connected()
    }

    async fn recv(&self, _: &mut [u8]) -> util::Result<usize> {
        not_connected()
    }

    async fn recv_from(&self, buffer: &mut [u8]) -> util::Result<(usize, SocketAddr)> {
        match self.socket().await {
            Some(socket) => socket.recv_from(buffer).await,
            None => Err(util::Error::ErrUseClosedNetworkConn),
        }
    }

    async fn send(&self, _: &[u8]) -> util::Result<usize> {
        not_connected()
    }

    async fn send_to(&self, data: &[u8], target: SocketAddr) -> util::Result<usize> {
        match self.socket().await {
            Some(socket) => socket.send_to(data, target).await,
            None => Ok(data.len()),
        }
    }

    fn local_addr(&self) -> util::Result<SocketAddr> {
        Ok(MULTICAST_DNS_GROUP.into())
    }

    fn remote_addr(&self) -> Option<SocketAddr> {
        None
    }

    async fn close(&self) -> util::Result<()> {
        match self.socket.get() {
            Some(Some(socket)) => socket.close().await,
            _ => Ok(()),
        }
    }

    fn as_any(&self) -> &(dyn std::any::Any + Send + Sync) {
        self
    }
}

#[cfg(test)]
#[path = "fake_proxy.rs"]
pub(crate) mod fake_proxy;

#[cfg(test)]
#[path = "proxy_tests.rs"]
mod tests;
