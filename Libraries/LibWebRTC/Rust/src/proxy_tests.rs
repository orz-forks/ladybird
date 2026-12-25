/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! What goes over a connection to the proxy, byte for byte. For whole peer connections there is a proxy that works.

use std::path::Path;
use std::sync::atomic::{AtomicU64, Ordering};

use tokio::net::UnixListener;
use tokio::time::Instant;

use super::*;

const LOGIN: &[u8] = b"\x05\x01\x02\x01\x04work\x06secret";
const REQUEST_LENGTH: usize = LOGIN.len() + 10;
const LOGGED_IN: &[u8] = b"\x05\x02\x01\x00";
/// An answer that opens a socket at 192.0.2.7:40000.
const OPENED: &[u8] = b"\x05\x02\x01\x00\x05\x00\x00\x01\xc0\x00\x02\x07\x9c\x40";

/// A directory of a test's own, which goes away with it.
pub(crate) struct TemporaryDirectory(PathBuf);

impl TemporaryDirectory {
    pub(crate) fn new() -> Self {
        static NEXT_INDEX: AtomicU64 = AtomicU64::new(0);

        // NB: The address of a UNIX socket has room for a path of 107 bytes.
        let index = NEXT_INDEX.fetch_add(1, Ordering::Relaxed);
        let path = std::env::temp_dir().join(format!("webrtc-{}-{index}", std::process::id()));
        std::fs::create_dir_all(&path).unwrap();
        Self(path)
    }

    pub(crate) fn path(&self) -> &Path {
        &self.0
    }
}

impl Drop for TemporaryDirectory {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(&self.0);
    }
}

/// A proxy that says the same to whoever asks.
struct ScriptedProxy {
    client: Arc<ProxyClient>,
    listener: UnixListener,
    _directory: TemporaryDirectory,
}

impl ScriptedProxy {
    fn new() -> Self {
        let directory = TemporaryDirectory::new();
        let path = directory.path().join("p.sock");
        Self {
            listener: UnixListener::bind(&path).unwrap(),
            client: ProxyClient::new(path, "work:secret").unwrap(),
            _directory: directory,
        }
    }

    /// Runs `ask` against a proxy that answers with `answer` once and hangs up. Returns what it was asked as well.
    async fn answer<T>(&self, answer: &[u8], ask: impl AsyncFnOnce(&ProxyClient) -> T) -> (Vec<u8>, T) {
        tokio::join!(
            async {
                let (mut stream, _) = self.listener.accept().await.unwrap();
                let mut asked = vec![0; REQUEST_LENGTH];
                stream.read_exact(&mut asked).await.unwrap();
                stream.write_all(answer).await.unwrap();
                asked
            },
            ask(&self.client)
        )
    }

    async fn open(&self, answer: &[u8]) -> io::Result<FramedSocket> {
        self.answer(answer, async |client| {
            client
                .open(Command::Udp, ANY, Arc::default(), Duration::from_secs(30))
                .await
        })
        .await
        .1
    }

    async fn local_addresses(&self, list: &[u8]) -> io::Result<LocalAddresses> {
        let answer = [LOGGED_IN, b"\x05\x00\x00\x01\x00\x00\x00\x00\x00\x00", list].concat();
        self.answer(&answer, ProxyClient::local_addresses).await.1
    }
}

/// A socket and the proxy's end of its connection.
fn framed_socket(names: Names) -> (FramedSocket, UnixStream) {
    let (stream, proxy) = UnixStream::pair().unwrap();
    let local_address = SocketAddrV4::new(Ipv4Addr::new(192, 0, 2, 7), 40000);
    let socket = FramedSocket::new(stream, local_address, Arc::new(names), watch::channel(false).1);
    (socket, proxy)
}

fn address(text: &str) -> SocketAddrV4 {
    text.parse().unwrap()
}

/// Waits for what has to come soon, or not at all.
async fn soon<T>(future: impl Future<Output = T>) -> T {
    tokio::time::timeout(Duration::from_secs(10), future)
        .await
        .expect("this takes too long")
}

