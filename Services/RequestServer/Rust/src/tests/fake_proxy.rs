/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! A stand-in for the proxy behind the proxy socket, which only leads to servers of the test.

use std::collections::HashMap;
use std::net::Ipv4Addr;
use std::os::unix::net::UnixListener as StdUnixListener;
use std::path::PathBuf;
use std::sync::{Arc, Mutex, MutexGuard, PoisonError};

use ak::Base64Alphabet;
use libipc_rust::wire::ByteString;
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::{TcpStream, UnixListener, UnixStream};
use tokio::sync::oneshot;
use tokio::task::JoinSet;

use super::harness::{TemporaryDirectory, TestService, default_options};
use crate::ipc_types::{HTTP_ProxyCredentials, request_server_control};
use crate::server::Options;

/// Where a UDP tunnel is to go comes after this, as "HOST/PORT/" (RFC 9298).
const UDP_TARGET_PREFIX: &str = "/.well-known/masque/udp/";

/// What the proxy answers for a target that the test gave it nothing for: that the site cannot be reached.
const NO_ROUTE: &[u8] = b"HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";

/// What libcurl asked the proxy for.
#[derive(Clone, Debug)]
pub struct ProxyRequest {
    /// Whether the tunnel is one for UDP, which HTTP/3 goes over, rather than for TCP.
    pub is_udp: bool,
    /// Where the tunnel is to go, as "HOST:PORT".
    pub target: String,
    /// The value of the Proxy-Authorization header, or nothing if there was none.
    pub authorization: String,
    /// All of the request, for what is not to be in it.
    pub head: String,
}

impl ProxyRequest {
    fn parse(head: String) -> Self {
        let mut request_line = head.lines().next().unwrap_or_default().split(' ');
        let (method, uri) = (request_line.next(), request_line.next().unwrap_or_default());
        let udp_target = uri.split_once(UDP_TARGET_PREFIX).map(|(_, target)| target);
        let target = match udp_target {
            Some(target) => target.trim_end_matches('/').replace('/', ":").replace("%3A", ":"),
            None => {
                assert_eq!(
                    method,
                    Some("CONNECT"),
                    "libcurl only asks the proxy for tunnels: {head}"
                );
                uri.to_owned()
            }
        };
        let authorization = head
            .lines()
            .filter_map(|line| line.split_once(": "))
            .find(|(name, _)| name.eq_ignore_ascii_case("Proxy-Authorization"))
            .map(|(_, value)| value.to_owned())
            .unwrap_or_default();
        Self {
            is_udp: udp_target.is_some(),
            target,
            authorization,
            head,
        }
    }
}

#[derive(Clone)]
enum Answer {
    TunnelTo(u16),
    Bytes(Arc<[u8]>),
}

#[derive(Default)]
struct State {
    connection_count: usize,
    requests: Vec<ProxyRequest>,
    /// What to do about each target, by whether it is one for UDP.
    answers: HashMap<(bool, String), Answer>,
    open_tunnel_count: usize,
}

type SharedState = Arc<Mutex<State>>;

fn lock(state: &SharedState) -> MutexGuard<'_, State> {
    state.lock().unwrap_or_else(PoisonError::into_inner)
}

/// Listens on a UNIX socket until it is dropped, on a thread of its own, so that it can be there before the service.
pub struct FakeProxy {
    state: SharedState,
    directory: TemporaryDirectory,
    stop: Option<oneshot::Sender<()>>,
    thread: Option<std::thread::JoinHandle<()>>,
}

impl FakeProxy {
    pub fn start() -> Self {
        // NB: The address of a UNIX socket has room for a path of 107 bytes.
        let directory = TemporaryDirectory::new("proxy");
        let listener = StdUnixListener::bind(directory.path().join("p.sock")).expect("a socket for the proxy");
        listener
            .set_nonblocking(true)
            .expect("the socket of the proxy does not block");

        let state = SharedState::default();
        let (stop, stopped) = oneshot::channel();
        let thread = std::thread::spawn({
            let state = state.clone();
            move || {
                let runtime = tokio::runtime::Builder::new_current_thread()
                    .enable_io()
                    .build()
                    .expect("the runtime of the proxy starts");
                runtime.block_on(async {
                    let listener = UnixListener::from_std(listener).expect("the runtime takes the socket");
                    tokio::select! {
                        () = serve(&listener, &state) => {}
                        _ = stopped => {}
                    }
                });
            }
        });
        Self {
            state,
            directory,
            stop: Some(stop),
            thread: Some(thread),
        }
    }

    pub fn path(&self) -> PathBuf {
        self.directory.path().join("p.sock")
    }

    /// What the service is started with to use the proxy. A test that needs other options as well sets `proxy_socket`
    /// to the path of the proxy.
    pub fn options(&self) -> Options {
        Options {
            proxy_socket: Some(self.path()),
            ..default_options()
        }
    }

    /// Has TCP tunnels to a "HOST:PORT" that are asked for from now on lead to a server on this machine.
    pub fn route(&self, target: &str, loopback_port: u16) {
        self.set_answer(false, target, Answer::TunnelTo(loopback_port));
    }

