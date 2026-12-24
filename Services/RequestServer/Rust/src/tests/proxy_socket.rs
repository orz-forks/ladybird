/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! With a proxy socket, everything goes through the proxy behind it, and nothing is looked up or connected to
//! otherwise.

use std::time::Duration;

use libhttp_rust::cache::CacheMode;
use libipc_rust::ReplyTo;
use libipc_rust::wire::ByteString;
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::{TcpListener, UdpSocket};

use super::alternative_services::serve_requests;
use super::certificate_exceptions::{
    CA_CERTIFICATE, DEVICE_NAME_CERTIFICATE, DEVICE_NAME_KEY, options_trusting, start_server,
};
use super::cookie_responses::{answer_cookie_request, take_cookie_request};
use super::fake_proxy::{FakeProxy, authorization, set_credentials};
use super::harness::{
    TIMEOUT, TemporaryDirectory, TestClient, TestHttpServer, TestService, default_options, header, run_test,
    start_request, websocket_accept_for_key, wire_url,
};
use super::network_usage::start_websocket_server;
use super::scripted_http_server::{AfterLastPiece, ScriptedHttpServer, ServerResponse};
use super::shared_connections::KeepAliveServer;
use super::tls_server::{ApplicationProtocol, TlsServer, TlsStream};
use crate::ipc_types::{
    HTTP_CacheMode, HTTP_Cookie_IncludeCredentials, HTTP_Cookie_SameSiteContext, HTTP_Cookie_SameSiteStatus,
    RequestServer_CacheLevel, RequestServer_SiteBinding, Requests_NetworkError, request_client, request_server,
    request_server_control, request_server_control_client,
};
use crate::server::Options;

const CREDENTIALS: Option<(&str, &str)> = Some(("work", "secret"));

const RESPONSE: &str = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nhi";

/// A request that asks the UI process for nothing.
fn request(request_id: u64, url: &str) -> request_server::messages::StartRequest {
    request_server::messages::StartRequest {
        cache_mode: HTTP_CacheMode(CacheMode::NoStore),
        include_credentials: HTTP_Cookie_IncludeCredentials::No,
        ..start_request(request_id, url)
    }
}

fn websocket(websocket_id: u64, url: &str) -> request_server::messages::WebsocketConnect {
    request_server::messages::WebsocketConnect {
        websocket_id,
        url: wire_url(url),
        network_isolation_key: None,
        origin: ByteString(b"https://device.test".to_vec()),
        protocols: Vec::new(),
        extensions: Vec::new(),
        additional_request_headers: Vec::new(),
        originating_page_id: 0,
        same_site_context: HTTP_Cookie_SameSiteContext {
            status: HTTP_Cookie_SameSiteStatus::CrossSite,
            is_top_level_navigation: false,
            is_safe_method: false,
        },
        include_credentials: HTTP_Cookie_IncludeCredentials::No,
        web_request_type: ByteString(Vec::new()),
        web_request_document_url: None,
        web_request_document_namespace_id: None,
        web_request_document_local_id: None,
    }
}

fn preconnect(request_id: u64, url: &str) -> request_server::messages::EnsureConnection {
    request_server::messages::EnsureConnection {
        request_id,
        url: wire_url(url),
        cache_level: RequestServer_CacheLevel::CreateConnection,
    }
}

async fn connect_client(service: &mut TestService) -> TestClient {
    service.connect_client(RequestServer_SiteBinding::Unrestricted).await
}

async fn fetch(client: &mut TestClient, request_id: u64, url: &str) -> Option<Requests_NetworkError> {
    client.post(request(request_id, url));
    client.wait_for_request_finished(request_id).await.network_error
}

/// Returns whether a WebSocket completes its opening handshake.
async fn connect_websocket(client: &mut TestClient, websocket_id: u64, url: &str) -> bool {
    client.post(websocket(websocket_id, url));
    client
        .wait_for(|message| match message {
            request_client::Message::WebsocketConnected(connected) if connected.websocket_id == websocket_id => {
                Some(true)
            }
            request_client::Message::WebsocketErrored(errored) if errored.websocket_id == websocket_id => Some(false),
            _ => None,
        })
        .await
}

/// Fails the test when the service has the UI process look a name up.
fn expect_no_lookup(message: &request_server_control_client::Message) {
    if let request_server_control_client::Message::ResolveHostWithSystemResolver(resolve) = message {
        panic!(
            "the service looks {} up",
            String::from_utf8_lossy(&resolve.host.0).into_owned()
        );
    }
}

/// Waits for `done`, during which no name may be looked up.
async fn without_lookups<Output>(service: &mut TestService, done: impl Future<Output = Output>) -> Output {
    service
        .handle_messages_until(done, |_, message, _: ReplyTo| expect_no_lookup(&message))
        .await
}

/// A DNS server that the session is set to use and that never answers.
struct SilentDnsServer(UdpSocket);

impl SilentDnsServer {
    async fn start(service: &TestService) -> Self {
        let server = Self(
            UdpSocket::bind("127.0.0.1:0")
                .await
                .expect("a local port for the DNS server"),
        );
        service.post(request_server_control::messages::SetDnsServer {
            host_or_address: ByteString(b"127.0.0.1".to_vec()),
            port: server.port(),
            use_tls: false,
            validate_dnssec_locally: false,
        });
        server
    }

    fn port(&self) -> u16 {
        self.0.local_addr().expect("the address of the DNS server").port()
    }

    async fn expect_no_query(&self) {
        let mut buffer = [0; 512];
        let query = tokio::time::timeout(Duration::from_millis(100), self.0.recv_from(&mut buffer)).await;
        assert!(query.is_err(), "the service asks the DNS server");
    }
}