/// Reads up to the end of the connection, and takes the frames apart.
async fn read_frames(proxy: &mut UnixStream) -> Vec<(String, Vec<u8>)> {
    let mut bytes = Vec::new();
    soon(proxy.read_to_end(&mut bytes)).await.unwrap();
    let (mut rest, mut frames) = (&bytes[..], Vec::new());
    while !rest.is_empty() {
        let frame = parse_frame(rest).unwrap().expect("the last frame is whole");
        let peer = match frame.peer {
            Peer::Address(address) => address.to_string(),
            Peer::Name(name, port) => format!("{name}:{port}"),
        };
        frames.push((peer, frame.data.to_vec()));
        rest = &rest[frame.length..];
    }
    frames
}

#[tokio::test]
async fn login_and_request_are_one_write_of_these_bytes() {
    let proxy = ScriptedProxy::new();
    let commands = [
        (
            Command::Udp,
            address("192.0.2.7:0"),
            b"\x05\x05\x00\x01\xc0\x00\x02\x07\x00\x00",
        ),
        (Command::Interfaces, ANY, b"\x05\x80\x00\x01\x00\x00\x00\x00\x00\x00"),
        (Command::MulticastDns, ANY, b"\x05\x81\x00\x01\x00\x00\x00\x00\x00\x00"),
    ];
    for (command, bind_to, request) in commands {
        let (asked, opened) = proxy
            .answer(OPENED, async |client| client.command(command, bind_to).await)
            .await;
        assert_eq!(asked, [LOGIN, request].concat());
        assert_eq!(opened.unwrap().1, address("192.0.2.7:40000"));
    }
}

#[test]
fn credentials_have_a_name_and_a_password() {
    let client = |credentials: &str| ProxyClient::new("/p".into(), credentials);
    let longest = "x".repeat(255);
    assert_eq!(client("work:secret").unwrap().login, LOGIN);
    // Only the first colon parts them.
    assert!(client("work:a:b").unwrap().login.ends_with(b"\x03a:b"));
    assert!(client(&format!("{longest}:{longest}")).is_ok());

    let too_long = "x".repeat(256);
    for credentials in [
        "",
        ":",
        "secret",
        "secret:",
        ":secret",
        &format!("secret:{too_long}"),
        &format!("{too_long}:secret"),
    ] {
        let error = format!("{:?}", client(credentials).unwrap_err());
        assert!(!error.contains("secret") && !error.contains("xx"), "{error}");
    }
}

#[tokio::test]
async fn nothing_shows_the_password() {
    let proxy = ScriptedProxy::new();
    let shown = format!("{:?}", proxy.client);
    assert!(shown.contains("p.sock"), "{shown}");
    let error = proxy.open(b"\x05\x02\x01\x01").await.err().unwrap();
    for text in [shown, format!("{error:?} {error}")] {
        assert!(!text.contains("secret") && !text.contains("login: ["), "{text}");
    }
}

#[tokio::test]
async fn a_refusal_is_an_error() {
    let proxy = ScriptedProxy::new();
    for refusal in [
        &b"\x05\xff"[..],
        b"\x05\x02\x01\x01",
        b"\x05\x02\x01\x00\x05\x01\x00\x01\x00\x00\x00\x00\x00\x00",
        b"\x05\x02\x01\x00\x05\x02\x00\x01\x00\x00\x00\x00\x00\x00",
        b"\x05\x02\x01\x00\x05\x07\x00\x01\x00\x00\x00\x00\x00\x00",
    ] {
        let error = proxy.open(refusal).await.err().unwrap();
        assert_eq!(error.kind(), ErrorKind::ConnectionRefused, "{refusal:02x?}: {error}");
    }
    for nonsense in [
        &b"\x04\x02"[..],
        b"HTTP/1.1 400 Bad Request\r\n\r\n",
        b"\x05\x02\x05\x00",
        b"\x05\x02\x01\x00\x04\x00\x00\x01\x00\x00\x00\x00\x00\x00",
        b"\x05\x02\x01\x00\x05\x00\x01\x01\x00\x00\x00\x00\x00\x00",
        b"\x05\x02\x01\x00\x05\x00\x00\x04\x00\x00\x00\x00\x00\x00",
    ] {
        let error = proxy.open(nonsense).await.err().unwrap();
        assert_eq!(error.kind(), ErrorKind::InvalidData, "{nonsense:02x?}: {error}");
    }
    // The proxy may hang up after any byte.
    for length in 0..OPENED.len() {
        let error = proxy.open(&OPENED[..length]).await.err().unwrap();
        assert_eq!(error.kind(), ErrorKind::UnexpectedEof, "{length} bytes: {error}");
    }
    assert!(proxy.open(OPENED).await.is_ok());
}