    /// Has the proxy answer whoever asks for a TCP tunnel to a "HOST:PORT" from now on with these bytes, and then close
    /// the connection.
    pub fn answer(&self, target: &str, bytes: impl AsRef<[u8]>) {
        self.set_answer(false, target, Answer::Bytes(bytes.as_ref().into()));
    }

    /// Like `answer()`, for UDP tunnels.
    pub fn answer_udp(&self, target: &str, bytes: impl AsRef<[u8]>) {
        self.set_answer(true, target, Answer::Bytes(bytes.as_ref().into()));
    }

    fn set_answer(&self, is_udp: bool, target: &str, answer: Answer) {
        lock(&self.state).answers.insert((is_udp, target.to_owned()), answer);
    }

    /// How many connections were made to the proxy, whether or not anything was asked for on them.
    pub fn connection_count(&self) -> usize {
        lock(&self.state).connection_count
    }

    /// What the proxy was asked for, in the order that it came.
    pub fn requests(&self) -> Vec<ProxyRequest> {
        lock(&self.state).requests.clone()
    }

    /// How many tunnels there are that libcurl has not closed, and that the proxy did not lose the server of.
    pub fn open_tunnels(&self) -> usize {
        lock(&self.state).open_tunnel_count
    }
}

impl Drop for FakeProxy {
    fn drop(&mut self) {
        drop(self.stop.take());
        if let Some(thread) = self.thread.take() {
            let result = thread.join();
            // NB: A second panic would end the test process without a word on the first.
            if !std::thread::panicking() {
                result.expect("the proxy does not panic");
            }
        }
    }
}

async fn serve(listener: &UnixListener, state: &SharedState) {
    let mut connections = JoinSet::new();
    loop {
        tokio::select! {
            accepted = listener.accept() => {
                let (client, _) = accepted.expect("the proxy accepts connections");
                lock(state).connection_count += 1;
                connections.spawn(serve_connection(client, state.clone()));
            }
            Some(result) = connections.join_next() => result.expect("a connection of the proxy does not panic"),
        }
    }
}

async fn serve_connection(mut client: UnixStream, state: SharedState) {
    let mut head = Vec::new();
    let mut buffer = [0; 4096];
    while !head.ends_with(b"\r\n\r\n") {
        match client.read(&mut buffer).await {
            Ok(0) | Err(_) => return,
            // NB: libcurl sends nothing more until it has an answer.
            Ok(byte_count) => head.extend_from_slice(&buffer[..byte_count]),
        }
    }
    let request = ProxyRequest::parse(String::from_utf8(head).expect("libcurl asks in ASCII"));
    let answer = {
        let mut state = lock(&state);
        let answer = state.answers.get(&(request.is_udp, request.target.clone())).cloned();
        state.requests.push(request);
        answer.unwrap_or(Answer::Bytes(NO_ROUTE.into()))
    };
    match answer {
        Answer::Bytes(bytes) => {
            let _ = client.write_all(&bytes).await;
        }
        Answer::TunnelTo(port) => {
            let server = TcpStream::connect((Ipv4Addr::LOCALHOST, port))
                .await
                .expect("the test listens where it leads a tunnel to");
            let _open_tunnel = OpenTunnel::new(state);
            if client.write_all(b"HTTP/1.1 200 OK\r\n\r\n").await.is_ok() {
                carry(client, server).await;
            }
        }
    }
}

async fn carry(client: UnixStream, server: TcpStream) {
    let (mut from_client, mut to_client) = client.into_split();
    let (mut from_server, mut to_server) = server.into_split();
    let to_client = async {
        let _ = tokio::io::copy(&mut from_server, &mut to_client).await;
        let _ = to_client.shutdown().await;
        std::future::pending::<()>().await;
    };
    // NB: libcurl closes both directions at once, so nobody is there to take more once it sends no more. A server that
    //     does not react to that keeps no tunnel open.
    tokio::select! {
        _ = tokio::io::copy(&mut from_client, &mut to_server) => {}
        () = to_client => {}
    }
}

/// Counts a tunnel for as long as it lives, however it ends.
struct OpenTunnel(SharedState);

impl OpenTunnel {
    fn new(state: SharedState) -> Self {
        lock(&state).open_tunnel_count += 1;
        Self(state)
    }
}

impl Drop for OpenTunnel {
    fn drop(&mut self) {
        lock(&self.0).open_tunnel_count -= 1;
    }
}

/// The Proxy-Authorization header of a session with these credentials.
pub fn authorization(username: &str, password: &str) -> String {
    let credentials = ak::encode_base64(
        format!("{username}:{password}").as_bytes(),
        Base64Alphabet::Base64,
        false,
    );
    format!("Basic {}", String::from_utf16_lossy(&credentials.to_utf16()))
}

/// Sets the credentials that the session names itself with to the proxy, and waits until the service uses them. The
/// service reads what the UI process sends and what a client sends on a thread apiece, so a request that a client
/// starts next could otherwise get there first.
pub async fn set_credentials(service: &mut TestService, credentials: Option<(&str, &str)>) {
    service.post(request_server_control::messages::SetProxyCredentials {
        credentials: credentials.map(|(username, password)| HTTP_ProxyCredentials {
            username: ByteString(username.as_bytes().to_vec()),
            password: ByteString(password.as_bytes().to_vec()),
        }),
    });
    service.wait_until_messages_are_handled().await;
}