#[test]
fn http_requests_tunnel_with_the_http_username() {
    let proxy = FakeProxy::start();
    run_test(proxy.options(), async |mut service| {
        set_credentials(&mut service, CREDENTIALS).await;
        let server = TestHttpServer::start(RESPONSE).await;
        proxy.route("origin.example:80", server.port());

        let mut client = connect_client(&mut service).await;
        client.post(request_server::messages::StartRequest {
            request_headers: vec![header("X-For-The-Origin", "1")],
            ..request(1, "http://origin.example/resource")
        });
        assert_eq!(client.wait_for_request_finished(1).await.network_error, None);
        assert_eq!(client.read_whole_body(1).await, b"hi");

        let [asked] = &proxy.requests()[..] else {
            panic!("the request takes one tunnel: {:?}", proxy.requests());
        };
        assert!(!asked.is_udp);
        assert_eq!(asked.target, "origin.example:80");
        assert_eq!(asked.authorization, authorization("work.http", "secret"));
        assert!(!asked.head.contains("X-For-The-Origin"), "{}", asked.head);

        let [head] = &server.request_heads()[..] else {
            panic!("the origin gets one request: {:?}", server.request_heads());
        };
        assert!(head.starts_with("GET /resource HTTP/1.1\r\n"), "{head}");
        assert!(head.contains("X-For-The-Origin: 1"), "{head}");
        assert!(!head.to_ascii_lowercase().contains("proxy-"), "{head}");
    });
}

#[test]
fn https_requests_and_websockets_use_their_username() {
    let proxy = FakeProxy::start();
    let directory = TemporaryDirectory::new("proxy-socket");
    let options = Options {
        proxy_socket: Some(proxy.path()),
        ..options_trusting(Some(CA_CERTIFICATE), &directory)
    };
    run_test(options, async |mut service| {
        set_credentials(&mut service, CREDENTIALS).await;
        let tls_server = start_server(DEVICE_NAME_CERTIFICATE, DEVICE_NAME_KEY);
        proxy.route("device.test:443", tls_server.port());
        let (websocket_url, websocket_server) = start_websocket_server("hello").await;
        let websocket_port = websocket_url.trim_end_matches('/').rsplit(':').next();
        let websocket_port = websocket_port.and_then(|port| port.parse().ok());
        proxy.route("device.test:80", websocket_port.expect("a URL with a port"));

        let mut client = connect_client(&mut service).await;
        assert_eq!(fetch(&mut client, 1, "https://device.test/").await, None);
        assert!(connect_websocket(&mut client, 1, "wss://device.test/").await);
        assert!(connect_websocket(&mut client, 2, "ws://device.test/").await);

        let asked: Vec<_> = proxy
            .requests()
            .into_iter()
            .map(|request| (request.target, request.authorization))
            .collect();
        let secure = ("device.test:443".to_owned(), authorization("work", "secret"));
        let insecure = ("device.test:80".to_owned(), authorization("work.http", "secret"));
        assert_eq!(asked, [secure.clone(), secure, insecure]);

        websocket_server.abort();
    });
}

#[test]
fn nothing_that_a_page_loads_is_looked_up() {
    for has_dns_server in [false, true] {
        let proxy = FakeProxy::start();
        run_test(proxy.options(), async |mut service| {
            let dns_server = if has_dns_server {
                Some(SilentDnsServer::start(&service).await)
            } else {
                None
            };
            set_credentials(&mut service, CREDENTIALS).await;
            let server = TestHttpServer::start(RESPONSE).await;
            proxy.route("origin.example:80", server.port());

            let mut client = connect_client(&mut service).await;
            without_lookups(&mut service, async {
                assert_eq!(fetch(&mut client, 1, "http://origin.example/").await, None);
                // The proxy leads nowhere for these, which is enough to see that it was asked.
                assert!(!connect_websocket(&mut client, 1, "ws://websocket.example/").await);
                client.post(preconnect(2, "https://preconnect.example/"));
                client.read_messages_until(|_| proxy.requests().len() == 3).await;
            })
            .await;

            let targets: Vec<_> = proxy.requests().into_iter().map(|request| request.target).collect();
            assert_eq!(
                targets,
                ["origin.example:80", "websocket.example:80", "preconnect.example:443"]
            );
            if let Some(dns_server) = dns_server {
                dns_server.expect_no_query().await;
            }
        });
    }
}

#[test]
fn clients_can_have_no_name_looked_up() {
    let lookup = |host: &str, cache_only| request_server::messages::ResolveHost {
        host: ByteString(host.as_bytes().to_vec()),
        cache_only,
        bypass_cache: false,
    };

    // NB: The session has no proxy at all when it has no credentials, but the names are as much of a secret then.
    for (credentials, has_dns_server) in [(None, false), (None, true), (CREDENTIALS, false), (CREDENTIALS, true)] {
        let proxy = FakeProxy::start();
        run_test(proxy.options(), async |mut service| {
            let dns_server = if has_dns_server {
                Some(SilentDnsServer::start(&service).await)
            } else {
                None
            };
            set_credentials(&mut service, credentials).await;

            let mut client = connect_client(&mut service).await;
            without_lookups(&mut service, async {
                let resolve = client.call(lookup("origin.example", false));
                let resolved = client.answer(resolve).await;
                assert!(resolved.addresses.is_empty());
                assert!(resolved.canonical_name.0.is_empty());

                let probe = client.call(request_server::messages::ProbeHost {
                    host: ByteString(b"router".to_vec()),
                });
                let probed = client.answer(probe).await;
                assert!(probed.addresses.is_empty());
                assert!(probed.canonical_name.0.is_empty());

                // The resolver answers for this name by itself elsewhere, whether or not it may ask anyone.
                let resolve = client.call(lookup("localhost", true));
                assert!(client.answer(resolve).await.addresses.is_empty());
            })
            .await;

            if let Some(dns_server) = dns_server {
                dns_server.expect_no_query().await;
            }
            assert_eq!(proxy.connection_count(), 0);
        });
    }
}

#[test]
fn no_dns_server_is_detected() {
    for credentials in [None, CREDENTIALS] {
        let proxy = FakeProxy::start();
        run_test(proxy.options(), async |mut service| {
            set_credentials(&mut service, credentials).await;
            let dns_server = SilentDnsServer::start(&service).await;
            for host in ["dns.example", "127.0.0.1"] {
                let detection = request_server_control::messages::DetectDnsServer {
                    host: ByteString(host.as_bytes().to_vec()),
                    port: dns_server.port(),
                };
                let detected = service
                    .call_observing(TIMEOUT, detection, |(message, _)| expect_no_lookup(&message))
                    .await;
                assert!(detected.server.0.is_empty());
            }
            dns_server.expect_no_query().await;
            assert_eq!(proxy.connection_count(), 0);
        });
    }
}