#[tokio::test]
async fn a_proxy_that_says_nothing_is_no_network() {
    let proxy = ScriptedProxy::new();
    proxy.local_addresses(b"\x00\x00").await.unwrap();
    assert!(lock(&proxy.client.local_addresses).is_some());

    // From here on time jumps to the next timeout, as nothing else is left to do.
    tokio::time::pause();
    let started = Instant::now();
    let error = proxy.client.local_addresses().await.unwrap_err();
    assert_eq!(error.kind(), ErrorKind::TimedOut);
    assert_eq!(started.elapsed().as_secs(), 5);
    assert_eq!(*lock(&proxy.client.local_addresses), None);
}

#[tokio::test(start_paused = true)]
async fn a_socket_may_take_as_long_as_a_program_to_start() {
    let proxy = ScriptedProxy::new();
    let sockets = ProxySockets::new(proxy.client.clone(), LocalAddresses::default(), &mut Vec::new());
    let started = Instant::now();
    let Err(util::Error::Io(error)) = sockets.bind(ANY.into()).await else {
        panic!("a socket without an answer");
    };
    assert_eq!(error.0.kind(), ErrorKind::TimedOut);
    assert_eq!(started.elapsed().as_secs(), 90);
}

#[tokio::test]
async fn the_proxy_lists_the_addresses() {
    let proxy = ScriptedProxy::new();
    let mut most = vec![0, 64];
    most.extend(b"\x01\xc0\x00\x02\x07\x18".repeat(64));
    let lists = [
        (&b"\x00\x00"[..], false, vec![]),
        (
            b"\x00\x02\x01\xc0\x00\x02\x07\x18\x01\x0a\x01\x02\x03\x00",
            false,
            vec![("192.0.2.7", 24), ("10.1.2.3", 0)],
        ),
        (b"\x01\x01\x01\xc6\x12\x00\x01\x20", true, vec![("198.18.0.1", 32)]),
        (&most, false, vec![("192.0.2.7", 24); 64]),
    ];
    for (list, is_proxied, addresses) in lists {
        let addresses = addresses
            .into_iter()
            .map(|(address, prefix_length)| (address.parse().unwrap(), prefix_length))
            .collect();
        let expected = LocalAddresses { is_proxied, addresses };
        assert_eq!(proxy.local_addresses(list).await.unwrap(), expected);
        assert_eq!(*lock(&proxy.client.local_addresses), Some(expected));
    }
}

#[tokio::test]
async fn a_list_that_makes_no_sense_is_no_network() {
    let proxy = ScriptedProxy::new();
    let mut too_many = vec![0, 65];
    too_many.extend(b"\x01\xc0\x00\x02\x07\x18".repeat(65));
    for list in [
        &b""[..],
        b"\x00",
        // No such mode
        b"\x02\x00",
        b"\x02\x01\x01\xc0\x00\x02\x07\x18",
        // A byte missing, and a byte too many
        b"\x00\x01\x01\xc0\x00\x02\x07",
        b"\x00\x01\x01\xc0\x00\x02\x07\x18\x00",
        b"\x00\x00\x00",
        // Not an IPv4 address, and no such prefix
        b"\x00\x01\x04\xc0\x00\x02\x07\x18",
        b"\x00\x01\x01\xc0\x00\x02\x07\x21",
        &too_many,
    ] {
        proxy.local_addresses(b"\x00\x00").await.unwrap();
        let error = proxy.local_addresses(list).await.unwrap_err();
        assert_eq!(error.kind(), ErrorKind::InvalidData, "{list:02x?}: {error}");
        assert_eq!(*lock(&proxy.client.local_addresses), None);
    }
}

#[test]
fn frames_have_these_bytes() {
    let by_address = b"\x00\x03\x0a\x01\xc0\x00\x02\x01\x0d\x96abc";
    assert_eq!(
        encode_frame(Peer::Address(address("192.0.2.1:3478")), b"abc"),
        by_address
    );
    let by_name = b"\x00\x03\x17\x03\x10stun.example.com\x0d\x96abc";
    assert_eq!(encode_frame(Peer::Name("stun.example.com", 3478), b"abc"), by_name);
}

#[test]
fn frames_survive_any_split() {
    let longest_name = "x".repeat(MAX_NAME_LENGTH);
    let peers = [
        Peer::Address(address("192.0.2.1:3478")),
        Peer::Name("a", 1),
        Peer::Name(&longest_name, 65535),
    ];
    for peer in peers {
        for length in [0, 1, 1200, MAX_DATAGRAM_SIZE] {
            let data = (0..length).map(|index| index as u8).collect::<Vec<_>>();
            let mut bytes = encode_frame(peer, &data);
            let length = bytes.len();
            for end in 0..length {
                assert_eq!(parse_frame(&bytes[..end]).unwrap(), None, "{end} of {length} bytes");
            }
            bytes.extend(b"next");
            let data = &data[..];
            assert_eq!(parse_frame(&bytes).unwrap(), Some(Frame { peer, data, length }));
        }
    }
}

#[tokio::test]
async fn a_broken_frame_ends_the_socket() {
    let good = b"\x00\x02\x0a\x01\xc0\x00\x02\x01\x0d\x96ok";
    for broken in [
        // Header lengths that don't fit the address
        &b"\x00\x01\x09\x01\x01\x02\x03\x04\x00d"[..],
        b"\x00\x01\x0b\x01\x01\x02\x03\x04\x05\x00\x01d",
        b"\x00\x01\x00\x03\x01a\x00\x01d",
        b"\x00\x01\x08\x03\x02ab\x00\x01d",
        b"\x00\x01\x09\x03\xf9ab\x00\x01d",
        // No name
        b"\x00\x01\x07\x03\x00\x00\x01d",
        // Not UTF-8
        b"\x00\x01\x08\x03\x01\xff\x00\x01d",
        // IPv6, and no kind of address
        b"\x00\x01\x16\x04\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\x01\x00\x01d",
        b"\x00\x01\x0a\x00\x01\x02\x03\x04\x00\x01d",
        // More data than a datagram has
        b"\xff\xe4\x0a\x01\x01\x02\x03\x04\x00\x01",
    ] {
        let (socket, mut proxy) = framed_socket(Names::default());
        proxy.write_all(good).await.unwrap();
        proxy.write_all(broken).await.unwrap();
        proxy.write_all(good).await.unwrap();

        let mut buffer = [0; 100];
        let (length, source) = soon(socket.recv_from(&mut buffer)).await.unwrap();
        assert_eq!(
            (&buffer[..length], source),
            (&b"ok"[..], address("192.0.2.1:3478").into())
        );
        for _ in 0..2 {
            let error = soon(socket.recv_from(&mut buffer)).await.unwrap_err();
            assert!(error.to_string().contains("no sense"), "{broken:02x?}: {error}");
        }
    }
}

#[tokio::test]
async fn a_receive_that_is_dropped_loses_nothing() {
    let (socket, mut proxy) = framed_socket(Names::default());
    let mut buffer = [0; 100];
    let bytes = [
        encode_frame(Peer::Address(address("192.0.2.1:1")), b"first"),
        encode_frame(Peer::Address(address("192.0.2.2:2")), b"second"),
    ]
    .concat();
    let (last, all_but_last) = bytes.split_last().unwrap();
    for byte in all_but_last {
        proxy.write_all(&[*byte]).await.unwrap();
        // Every byte is read, and most receives are dropped then.
        let received = tokio::select! {
            biased;
            received = socket.recv_from(&mut buffer) => Some(received.unwrap()),
            () = tokio::time::sleep(Duration::from_millis(2)) => None,
        };
        if let Some((length, source)) = received {
            assert_eq!(
                (&buffer[..length], source),
                (&b"first"[..], address("192.0.2.1:1").into())
            );
        }
    }
    proxy.write_all(&[*last]).await.unwrap();
    let (length, source) = soon(socket.recv_from(&mut buffer)).await.unwrap();
    assert_eq!(
        (&buffer[..length], source),
        (&b"second"[..], address("192.0.2.2:2").into())
    );
}