#[test]
fn requests_without_credentials_fail_without_a_connection() {
    let proxy = FakeProxy::start();
    run_test(proxy.options(), async |mut service| {
        let server = TestHttpServer::start(RESPONSE).await;
        proxy.route("origin.example:80", server.port());

        let mut client = connect_client(&mut service).await;
        without_lookups(&mut service, async {
            client.post(preconnect(1, "http://origin.example/"));
            assert_eq!(
                fetch(&mut client, 2, "http://origin.example/").await,
                Some(Requests_NetworkError::ProxyFailed)
            );
            assert!(!connect_websocket(&mut client, 1, "ws://origin.example/").await);
        })
        .await;

        // The client is served once the session has credentials, and no longer once it has none.
        set_credentials(&mut service, CREDENTIALS).await;
        assert_eq!(fetch(&mut client, 3, "http://origin.example/").await, None);
        set_credentials(&mut service, None).await;
        assert_eq!(
            fetch(&mut client, 4, "http://origin.example/").await,
            Some(Requests_NetworkError::ProxyFailed)
        );

        // The proxy takes connections in the order that they were made, so it would have seen one of a request before
        // the one that it served.
        assert_eq!(proxy.connection_count(), 1);
        assert_eq!(server.request_heads().len(), 1);
    });
}

#[test]
fn without_a_proxy_socket_credentials_change_nothing() {
    run_test(default_options(), async |mut service| {
        set_credentials(&mut service, CREDENTIALS).await;
        let server = TestHttpServer::start(RESPONSE).await;
        let mut client = connect_client(&mut service).await;
        assert_eq!(fetch(&mut client, 1, &server.url("/")).await, None);
        assert!(server.request_heads()[0].starts_with("GET / HTTP/1.1\r\n"));
    });
}

/// Makes a request that extensions listen to, and returns what they are told is the address of the server, first with
/// the headers of the response, if there is one, and then as the request finishes.
async fn addresses_told_to_extensions(
    service: &mut TestService,
    client: &TestClient,
    request_id: u64,
    url: &str,
) -> Vec<ByteString> {
    client.post(request_server::messages::StartRequest {
        web_request_type: ByteString(b"xmlhttprequest".to_vec()),
        ..request(request_id, url)
    });
    let mut addresses = Vec::new();
    loop {
        let (message, to) = service.wait_for_request(|message, to| Some((message, to))).await;
        match message {
            request_server_control_client::Message::WebRequestHeadersReceived(received) => {
                addresses.push(received.ip);
                libipc_rust::Reply::new(to).send(
                    request_server_control_client::messages::WebRequestHeadersReceivedResponse {
                        decision: Default::default(),
                    },
                );
            }
            request_server_control_client::Message::WebRequestFinished(finished) => {
                addresses.push(finished.ip);
                return addresses;
            }
            _ => {}
        }
    }
}

/// Has extensions listen to the headers of responses and to the end of requests.
async fn intercept_web_requests(service: &mut TestService) {
    service
        .set_web_request_interception(request_server_control::messages::SetWebRequestInterception {
            before_request: false,
            before_send_headers: false,
            headers_received: true,
            finished: true,
            request_body_url_patterns: Vec::new(),
            observed_url_patterns: Vec::new(),
        })
        .await;
}

#[test]
fn extensions_see_no_peer_address() {
    let proxy = FakeProxy::start();
    run_test(proxy.options(), async |mut service| {
        set_credentials(&mut service, CREDENTIALS).await;
        intercept_web_requests(&mut service).await;
        let server = TestHttpServer::start(RESPONSE).await;
        proxy.route("origin.example:80", server.port());

        let client = connect_client(&mut service).await;
        let nothing = ByteString::default();
        // NB: What libcurl believes to be the address of the proxy is one that nothing has.
        assert_eq!(
            addresses_told_to_extensions(&mut service, &client, 1, "http://origin.example/").await,
            [nothing.clone(), nothing.clone()]
        );
        assert_eq!(
            addresses_told_to_extensions(&mut service, &client, 2, "http://unreachable.example/").await,
            [nothing]
        );
    });

    run_test(default_options(), async |mut service| {
        intercept_web_requests(&mut service).await;
        let server = TestHttpServer::start(RESPONSE).await;
        let client = connect_client(&mut service).await;
        let address = ByteString(b"127.0.0.1".to_vec());
        assert_eq!(
            addresses_told_to_extensions(&mut service, &client, 1, &server.url("/")).await,
            [address.clone(), address]
        );
    });
}

/// What the proxy answers when it makes no tunnel.
fn refusal(status: &str) -> String {
    format!("HTTP/1.1 {status}\r\nContent-Length: 0\r\nConnection: close\r\n\r\n")
}

#[test]
fn proxy_answers_become_network_errors() {
    let answers = [
        (refusal("400 Bad Request"), Requests_NetworkError::ProxyFailed),
        (
            refusal("407 Proxy Authentication Required"),
            Requests_NetworkError::ProxyFailed,
        ),
        (
            refusal("407 Proxy Authentication Required\r\nProxy-Authenticate: Basic realm=\"proxy\""),
            Requests_NetworkError::ProxyFailed,
        ),
        (refusal("502 Bad Gateway"), Requests_NetworkError::UnableToConnect),
        (refusal("503 Service Unavailable"), Requests_NetworkError::ProxyFailed),
        (refusal("504 Gateway Timeout"), Requests_NetworkError::TimeoutReached),
        (
            refusal("530 Name Not Found"),
            Requests_NetworkError::UnableToResolveHost,
        ),
    ];

    let proxy = FakeProxy::start();
    run_test(proxy.options(), async |mut service| {
        set_credentials(&mut service, CREDENTIALS).await;
        let mut client = connect_client(&mut service).await;
        let mut request_id = 0;
        for (answer, network_error) in answers {
            for (url, target) in [
                ("http://origin.example/", "origin.example:80"),
                ("https://origin.example/", "origin.example:443"),
            ] {
                proxy.answer(target, &answer);
                request_id += 1;
                assert_eq!(
                    fetch(&mut client, request_id, url).await,
                    Some(network_error),
                    "{answer}"
                );
                // NB: Asking again would give the same answer, whatever it is.
                assert_eq!(proxy.connection_count(), request_id as usize, "{answer}");
            }
        }
    });
}