#[tokio::test]
async fn a_datagram_is_cut_to_the_buffer() {
    let (socket, mut proxy) = framed_socket(Names::default());
    let peer = Peer::Address(address("192.0.2.1:1"));
    for data in [&b"longer than the buffer"[..], b"", b"next"] {
        proxy.write_all(&encode_frame(peer, data)).await.unwrap();
    }
    let mut buffer = [0; 6];
    for expected in [&b"longer"[..], b"", b"next"] {
        let (length, _) = soon(socket.recv_from(&mut buffer)).await.unwrap();
        assert_eq!(&buffer[..length], expected);
    }
}

#[tokio::test]
async fn the_end_of_the_connection_ends_the_socket() {
    let target = SocketAddr::from(address("192.0.2.1:1"));
    // Linux resets a connection that is closed before all of it was read.
    for is_reset in [false, true] {
        let (socket, proxy) = framed_socket(Names::default());
        if is_reset {
            socket.send_to(b"unread", target).await.unwrap();
            soon(proxy.readable()).await.unwrap();
        }
        drop(proxy);
        for _ in 0..3 {
            assert!(soon(socket.recv_from(&mut [0; 100])).await.is_err());
            assert_eq!(socket.send_to(b"abc", target).await.unwrap(), 3);
        }
        // Nor does it matter that nobody writes any more.
        soon(async {
            while !lock(&socket.outgoing).as_ref().unwrap().is_closed() {
                tokio::task::yield_now().await;
            }
        })
        .await;
        assert_eq!(socket.send_to(b"abc", target).await.unwrap(), 3);
    }
}

#[tokio::test]
async fn a_socket_sends_what_is_queued_as_it_closes() {
    for is_closed in [false, true] {
        let (socket, mut proxy) = framed_socket(Names::default());
        for index in 0..10 {
            socket.send_to(&[index], address("192.0.2.1:1").into()).await.unwrap();
        }
        // Only now does the test wait for something, so that the task that writes gets its first turn.
        let still_there = is_closed.then_some(socket);
        if let Some(socket) = &still_there {
            socket.close().await.unwrap();
            // This goes nowhere, but that is no error.
            let late = socket.send_to(b"late", address("192.0.2.1:1").into()).await;
            assert_eq!(late, Ok(4));
        }
        let data = read_frames(&mut proxy).await.into_iter().map(|(_, data)| data);
        assert_eq!(
            data.collect::<Vec<_>>(),
            (0..10).map(|index| vec![index]).collect::<Vec<_>>()
        );
    }
}

#[tokio::test]
async fn a_full_queue_loses_whole_datagrams() {
    const COUNT: u32 = 5000;

    let (socket, mut proxy) = framed_socket(Names::default());
    let target = SocketAddr::from(address("192.0.2.1:1"));
    let send_all = async {
        for index in 0..COUNT {
            let mut data = vec![0; 1200];
            data[..4].copy_from_slice(&index.to_be_bytes());
            assert_eq!(socket.send_to(&data, target).await.unwrap(), data.len());
            tokio::task::yield_now().await;
        }
    };
    // The proxy reads nothing meanwhile, and nobody waits for it.
    tokio::time::timeout(WRITE_TIMEOUT / 2, send_all).await.unwrap();
    drop(socket);

    let frames = read_frames(&mut proxy).await;
    let numbers = frames.iter().map(|(_, data)| {
        assert_eq!(data.len(), 1200);
        u32::from_be_bytes(data[..4].try_into().unwrap())
    });
    let numbers = numbers.collect::<Vec<_>>();
    assert!(numbers.is_sorted_by(|one, next| one < next), "{numbers:?}");
    assert!(numbers.len() >= MAX_QUEUED_DATAGRAMS && numbers.len() < COUNT as usize);
}

#[tokio::test]
async fn a_proxy_that_does_not_read_does_not_keep_the_socket() {
    let (stream, mut proxy) = UnixStream::pair().unwrap();
    let (_read_half, write_half) = stream.into_split();
    let (sender, receiver) = mpsc::channel(MAX_QUEUED_DATAGRAMS);
    let writing = tokio::spawn(write_frames(
        write_half,
        receiver,
        watch::channel(false).1,
        Duration::from_millis(50),
    ));
    // More than a socket has room for
    for _ in 0..MAX_QUEUED_DATAGRAMS {
        sender.try_send(vec![0; 10000]).unwrap();
    }
    soon(writing).await.unwrap();

    // It reads again, and finds the end.
    soon(proxy.read_to_end(&mut Vec::new())).await.unwrap();
}

#[tokio::test]
async fn what_has_no_frame_is_not_sent() {
    let (socket, mut proxy) = framed_socket(Names::default());
    let target = SocketAddr::from(address("192.0.2.1:1"));
    let ipv6 = socket.send_to(b"abc", "[2001:db8::1]:1".parse().unwrap()).await;
    assert_eq!(ipv6, Err(util::Error::ErrAddrNotUdpAddr));
    let too_long = socket.send_to(&vec![0; MAX_DATAGRAM_SIZE + 1], target).await;
    assert_eq!(too_long, Err(util::Error::ErrPacketTooBig));
    let longest = socket.send_to(&vec![0; MAX_DATAGRAM_SIZE], target).await;
    assert_eq!(longest, Ok(MAX_DATAGRAM_SIZE));
    drop(socket);
    let frames = read_frames(&mut proxy).await;
    assert_eq!(frames.len(), 1);
    assert_eq!(frames[0].1.len(), MAX_DATAGRAM_SIZE);
}

#[tokio::test]
async fn the_client_finishes_once_all_is_sent() {
    let proxy = ScriptedProxy::new();
    soon(proxy.client.finish()).await;

    let proxy = ScriptedProxy::new();
    let target = SocketAddr::from(address("192.0.2.1:1"));
    let count = MAX_QUEUED_DATAGRAMS;
    let (mut streams, mut sockets) = (Vec::new(), Vec::new());
    for _ in 0..2 {
        let (stream, socket) = tokio::join!(
            async {
                let (mut stream, _) = proxy.listener.accept().await.unwrap();
                stream.read_exact(&mut [0; REQUEST_LENGTH]).await.unwrap();
                stream.write_all(OPENED).await.unwrap();
                stream
            },
            proxy.client.open(Command::Udp, ANY, Arc::default(), ANSWER_TIMEOUT)
        );
        let socket = socket.unwrap();
        for _ in 0..count {
            // Too much for the proxy to have room for all of it before it reads
            socket.send_to(&[0; 10000], target).await.unwrap();
        }
        streams.push(stream);
        // One that somebody forgot to drop ends too.
        sockets.push(socket);
    }
    let mut finish = std::pin::pin!(proxy.client.finish());
    let too_early = tokio::time::timeout(Duration::from_millis(20), &mut finish).await;
    assert!(too_early.is_err());
    let read = async {
        for stream in &mut streams {
            assert_eq!(read_frames(stream).await.len(), count);
        }
    };
    tokio::join!(read, soon(finish));
    drop(sockets);
}