#[test]
fn a_proxy_that_does_not_answer_is_the_proxys_failure() {
    let proxy = FakeProxy::start();
    run_test(proxy.options(), async |mut service| {
        set_credentials(&mut service, CREDENTIALS).await;
        let mut client = connect_client(&mut service).await;
        for (index, answer) in ["", "HTTP/1.1 200", "garbage\r\n\r\n"].into_iter().enumerate() {
            proxy.answer("origin.example:443", answer);
            assert_eq!(
                fetch(&mut client, index as u64, "https://origin.example/").await,
                Some(Requests_NetworkError::ProxyFailed),
                "{answer:?}"
            );
        }
    });

    // Nothing listens at the path.
    let directory = TemporaryDirectory::new("proxy-socket");
    let options = Options {
        proxy_socket: Some(directory.path().join("p.sock")),
        ..default_options()
    };
    run_test(options, async |mut service| {
        set_credentials(&mut service, CREDENTIALS).await;
        let mut client = connect_client(&mut service).await;
        assert_eq!(
            fetch(&mut client, 1, "https://origin.example/").await,
            Some(Requests_NetworkError::ProxyFailed)
        );
    });
}

// What comes after the tunnel is up is between libcurl and the origin.
#[test]
fn a_failure_after_the_tunnel_is_up_is_not_the_proxys() {
    let proxy = FakeProxy::start();
    run_test(proxy.options(), async |mut service| {
        set_credentials(&mut service, CREDENTIALS).await;
        let mut client = connect_client(&mut service).await;
        proxy.answer("origin.example:443", "HTTP/1.1 200 OK\r\n\r\n");
        assert_eq!(
            fetch(&mut client, 1, "https://origin.example/").await,
            Some(Requests_NetworkError::SSLHandshakeFailed)
        );
        proxy.answer("origin.example:80", "HTTP/1.1 200 OK\r\n\r\n");
        assert_eq!(
            fetch(&mut client, 2, "http://origin.example/").await,
            Some(Requests_NetworkError::Unknown)
        );
    });
}

/// A server that answers the first request of a connection well, and the second one with these bytes.
async fn start_server_that_breaks_its_second_answer(second_answer: &'static [u8]) -> u16 {
    let listener = TcpListener::bind(("127.0.0.1", 0))
        .await
        .expect("a local port to listen on");
    let port = listener.local_addr().expect("the address of the listener").port();
    tokio::task::spawn_local(async move {
        while let Ok((mut socket, _)) = listener.accept().await {
            let mut buffer = [0; 4096];
            for answer in [
                b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nhi".as_slice(),
                second_answer,
            ] {
                // NB: The head of a request without a body arrives in one piece on this machine.
                if !matches!(socket.read(&mut buffer).await, Ok(1..)) || socket.write_all(answer).await.is_err() {
                    break;
                }
            }
        }
    });
    port
}

// NB: libcurl knows no answer of the proxy for a request that uses a tunnel again, as when there was none.
#[test]
fn a_reused_connection_that_breaks_is_not_the_proxys_failure() {
    let broken_chunk = b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\n".as_slice();
    for second_answer in [broken_chunk, b"nonsense\r\n\r\n"] {
        let proxy = FakeProxy::start();
        run_test(proxy.options(), async |mut service| {
            set_credentials(&mut service, CREDENTIALS).await;
            let port = start_server_that_breaks_its_second_answer(second_answer).await;
            proxy.route("origin.example:80", port);
            let mut client = connect_client(&mut service).await;
            assert_eq!(fetch(&mut client, 1, "http://origin.example/").await, None);
            assert_eq!(proxy.open_tunnels(), 1);
            assert_eq!(
                fetch(&mut client, 2, "http://origin.example/").await,
                Some(Requests_NetworkError::Unknown)
            );
            assert_eq!(proxy.connection_count(), 1);
            client.read_messages_until(|_| proxy.open_tunnels() == 0).await;
        });
    }
}

#[test]
fn extensions_see_a_failed_websocket_as_a_proxy_failure() {
    let proxy = FakeProxy::start();
    run_test(proxy.options(), async |mut service| {
        set_credentials(&mut service, CREDENTIALS).await;
        intercept_web_requests(&mut service).await;
        let client = connect_client(&mut service).await;
        for (websocket_id, status, network_error) in [
            (1, "503 Service Unavailable", Requests_NetworkError::ProxyFailed),
            (2, "530 Name Not Found", Requests_NetworkError::UnableToResolveHost),
        ] {
            proxy.answer("origin.example:443", refusal(status));
            client.post(request_server::messages::WebsocketConnect {
                web_request_type: ByteString(b"websocket".to_vec()),
                ..websocket(websocket_id, "wss://origin.example/")
            });
            let reported = service
                .wait_for(|message| match message {
                    request_server_control_client::Message::WebRequestFinished(finished) => Some(finished),
                    _ => None,
                })
                .await;
            assert_eq!(reported.network_error, Some(network_error));
        }
    });
}

// HTTP/3 is an offer of the origin's, so a proxy that does not take part in it fails no request.
#[test]
fn a_refused_udp_tunnel_is_never_shown() {
    let proxy = FakeProxy::start();
    let directory = TemporaryDirectory::new("proxy-socket");
    let options = Options {
        proxy_socket: Some(proxy.path()),
        ..options_trusting(Some(CA_CERTIFICATE), &directory)
    };
    run_test(options, async |mut service| {
        set_credentials(&mut service, CREDENTIALS).await;
        let server = TlsServer::start(
            DEVICE_NAME_CERTIFICATE,
            DEVICE_NAME_KEY,
            ApplicationProtocol::Unnegotiated,
            |stream| {
                if stream.read_request_head().is_some() {
                    stream.write_all(
                        b"HTTP/1.1 200 OK\r\nAlt-Svc: h3=\":8443\"\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
                    );
                }
            },
        );
        proxy.route("device.test:443", server.port());
        proxy.answer_udp("device.test:8443", refusal("503 Service Unavailable"));

        let mut client = connect_client(&mut service).await;
        assert_eq!(fetch(&mut client, 1, "https://device.test/").await, None);
        assert_eq!(fetch(&mut client, 2, "https://device.test/").await, None);

        let asked: Vec<_> = proxy
            .requests()
            .into_iter()
            .map(|request| (request.is_udp, request.target, request.authorization))
            .collect();
        let work = authorization("work", "secret");
        let tcp = (false, "device.test:443".to_owned(), work.clone());
        assert_eq!(asked, [tcp.clone(), (true, "device.test:8443".to_owned(), work), tcp]);
    });
}