#[test]
fn only_names_that_the_proxy_takes_have_an_address() {
    let mut names = Names::default();
    let first = Ipv4Addr::new(198, 19, 0, 1);
    assert_eq!(names.add("STUN.test."), Some(first));
    assert_eq!(names.add("stun.test"), Some(first));
    let longest = "x".repeat(MAX_NAME_LENGTH);
    assert_eq!(names.add(&longest), Some(Ipv4Addr::new(198, 19, 0, 2)));
    for name in [
        "",
        ".",
        "stun.test..",
        "b%C3%BCcher.example",
        "bücher.example",
        "a b",
        &format!("{longest}x"),
    ] {
        assert_eq!(names.add(name), None, "{name}");
    }
    assert_eq!(names.name_of(first), Some("stun.test"));
    assert_eq!(names.name_of(Ipv4Addr::new(198, 19, 0, 3)), None);
    assert_eq!(names.name_of(Ipv4Addr::new(198, 19, 0, 0)), None);
    assert_eq!(names.name_of(Ipv4Addr::new(192, 0, 2, 1)), None);
}

#[tokio::test]
async fn a_datagram_to_an_address_that_stands_for_a_name_has_the_name() {
    let mut names = Names::default();
    let stun = SocketAddr::from((names.add("stun.test").unwrap(), 3478));
    let (socket, mut proxy) = framed_socket(names);
    for peer in [Peer::Name("other.test", 3478), Peer::Name("stun.test", 3478)] {
        proxy.write_all(&encode_frame(peer, b"abc")).await.unwrap();
    }
    // Nothing stands for the other name.
    let (_, source) = soon(socket.recv_from(&mut [0; 100])).await.unwrap();
    assert_eq!(source, stun);

    socket.send_to(b"abc", stun).await.unwrap();
    socket.send_to(b"abc", address("198.19.0.2:3478").into()).await.unwrap();
    drop(socket);
    let peers = read_frames(&mut proxy).await.into_iter().map(|(peer, _)| peer);
    assert_eq!(peers.collect::<Vec<_>>(), ["stun.test:3478", "198.19.0.2:3478"]);
}

#[test]
fn ice_servers_come_with_addresses() {
    let server = |urls: &[&str]| RTCIceServer {
        urls: urls.iter().map(|url| (*url).to_owned()).collect(),
        username: "user".to_owned(),
        credential: "password".to_owned(),
    };
    let mut servers = vec![
        server(&[
            "stun:stun.test:3478",
            "stun:192.0.2.1",
            "stun:[2001:db8::1]:3478",
            "turn:TURN.test.",
        ]),
        server(&["stun:bücher.example"]),
        server(&["stun:turn.test:53"]),
    ];
    let client = ProxyClient::new("/p".into(), "work:secret").unwrap();
    let sockets = ProxySockets::new(client, LocalAddresses::default(), &mut servers);
    assert_eq!(servers.len(), 2);
    assert_eq!(
        servers[0].urls,
        [
            "stun:198.19.0.1:3478",
            "stun:192.0.2.1",
            "turn:198.19.0.2:3478?transport=udp"
        ]
    );
    assert_eq!(servers[0].credential, "password");
    assert_eq!(servers[1].urls, ["stun:198.19.0.2:53"]);
    assert_eq!(sockets.names.0, ["stun.test", "turn.test"]);
}

#[test]
fn the_interfaces_are_what_the_proxy_listed() {
    let client = ProxyClient::new("/p".into(), "work:secret").unwrap();
    let local_addresses = LocalAddresses {
        is_proxied: false,
        addresses: vec![(Ipv4Addr::new(192, 0, 2, 7), 24), (Ipv4Addr::new(10, 1, 2, 3), 0)],
    };
    let interfaces = ProxySockets::new(client, local_addresses, &mut Vec::new()).interfaces();
    let interfaces = interfaces.iter().map(|it| (it.name(), it.addrs()[0].to_string()));
    let expected = [("proxy0", "192.0.2.7/24"), ("proxy1", "10.1.2.3/0")];
    assert_eq!(
        interfaces.collect::<Vec<_>>(),
        expected.map(|(name, network)| (name, network.to_owned()))
    );
}

/// The sockets of a helper that heard this from the proxy last.
fn multicast_sockets(heard: Option<LocalAddresses>) -> MulticastSockets {
    let client = ProxyClient::new("/p".into(), "work:secret").unwrap();
    *lock(&client.local_addresses) = heard;
    MulticastSockets(client)
}

#[test]
fn multicast_needs_a_direct_route() {
    use mdns::conn::SocketProvider;

    let addresses = vec![(Ipv4Addr::new(192, 0, 2, 7), 24)];
    let peer = SocketAddr::from(address("192.0.2.9:5353"));
    for heard in [
        None,
        Some(LocalAddresses {
            is_proxied: true,
            addresses: addresses.clone(),
        }),
    ] {
        let sockets = multicast_sockets(heard);
        assert!(sockets.open().is_err());
        assert!(sockets.local_addr_for(peer).is_err());
    }
    let sockets = multicast_sockets(Some(LocalAddresses {
        is_proxied: false,
        addresses,
    }));
    let socket = sockets.open().unwrap();
    assert_eq!(socket.local_addr().unwrap().to_string(), mdns::conn::DEFAULT_DEST_ADDR);
    assert_eq!(sockets.local_addr_for(peer).unwrap().to_string(), "192.0.2.7:0");
}

#[test]
fn a_name_is_answered_with_the_address_on_the_network_of_who_asks() {
    use mdns::conn::SocketProvider;

    let sockets = multicast_sockets(Some(LocalAddresses {
        is_proxied: false,
        addresses: vec![
            (Ipv4Addr::new(10, 0, 0, 1), 8),
            (Ipv4Addr::new(10, 1, 0, 1), 16),
            (Ipv4Addr::new(10, 2, 0, 1), 16),
        ],
    }));
    for (peer, expected) in [
        ("10.9.9.9", "10.0.0.1"),
        ("10.1.9.9", "10.1.0.1"),
        ("10.2.9.9", "10.2.0.1"),
        ("192.0.2.1", "10.0.0.1"),
    ] {
        let answer = sockets.local_addr_for((peer.parse::<Ipv4Addr>().unwrap(), 5353).into());
        assert_eq!(answer.unwrap().ip().to_string(), expected, "for {peer}");
    }
    assert!(sockets.local_addr_for("[2001:db8::1]:5353".parse().unwrap()).is_err());

    let offline = multicast_sockets(Some(LocalAddresses::default()));
    assert!(offline.local_addr_for(address("10.1.0.2:5353").into()).is_err());
}

#[tokio::test]
async fn a_multicast_socket_connects_when_it_is_used() {
    let proxy = ScriptedProxy::new();
    let socket = MulticastSocket {
        proxy: proxy.client.clone(),
        socket: OnceCell::new(),
    };
    // Closing doesn't open it.
    socket.close().await.unwrap();
    assert!(socket.socket.get().is_none());

    // A receive that is dropped before the proxy answers leaves the opening to the next one.
    let dropped = tokio::time::timeout(Duration::from_millis(5), socket.recv_from(&mut [0; 100])).await;
    assert!(dropped.is_err());
    drop(proxy.listener.accept().await.unwrap());

    let question = encode_frame(Peer::Address(address("192.0.2.9:5353")), b"abc");
    let answer = [OPENED, &question[..]].concat();
    let mut buffer = [0; 100];
    let (asked, received) = proxy
        .answer(&answer, async |_| socket.recv_from(&mut buffer).await)
        .await;
    assert!(asked.ends_with(b"\x05\x81\x00\x01\x00\x00\x00\x00\x00\x00"));
    assert_eq!(received.unwrap(), (3, address("192.0.2.9:5353").into()));
}

#[tokio::test]
async fn a_refused_multicast_socket_takes_what_it_is_given() {
    let proxy = ScriptedProxy::new();
    let socket = MulticastSocket {
        proxy: proxy.client.clone(),
        socket: OnceCell::new(),
    };
    let group = MULTICAST_DNS_GROUP.into();
    let refusal = [LOGGED_IN, b"\x05\x01\x00\x01\x00\x00\x00\x00\x00\x00"].concat();
    let (_, sent) = proxy
        .answer(&refusal, async |_| socket.send_to(b"abc", group).await)
        .await;
    assert_eq!(sent.unwrap(), 3);
    // It doesn't ask again, or it would wait for an answer here.
    assert!(soon(socket.recv_from(&mut [0; 100])).await.is_err());
}