const SHORT_IDLE_TIMEOUT: Duration = Duration::from_millis(300);

async fn wait_for_open_tunnels(client: &mut TestClient, proxy: &FakeProxy, count: usize) {
    client.read_messages_until(|_| proxy.open_tunnels() == count).await;
}

#[test]
fn idle_connections_are_closed() {
    let proxy = FakeProxy::start();
    let options = Options {
        idle_connection_timeout: SHORT_IDLE_TIMEOUT,
        ..proxy.options()
    };
    run_test(options, async |mut service| {
        set_credentials(&mut service, CREDENTIALS).await;
        let server = KeepAliveServer::start().await;
        proxy.route("first.example:80", server.port);
        proxy.route("second.example:80", server.port);
        let mut client = connect_client(&mut service).await;
        for round in 1..=2 {
            for (request_id, url) in [(1, "http://first.example/"), (2, "http://second.example/")] {
                assert_eq!(fetch(&mut client, 10 * round + request_id, url).await, None);
            }
            wait_for_open_tunnels(&mut client, &proxy, 0).await;
            assert_eq!(server.accepted.get() as u64, 2 * round);
        }
    });
}

// A client says goodbye before it closes a TLS connection, and waits for the server to do so as well.
#[test]
fn an_idle_connection_to_a_silent_tls_server_is_closed() {
    let proxy = FakeProxy::start();
    let directory = TemporaryDirectory::new("proxy-socket");
    let options = Options {
        proxy_socket: Some(proxy.path()),
        idle_connection_timeout: SHORT_IDLE_TIMEOUT,
        ..options_trusting(Some(CA_CERTIFICATE), &directory)
    };
    run_test(options, async |mut service| {
        set_credentials(&mut service, CREDENTIALS).await;
        let (stop, stopped) = std::sync::mpsc::channel::<()>();
        let server = TlsServer::start(
            DEVICE_NAME_CERTIFICATE,
            DEVICE_NAME_KEY,
            ApplicationProtocol::Unnegotiated,
            move |stream| {
                if stream.read_request_head().is_some() {
                    stream.write_all(b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nhi");
                    let _ = stopped.recv();
                }
            },
        );
        // NB: The server waits for its thread as it goes away, so this has to go first.
        let _stop = stop;
        proxy.route("device.test:443", server.port());

        let mut client = connect_client(&mut service).await;
        assert_eq!(fetch(&mut client, 1, "https://device.test/").await, None);
        wait_for_open_tunnels(&mut client, &proxy, 0).await;
    });
}

#[test]
fn running_transfers_outlive_idle_connections() {
    let proxy = FakeProxy::start();
    let options = Options {
        idle_connection_timeout: SHORT_IDLE_TIMEOUT,
        ..proxy.options()
    };
    run_test(options, async |mut service| {
        set_credentials(&mut service, CREDENTIALS).await;
        let mut server = KeepAliveServer::start().await;
        proxy.route("busy.example:80", server.port);
        proxy.route("idle.example:80", server.port);

        let mut client = connect_client(&mut service).await;
        client.post(request(1, "http://busy.example/hold"));
        let release = server.next_response().await;
        assert_eq!(fetch(&mut client, 2, "http://idle.example/").await, None);
        assert_eq!(server.accepted.get(), 2);
        wait_for_open_tunnels(&mut client, &proxy, 1).await;

        release.send(()).expect("the server still holds the response");
        assert_eq!(client.wait_for_request_finished(1).await.network_error, None);
        assert_eq!(client.read_whole_body(1).await, b"hi");
        // The connection is idle as well from here on.
        wait_for_open_tunnels(&mut client, &proxy, 0).await;
    });
}

#[test]
fn a_paused_download_outlives_idle_connections() {
    // More than the service takes in for a client that does not read it.
    const BODY_SIZE: usize = 24 * 1024 * 1024;

    let proxy = FakeProxy::start();
    let options = Options {
        idle_connection_timeout: SHORT_IDLE_TIMEOUT,
        ..proxy.options()
    };
    run_test(options, async |mut service| {
        set_credentials(&mut service, CREDENTIALS).await;
        let mut response = format!("HTTP/1.1 200 OK\r\nContent-Length: {BODY_SIZE}\r\n\r\n").into_bytes();
        response.resize(response.len() + BODY_SIZE, b'x');
        let download_server = TestHttpServer::start(response).await;
        proxy.route("download.example:80", download_server.port());
        let server = KeepAliveServer::start().await;
        proxy.route("idle.example:80", server.port);

        let mut client = connect_client(&mut service).await;
        client.never_read_response_of(1);
        client.post(request(1, "http://download.example/"));
        client.wait_for_headers(1).await;
        assert_eq!(fetch(&mut client, 2, "http://idle.example/").await, None);
        wait_for_open_tunnels(&mut client, &proxy, 1).await;

        client.start_reading_response_of(1);
        assert_eq!(client.wait_for_request_to_finish(1).await.network_error, None);
        assert_eq!(client.read_whole_body(1).await.len(), BODY_SIZE);
    });
}

// A transfer is over once the service has all of the response, however long the client takes to read it.
#[test]
fn a_response_that_waits_for_its_client_keeps_no_connection() {
    // More than fits in the pipe to the client, and less than the service takes in for it.
    const BODY_SIZE: usize = 1024 * 1024;

    let proxy = FakeProxy::start();
    let options = Options {
        idle_connection_timeout: SHORT_IDLE_TIMEOUT,
        ..proxy.options()
    };
    run_test(options, async |mut service| {
        set_credentials(&mut service, CREDENTIALS).await;
        // NB: The response takes long enough for the service to look for idle connections in the middle of it, which is
        //     the only time that it would if the end of the transfer did not count.
        let server = ScriptedHttpServer::start(|_| {
            let head = format!("HTTP/1.1 200 OK\r\nContent-Length: {BODY_SIZE}\r\n\r\n");
            Some(ServerResponse {
                after_last_piece: AfterLastPiece::StayOpen,
                ..ServerResponse::in_pieces(head, &[b'x'; BODY_SIZE], BODY_SIZE / 2, 2 * SHORT_IDLE_TIMEOUT)
            })
        });
        proxy.route("origin.example:80", server.port());

        let mut client = connect_client(&mut service).await;
        client.never_read_response_of(1);
        client.post(request(1, "http://origin.example/"));
        client.wait_for_headers(1).await;
        wait_for_open_tunnels(&mut client, &proxy, 0).await;

        client.start_reading_response_of(1);
        assert_eq!(client.wait_for_request_to_finish(1).await.network_error, None);
        assert_eq!(client.read_whole_body(1).await.len(), BODY_SIZE);
    });
}

// Stopping a request does not end an HTTP/2 connection.
#[test]
fn a_connection_whose_request_was_stopped_is_idle() {
    let proxy = FakeProxy::start();
    let directory = TemporaryDirectory::new("proxy-socket");
    let options = Options {
        proxy_socket: Some(proxy.path()),
        idle_connection_timeout: SHORT_IDLE_TIMEOUT,
        ..options_trusting(Some(CA_CERTIFICATE), &directory)
    };
    run_test(options, async |mut service| {
        set_credentials(&mut service, CREDENTIALS).await;
        let http2_server = TlsServer::start(
            DEVICE_NAME_CERTIFICATE,
            DEVICE_NAME_KEY,
            ApplicationProtocol::Http2,
            |stream| {
                let mut is_first = true;
                serve_requests(stream, &[], || std::mem::take(&mut is_first));
            },
        );
        proxy.route("device.test:443", http2_server.port());
        let server = KeepAliveServer::start().await;
        proxy.route("idle.example:80", server.port);

        let mut client = connect_client(&mut service).await;
        assert_eq!(fetch(&mut client, 1, "https://device.test/").await, None);
        client.post(request(2, "https://device.test/"));
        assert_eq!(fetch(&mut client, 3, "http://idle.example/").await, None);
        wait_for_open_tunnels(&mut client, &proxy, 1).await;

        client.stop_request(2).await;
        wait_for_open_tunnels(&mut client, &proxy, 0).await;
        assert_eq!(proxy.connection_count(), 2);
    });
}

#[test]
fn quiet_websockets_are_not_idle() {
    let proxy = FakeProxy::start();
    let directory = TemporaryDirectory::new("proxy-socket");
    let options = Options {
        proxy_socket: Some(proxy.path()),
        idle_connection_timeout: SHORT_IDLE_TIMEOUT,
        ..options_trusting(Some(CA_CERTIFICATE), &directory)
    };
    run_test(options, async |mut service| {
        set_credentials(&mut service, CREDENTIALS).await;
        // Answers whatever the client sends with a message, which is a text frame.
        let websocket_server = TlsServer::start(
            DEVICE_NAME_CERTIFICATE,
            DEVICE_NAME_KEY,
            ApplicationProtocol::Unnegotiated,
            |stream| {
                let head = stream.read_request_head().unwrap_or_default();
                let Some(key) = head.lines().find_map(|line| line.strip_prefix("Sec-WebSocket-Key: ")) else {
                    return;
                };
                let accept = websocket_accept_for_key(key);
                let response = format!(
                    "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\
                     Sec-WebSocket-Accept: {accept}\r\n\r\n"
                );
                stream.write_all(response.as_bytes());
                let mut buffer = [0; 1024];
                while stream.read(&mut buffer).is_some() {
                    stream.write_all(b"\x81\x04pong");
                }
            },
        );
        proxy.route("device.test:443", websocket_server.port());
        let server = KeepAliveServer::start().await;
        proxy.route("idle.example:80", server.port);

        let mut client = connect_client(&mut service).await;
        assert!(connect_websocket(&mut client, 1, "wss://device.test/").await);
        // A connection that has been idle for less long than the WebSocket shows when enough time has gone by.
        assert_eq!(fetch(&mut client, 1, "http://idle.example/").await, None);
        wait_for_open_tunnels(&mut client, &proxy, 1).await;

        client.post(request_server::messages::WebsocketSend {
            websocket_id: 1,
            is_text: true,
            data: b"ping".to_vec(),
        });
        let received = client
            .wait_for(|message| match message {
                request_client::Message::WebsocketReceived(received) => Some(received.data),
                _ => None,
            })
            .await;
        assert_eq!(received, b"pong");
        assert_eq!(proxy.open_tunnels(), 1);
    });
}

#[test]
fn without_a_proxy_socket_idle_connections_stay() {
    let options = Options {
        idle_connection_timeout: SHORT_IDLE_TIMEOUT,
        ..default_options()
    };
    run_test(options, async |mut service| {
        let server = KeepAliveServer::start().await;
        let mut client = connect_client(&mut service).await;
        assert_eq!(fetch(&mut client, 1, &server.url()).await, None);
        tokio::time::sleep(3 * SHORT_IDLE_TIMEOUT).await;
        assert_eq!(fetch(&mut client, 2, &server.url()).await, None);
        assert_eq!(server.accepted.get(), 1);
    });
}

async fn set_http2_enabled(service: &mut TestService, enabled: bool) {
    service.post(request_server_control::messages::SetHttp2Enabled { enabled });
    service.wait_until_messages_are_handled().await;
}

/// Makes a request, and returns the version of HTTP that the response came over.
async fn http_version_of(client: &mut TestClient, request_id: u64, url: &str) -> String {
    client.post(request(request_id, url));
    let headers = client.wait_for_headers(request_id).await;
    assert_eq!(client.wait_for_request_to_finish(request_id).await.network_error, None);
    String::from_utf8(headers.http_version.0).expect("the version is in ASCII")
}

/// Answers every request with no body, over the version of HTTP that was negotiated.
fn serve_either_version(stream: &mut TlsStream) {
    if stream.speaks_http2() {
        return serve_requests(stream, &[], || true);
    }
    while stream.read_request_head().is_some() {
        stream.write_all(b"HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
    }
}

#[test]
fn http2_can_be_switched_off() {
    for has_proxy_socket in [false, true] {
        let proxy = FakeProxy::start();
        let directory = TemporaryDirectory::new("proxy-socket");
        let options = Options {
            proxy_socket: has_proxy_socket.then(|| proxy.path()),
            ..options_trusting(Some(CA_CERTIFICATE), &directory)
        };
        run_test(options, async |mut service| {
            set_credentials(&mut service, CREDENTIALS).await;
            // NB: The server has one connection at a time, so each has to be closed before the next one gets anywhere.
            let (connected, connections) = std::sync::mpsc::channel();
            let server = TlsServer::start(
                DEVICE_NAME_CERTIFICATE,
                DEVICE_NAME_KEY,
                ApplicationProtocol::Http2,
                move |stream| {
                    let _ = connected.send(stream.speaks_http2());
                    serve_either_version(stream);
                },
            );
            let authority = format!("device.test:{}", server.port());
            proxy.route(&authority, server.port());
            let url = format!("https://{authority}/");

            let mut client = connect_client(&mut service).await;
            assert_eq!(http_version_of(&mut client, 1, &url).await, "http/2");

            set_http2_enabled(&mut service, false).await;
            assert_eq!(http_version_of(&mut client, 2, &url).await, "http/1.1");

            set_http2_enabled(&mut service, true).await;
            assert_eq!(http_version_of(&mut client, 3, &url).await, "http/2");
            assert_eq!(connections.try_iter().collect::<Vec<_>>(), [true, false, true]);
            assert_eq!(proxy.connection_count(), if has_proxy_socket { 3 } else { 0 });
        });
    }
}

/// Waits for a TLS client, and returns the versions of HTTP that it offers to speak.
async fn versions_offered_by_next_client(listener: &TcpListener) -> Vec<&'static str> {
    let (mut client, _) = listener.accept().await.expect("the server accepts connections");
    let mut record_header = [0; 5];
    client.read_exact(&mut record_header).await.expect("a TLS record");
    let mut client_hello = vec![0; usize::from(u16::from_be_bytes([record_header[3], record_header[4]]))];
    client
        .read_exact(&mut client_hello)
        .await
        .expect("the rest of the record");
    // NB: Each version comes after its length. That of HTTP/2 is too short to be told from random bytes by itself.
    let mut versions = vec![("h2", b"\x02h2\x08http/1.1".as_slice()), ("http/1.1", b"\x08http/1.1")];
    versions.retain(|(_, bytes)| client_hello.windows(bytes.len()).any(|window| window == *bytes));
    versions.into_iter().map(|(version, _)| version).collect()
}

#[test]
fn preconnects_offer_no_http2_while_it_is_off() {
    let options = Options {
        is_test_mode: true,
        ..default_options()
    };
    run_test(options, async |mut service| {
        let server = TcpListener::bind(("127.0.0.1", 0))
            .await
            .expect("a local port to listen on");
        let authority = format!(
            "device.test:{}",
            server.local_addr().expect("the address of the server").port()
        );
        let mut client = connect_client(&mut service).await;
        let mut id = 0;
        for is_enabled in [true, false, true] {
            set_http2_enabled(&mut service, is_enabled).await;
            id += 1;
            client.post(preconnect(id, &format!("https://{authority}/")));
            let versions = versions_offered_by_next_client(&server).await;
            assert_eq!(
                versions,
                if is_enabled {
                    &["h2", "http/1.1"][..]
                } else {
                    &["http/1.1"]
                }
            );
            // libcurl offers nothing in particular for a WebSocket, which speaks HTTP/1.1.
            client.post(websocket(id, &format!("wss://{authority}/")));
            assert!(versions_offered_by_next_client(&server).await.is_empty());
            client.wait_until_messages_are_handled().await;
        }
    });
}

// libcurl would take a connection for HTTP/1.1 that is open rather than make one for HTTP/2.
#[test]
fn http2_comes_back_past_a_connection_that_was_in_use() {
    let proxy = FakeProxy::start();
    let directory = TemporaryDirectory::new("proxy-socket");
    let options = Options {
        proxy_socket: Some(proxy.path()),
        ..options_trusting(Some(CA_CERTIFICATE), &directory)
    };
    run_test(options, async |mut service| {
        set_credentials(&mut service, CREDENTIALS).await;
        let (release, released) = std::sync::mpsc::channel::<()>();
        let busy_server = TlsServer::start(
            DEVICE_NAME_CERTIFICATE,
            DEVICE_NAME_KEY,
            ApplicationProtocol::Http2,
            move |stream| {
                if stream.read_request_head().is_some() {
                    stream.write_all(b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nh");
                    let _ = released.recv();
                    stream.write_all(b"i");
                    serve_either_version(stream);
                }
            },
        );
        // NB: The server waits for its thread as it goes away, so this has to go first.
        let release = release;
        proxy.route("device.test:443", busy_server.port());

        set_http2_enabled(&mut service, false).await;
        let mut client = connect_client(&mut service).await;
        client.post(request(1, "https://device.test/"));
        assert_eq!(client.wait_for_headers(1).await.http_version.0, b"http/1.1");

        set_http2_enabled(&mut service, true).await;
        release.send(()).expect("the server still holds the response");
        assert_eq!(client.wait_for_request_finished(1).await.network_error, None);
        assert_eq!(client.read_whole_body(1).await, b"hi");

        let server = TlsServer::start(
            DEVICE_NAME_CERTIFICATE,
            DEVICE_NAME_KEY,
            ApplicationProtocol::Http2,
            serve_either_version,
        );
        proxy.route("device.test:443", server.port());
        assert_eq!(http_version_of(&mut client, 2, "https://device.test/").await, "http/2");
    });
}

// As above, for connections that are only made after the switch.
#[test]
fn http2_comes_back_past_a_request_that_waited() {
    let proxy = FakeProxy::start();
    let directory = TemporaryDirectory::new("proxy-socket");
    let options = Options {
        proxy_socket: Some(proxy.path()),
        ..options_trusting(Some(CA_CERTIFICATE), &directory)
    };
    run_test(options, async |mut service| {
        set_credentials(&mut service, CREDENTIALS).await;
        let (hold, held) = std::sync::mpsc::channel::<()>();
        // NB: The server has one connection at a time, so each has to be closed before the next one gets anywhere.
        let server = TlsServer::start(
            DEVICE_NAME_CERTIFICATE,
            DEVICE_NAME_KEY,
            ApplicationProtocol::Http2,
            move |stream| {
                let _ = held.recv();
                serve_either_version(stream);
            },
        );
        // NB: The server waits for its thread as it goes away, so this has to go first.
        let hold = hold;
        proxy.route("device.test:443", server.port());

        set_http2_enabled(&mut service, false).await;
        let mut client = connect_client(&mut service).await;
        // One of these waits, as there are no more than six connections to a host.
        for request_id in 1..=7 {
            client.post(request(request_id, "https://device.test/"));
        }
        wait_for_open_tunnels(&mut client, &proxy, 6).await;

        set_http2_enabled(&mut service, true).await;
        drop(hold);
        for request_id in 1..=7 {
            assert_eq!(client.wait_for_request_to_finish(request_id).await.network_error, None);
        }
        assert_eq!(proxy.connection_count(), 7);
        assert_eq!(http_version_of(&mut client, 8, "https://device.test/").await, "http/2");
    });
}

/// Has the service find everything that was sent to it so far at once, before it does anything else.
// NB: The service runs on the thread of the test, but others take in what arrives for it.
fn let_messages_pile_up() {
    std::thread::sleep(Duration::from_millis(20));
}

// libcurl does not name the sockets to watch in all of its calls. A request that starts to connect in one where it does not
// would wait until it times out.
#[test]
fn a_request_that_starts_as_http2_is_switched_is_answered() {
    run_test(default_options(), async |mut service| {
        let server = KeepAliveServer::start().await;
        let mut client = connect_client(&mut service).await;
        for (request_id, enabled) in [(1, false), (2, true)] {
            client.post(request_server::messages::StartRequest {
                include_credentials: HTTP_Cookie_IncludeCredentials::Yes,
                ..request(request_id, &server.url())
            });
            let (_, reply_to) = take_cookie_request(&mut service).await;
            answer_cookie_request(reply_to);
            service.post(request_server_control::messages::SetHttp2Enabled { enabled });
            let_messages_pile_up();
            assert_eq!(client.wait_for_request_finished(request_id).await.network_error, None);
        }
    });
}

// As above, for a request that starts to connect because another one is over.
#[test]
fn a_request_that_waits_as_http2_is_switched_is_answered() {
    run_test(default_options(), async |mut service| {
        let mut server = KeepAliveServer::start().await;
        let mut client = connect_client(&mut service).await;
        let mut held = Vec::new();
        for request_id in 1..=6 {
            client.post(request(request_id, &format!("{}hold", server.url())));
            held.push(server.next_response().await);
        }
        client.post(request(7, &server.url()));
        client.wait_until_messages_are_handled().await;
        assert_eq!(server.accepted.get(), 6);

        for release in held {
            release.send(()).expect("the server still holds the response");
        }
        service.post(request_server_control::messages::SetHttp2Enabled { enabled: false });
        let_messages_pile_up();
        for request_id in 1..=7 {
            assert_eq!(client.wait_for_request_to_finish(request_id).await.network_error, None);
        }
    });
}

#[test]
fn an_open_http2_connection_keeps_nothing_from_http3_while_http2_is_off() {
    let proxy = FakeProxy::start();
    let directory = TemporaryDirectory::new("proxy-socket");
    let options = Options {
        proxy_socket: Some(proxy.path()),
        ..options_trusting(Some(CA_CERTIFICATE), &directory)
    };
    run_test(options, async |mut service| {
        set_credentials(&mut service, CREDENTIALS).await;
        let (received, requests) = std::sync::mpsc::channel();
        let http2_server = TlsServer::start(
            DEVICE_NAME_CERTIFICATE,
            DEVICE_NAME_KEY,
            ApplicationProtocol::Http2,
            move |stream| {
                let mut is_first = true;
                serve_requests(stream, &[("alt-svc", "h3=\":8443\"")], || {
                    let _ = received.send(());
                    std::mem::take(&mut is_first)
                });
            },
        );
        proxy.route("device.test:443", http2_server.port());

        let mut client = connect_client(&mut service).await;
        assert_eq!(http_version_of(&mut client, 1, "https://device.test/").await, "http/2");
        // The connection stays open for this one, which is never answered.
        client.post(request(2, "https://device.test/"));
        let mut request_count = 0;
        client
            .read_messages_until(|_| {
                request_count += requests.try_iter().count();
                request_count == 2
            })
            .await;
        assert_eq!(proxy.connection_count(), 1);

        set_http2_enabled(&mut service, false).await;
        let server = TlsServer::start(
            DEVICE_NAME_CERTIFICATE,
            DEVICE_NAME_KEY,
            ApplicationProtocol::Http2,
            serve_either_version,
        );
        proxy.route("device.test:443", server.port());
        proxy.answer_udp("device.test:8443", refusal("503 Service Unavailable"));
        assert_eq!(
            http_version_of(&mut client, 3, "https://device.test/").await,
            "http/1.1"
        );
        let tunnels: Vec<_> = proxy.requests().into_iter().map(|request| request.is_udp).collect();
        assert_eq!(tunnels, [false, true, false]);
        assert_eq!(proxy.open_tunnels(), 2);
    });
}

#[test]
fn open_http2_connection_is_used_over_an_alternative_through_the_proxy() {
    let proxy = FakeProxy::start();
    let directory = TemporaryDirectory::new("proxy-socket");
    let options = Options {
        proxy_socket: Some(proxy.path()),
        ..options_trusting(Some(CA_CERTIFICATE), &directory)
    };
    run_test(options, async |mut service| {
        set_credentials(&mut service, CREDENTIALS).await;
        let server = TlsServer::start(
            DEVICE_NAME_CERTIFICATE,
            DEVICE_NAME_KEY,
            ApplicationProtocol::Http2,
            |stream| serve_requests(stream, &[("alt-svc", "h3=\":8443\"")], || true),
        );
        proxy.route("device.test:443", server.port());
        let mut client = connect_client(&mut service).await;
        for request_id in 1..=2 {
            assert_eq!(
                http_version_of(&mut client, request_id, "https://device.test/").await,
                "http/2"
            );
        }
        assert_eq!(proxy.connection_count(), 1);
    });
}
