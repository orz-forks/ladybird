/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "HeadlessTest.h"
#include "ProxySocketServers.h"
#include <AK/AnyOf.h>
#include <AK/Array.h>
#include <AK/Base64.h>
#include <AK/HashTable.h>
#include <AK/OwnPtr.h>
#include <AK/Utf16String.h>
#include <LibCore/DirIterator.h>
#include <LibCore/Environment.h>
#include <LibCore/File.h>
#include <LibCore/System.h>
#include <LibFileSystem/FileSystem.h>
#include <LibHTTP/HeaderList.h>
#include <LibIPC/Connection.h>
#include <LibIPC/ThreadSafeMessagePoster.h>
#include <LibIPC/Transport.h>
#include <LibRequests/NetworkError.h>
#include <LibRequests/Request.h>
#include <LibRequests/RequestClient.h>
#include <LibRequests/RequestControlClient.h>
#include <LibRequests/RequestTimingInfo.h>
#include <LibTest/TestCase.h>
#include <LibURL/Parser.h>
#include <LibWebView/Application.h>
#include <LibWebView/BrowsingSession.h>
#include <LibWebView/HeadlessWebView.h>
#include <LibWebView/HelperProcess.h>
#include <LibWebView/Process.h>
#include <LibWebView/ProcessManager.h>
#include <LibWebView/RequestServerManager.h>
#include <unistd.h>

// With a proxy socket, every request goes through it, and the RequestServer reaches nothing else.

namespace {

constexpr auto credentials_variable = "LADYBIRD_PROXY_CREDENTIALS"sv;
constexpr auto credentials = "_main:7f3a09c4d2b85e6177f0a1c3e5d7092b4c6e8fa0b1d2c3e4f5061728394a5b6c"sv;

// The browser, started with the socket of a proxy that leads to an origin it trusts.
struct ProxiedBrowser {
    explicit ProxiedBrowser(Test::ServesHttp3 serves_http3 = Test::ServesHttp3::No)
        : origin(serves_http3)
    {
        auto certificate_path = ByteString::formatted("{}/ca.pem", environment.directory());
        auto certificate_file = MUST(Core::File::open(certificate_path, Core::File::OpenMode::Write));
        MUST(certificate_file->write_until_depleted(Test::TestOrigin::ca_certificate().bytes()));

        MUST(Core::Environment::set(credentials_variable, credentials, Core::Environment::Overwrite::Yes));
        proxy_argument = ByteString::formatted("--proxy-socket={}", proxy.path());
        certificate_argument = ByteString::formatted("--certificate={}", certificate_path);
        Array arguments { proxy_argument.view(), certificate_argument.view() };
        application = MUST(environment.create_application(arguments));
    }

    Test::HeadlessTestEnvironment environment { "TestProxySocket"sv };
    Test::TestOrigin origin;
    Test::TestProxy proxy { environment.directory(), origin.tcp_port(), origin.udp_port() };
    // The application keeps views of its arguments.
    ByteString proxy_argument;
    ByteString certificate_argument;
    OwnPtr<Test::HeadlessApplication> application;
};

enum class Connection {
    KeepAlive,
    Close,
};

struct Response {
    Optional<Requests::NetworkError> error {};
    ByteString body {};
    Requests::RequestTimingInfo timing {};
};

Response fetch(WebView::RequestServerInstance& instance, ByteString const& method, StringView body, Connection connection)
{
    auto headers = HTTP::HeaderList::create();
    if (connection == Connection::Close)
        headers->append(HTTP::Header { "Connection"sv, "close"sv });

    auto url = URL::Parser::basic_parse("https://device.test/"sv).release_value();
    auto request = instance.ui_client().start_request(method, url, HTTP::Cookie::SameSiteContext::same_site(), *headers, body.bytes());
    VERIFY(request);

    Response response { .error = Requests::NetworkError::CanceledByEmbedder };
    bool finished = false;
    request->set_buffered_request_finished_callback([&](u64, Requests::RequestTimingInfo const& timing, Optional<Requests::NetworkError> const& error, NonnullRefPtr<HTTP::HeaderList>, Optional<u32>, Optional<String>, Requests::CacheState, Core::ImmutableBytes payload) {
        response = { .error = error, .body = ByteString { payload.bytes() }, .timing = timing };
        finished = true;
    });
    if (!Test::spin_until([&] { return finished; })) {
        FAIL("The request did not finish in time"sv);
        request->stop();
    }
    return response;
}

// Returns whether the origin answered, and fails the test with what went wrong if not.
bool expect_answer_of_origin(Response const& response)
{
    if (response.error.has_value()) {
        FAIL(Requests::network_error_to_string(*response.error));
        return false;
    }
    EXPECT_EQ(response.body, "h1"sv);
    return response.body == "h1"sv;
}

void expect_answer_over_http3(Response const& response)
{
    if (response.error.has_value())
        FAIL(Requests::network_error_to_string(*response.error));
    EXPECT_EQ(response.body, "h3"sv);
    EXPECT(response.timing.http_version_alpn_identifier == Requests::ALPNHttpVersion::Http3);
}

pid_t process_of(WebView::RequestServerInstance& instance)
{
    IPC::ConnectionBase& connection = instance.control_client();
    Optional<pid_t> pid;
    WebView::Application::process_manager().for_each_process([&](WebView::Process& process) {
        if (process.client<IPC::ConnectionBase>() == &connection)
            pid = process.pid();
    });
    return pid.value();
}

ByteString read_file(ByteString const& path)
{
    auto file = MUST(Core::File::open(path, Core::File::OpenMode::Read));
    auto content = MUST(file->read_until_eof());
    return ByteString { content.bytes() };
}

size_t seccomp_filter_count_of(pid_t pid)
{
    auto status = read_file(ByteString::formatted("/proc/{}/status", pid));
    for (auto line : status.split_view('\n')) {
        static constexpr auto name = "Seccomp_filters:"sv;
        if (line.starts_with(name))
            return line.substring_view(name.length()).trim_whitespace().to_number<size_t>().value();
    }
    VERIFY_NOT_REACHED();
}

HashTable<u64> socket_inodes_of(pid_t pid)
{
    HashTable<u64> inodes;
    Core::DirIterator descriptors { ByteString::formatted("/proc/{}/fd", pid), Core::DirIterator::SkipParentAndBaseDir };
    VERIFY(!descriptors.has_error());
    while (descriptors.has_next()) {
        // The process may have closed the descriptor by now.
        auto target = Core::System::readlink(descriptors.next_full_path());
        if (target.is_error())
            continue;
        auto name = target.value().view();
        if (name.starts_with("socket:["sv))
            inodes.set(name.substring_view(8, name.length() - 9).to_number<u64>().value());
    }
    return inodes;
}

HashTable<u64> ip_socket_inodes()
{
    HashTable<u64> inodes;
    for (auto table : { "tcp"sv, "tcp6"sv, "udp"sv, "udp6"sv }) {
        auto path = ByteString::formatted("/proc/net/{}", table);
        // A system without IPv6 has no tables for it.
        if (!FileSystem::exists(path))
            continue;
        auto content = read_file(path);
        auto lines = content.split_view('\n');
        // The first line names the columns.
        for (auto line : lines.span().slice(1))
            inodes.set(line.split_view(' ')[9].to_number<u64>().value());
    }
    return inodes;
}

// The first message that arrives over a transport from now on, for the endpoint given.
template<typename Endpoint>
NonnullOwnPtr<IPC::Message> receive(IPC::Transport& transport)
{
    // NB: This wakes the event loop for a message, which the condition below takes.
    transport.set_up_read_hook([] { });

    OwnPtr<IPC::Message> received;
    VERIFY(Test::spin_until([&] {
        (void)transport.read_as_many_messages_as_possible_without_blocking([&](IPC::Transport::Message&& message) {
            if (!received)
                received = MUST(Endpoint::decode_message(message.bytes.bytes(), message.attachments));
        });
        return received != nullptr;
    }));
    return received.release_nonnull();
}

bool has_ip_socket(pid_t pid)
{
    // NB: The sockets of the process come first, so that the tables have each of them that it still holds.
    auto sockets = socket_inodes_of(pid);
    auto ip_sockets = ip_socket_inodes();
    return any_of(sockets, [&](u64 inode) { return ip_sockets.contains(inode); });
}

}

TEST_CASE(proxy_socket_carries_requests_of_a_sandboxed_process)
{
    ProxiedBrowser browser;
    EXPECT(!Core::Environment::has(credentials_variable));

    auto instance = TRY_OR_FAIL(WebView::Application::request_server_manager().browser_instance(WebView::Application::default_session()));
    if (!expect_answer_of_origin(fetch(*instance, "GET", {}, Connection::KeepAlive)))
        return;
    EXPECT_EQ(browser.proxy.seen().size(), 1u);

    // The tunnel is still open here, so this is what the process has while it is connected.
    auto pid = process_of(*instance);
    // NB: The process inherits the filters that the test runs under, in a container for one.
    EXPECT(seccomp_filter_count_of(pid) > seccomp_filter_count_of(getpid()));
    EXPECT(!has_ip_socket(pid));
    // The origin listens in this process, which shows that the check finds such a socket.
    EXPECT(has_ip_socket(getpid()));

    // The tunnel is used again, by a request that has the origin close it.
    if (!expect_answer_of_origin(fetch(*instance, "POST", "body"sv, Connection::Close)))
        return;
    EXPECT_EQ(browser.proxy.seen().size(), 1u);

    static constexpr size_t request_count = 100;
    i64 total_microseconds = 0;
    i64 largest_microseconds = 0;
    for (size_t i = 0; i < request_count; ++i) {
        auto response = fetch(*instance, "GET", {}, Connection::Close);
        if (!expect_answer_of_origin(response))
            return;
        // NB: These two are the times at which libcurl had the proxy's address, which takes no lookup, and at which the
        //     socket was connected. In between, it only makes the socket and connects it, both through the broker.
        auto microseconds = response.timing.secure_connect_start_microseconds - response.timing.connect_start_microseconds;
        EXPECT(microseconds > 0);
        total_microseconds += microseconds;
        largest_microseconds = max(largest_microseconds, microseconds);
    }
    outln("Connecting to the proxy socket took {} microseconds on average and {} at most, over {} connections",
        total_microseconds / static_cast<i64>(request_count), largest_microseconds, request_count);

    auto expected_authorization = ByteString::formatted("Basic {}", MUST(encode_base64(credentials.bytes())));
    auto seen = browser.proxy.seen();
    EXPECT_EQ(seen.size(), 1 + request_count);
    for (auto const& request : seen) {
        EXPECT_EQ(request.target, "device.test:443"sv);
        EXPECT_EQ(request.authorization, expected_authorization);
    }
}

TEST_CASE(proxy_socket_without_credentials_reaches_nothing)
{
    ProxiedBrowser browser;
    auto& manager = WebView::Application::request_server_manager();

    // The browser was started with credentials for the ordinary session alone.
    auto container = WebView::Application::session_for_container("work"_string);
    auto container_instance = TRY_OR_FAIL(manager.browser_instance(*container));
    auto response = fetch(*container_instance, "GET", {}, Connection::KeepAlive);
    EXPECT(response.error == Requests::NetworkError::ProxyFailed);

    // The proxy takes connections in the order they were made, so it would have seen one of the container's by the time
    // this one is answered.
    auto instance = TRY_OR_FAIL(manager.browser_instance(WebView::Application::default_session()));
    expect_answer_of_origin(fetch(*instance, "GET", {}, Connection::KeepAlive));
    EXPECT_EQ(browser.proxy.seen().size(), 1u);
}

// A RequestServer that was broken into may ask for lookups all the same.
TEST_CASE(proxy_socket_has_the_browser_look_nothing_up)
{
    ProxiedBrowser browser;
    auto instance = TRY_OR_FAIL(WebView::Application::request_server_manager().browser_instance(WebView::Application::default_session()));

    auto pair = MUST(IPC::Transport::create_paired());
    auto request_server = MUST(pair.remote_handle.create_transport());
    auto poster = IPC::ThreadSafeMessagePoster::create(*pair.local);
    // NB: The system resolver answers for an address without asking anyone.
    auto request = make<Messages::RequestServerControlClient::ResolveHostWithSystemResolver>("127.0.0.1", false);
    request->set_request_id(1);
    request->set_reply_poster(poster);
    IPC::Stub& stub = instance->control_client();
    MUST(stub.handle(move(request)));

    using Response = Messages::RequestServerControlClient::ResolveHostWithSystemResolverResponse;
    auto response = receive<RequestServerControlClientEndpoint>(*request_server);
    EXPECT_EQ(response->message_id(), Response::static_message_id());
    if (response->message_id() == Response::static_message_id())
        EXPECT(!static_cast<Response const&>(*response).addresses().has_value());
    poster->detach_from_transport();
}

TEST_CASE(proxy_socket_keeps_the_dns_settings_in_the_browser)
{
    ProxiedBrowser browser;

    auto pair = MUST(IPC::Transport::create_paired());
    auto client = make_ref_counted<Requests::RequestControlClient>(move(pair.local));
    auto request_server = MUST(pair.remote_handle.create_transport());
    WebView::apply_dns_settings(*client);
    WebView::apply_session_network_settings(*client, WebView::Application::default_session());

    auto message = receive<RequestServerControlEndpoint>(*request_server);
    EXPECT_EQ(message->message_name(), "RequestServerControl::SetProxyCredentials"sv);
}

TEST_CASE(proxy_socket_carries_http3)
{
    // NB: A RequestServer gives HTTP/3 two seconds to connect, which a busy machine may not make, and then leaves it
    //     alone for minutes. A new browser tries it again.
    static constexpr int attempt_count = 3;
    for (int attempt = 1; attempt <= attempt_count; ++attempt) {
        ProxiedBrowser browser { Test::ServesHttp3::Yes };
        auto instance = TRY_OR_FAIL(WebView::Application::request_server_manager().browser_instance(WebView::Application::default_session()));

        // The first answer says that the origin serves HTTP/3, and the origin closes the connection after it.
        if (!expect_answer_of_origin(fetch(*instance, "GET", {}, Connection::Close)))
            return;
        EXPECT_EQ(browser.proxy.seen().size(), 1u);

        auto response = fetch(*instance, "GET", {}, Connection::KeepAlive);
        auto seen = browser.proxy.seen();
        auto gave_up_on_http3 = response.body == "h1"sv && seen.size() == 3 && seen[1].is_udp;
        if (gave_up_on_http3 && attempt < attempt_count)
            continue;

        expect_answer_over_http3(response);
        EXPECT_EQ(seen.size(), 2u);
        if (seen.size() != 2)
            return;
        EXPECT(!seen[0].is_udp);
        EXPECT(seen[1].is_udp);
        EXPECT(seen[1].target.ends_with(ByteString::formatted("/udp/device.test/{}/", browser.origin.udp_port())));
        EXPECT_EQ(seen[1].authorization, seen[0].authorization);

        // The tunnel is still open here, so this is what the process has while it is connected.
        EXPECT(!has_ip_socket(process_of(*instance)));

        // The tunnel is used again.
        expect_answer_over_http3(fetch(*instance, "GET", {}, Connection::KeepAlive));
        EXPECT_EQ(browser.proxy.seen().size(), 2u);
        EXPECT_EQ(browser.origin.http3_connections(), 1u);
        return;
    }
}

TEST_CASE(proxy_socket_falls_back_from_http3)
{
    // NB: A RequestServer that HTTP/3 failed for once leaves it alone for minutes, so each method gets a new one.
    for (auto method : { "GET"sv, "POST"sv }) {
        ProxiedBrowser browser { Test::ServesHttp3::Yes };
        browser.proxy.refuses_udp.store(true);
        auto instance = TRY_OR_FAIL(WebView::Application::request_server_manager().browser_instance(WebView::Application::default_session()));

        if (!expect_answer_of_origin(fetch(*instance, "GET", {}, Connection::Close)))
            return;

        auto response = fetch(*instance, method, method == "POST"sv ? "body"sv : ""sv, Connection::KeepAlive);
        if (!expect_answer_of_origin(response))
            return;
        EXPECT(response.timing.http_version_alpn_identifier == Requests::ALPNHttpVersion::Http1_1);

        auto seen = browser.proxy.seen();
        EXPECT_EQ(seen.size(), 3u);
        if (seen.size() != 3)
            return;
        EXPECT(!seen[0].is_udp);
        EXPECT(seen[1].is_udp);
        EXPECT(!seen[2].is_udp);
        EXPECT_EQ(browser.origin.http3_connections(), 0u);
    }
}

// None of WebRTC goes through the proxy, so a page that makes a peer connection finds no way to a peer.
TEST_CASE(proxy_socket_keeps_webrtc_off_the_network)
{
    ProxiedBrowser browser;

    auto view = Test::create_view();
    Utf16String title;
    view->on_title_change = [&](Utf16String const& new_title) { title = new_title; };
    view->load_html("<!DOCTYPE html><title>loaded</title>"sv);
    EXPECT(Test::spin_until([&] { return title == "loaded"sv; }));

    view->run_javascript(R"js(
        const connection = new RTCPeerConnection();
        let candidates = 0;
        connection.onicecandidate = event => {
            if (event.candidate && event.candidate.candidate !== "")
                ++candidates;
        };
        connection.onicegatheringstatechange = () => {
            if (connection.iceGatheringState === "complete")
                document.title = `${candidates} candidates`;
        };
        connection.createDataChannel("channel");
        connection.setLocalDescription();
    )js"_string);
    EXPECT(Test::spin_until([&] { return title.ends_with(u"candidates"sv); }));
    EXPECT_EQ(title, "0 candidates"sv);

    Vector<pid_t> helpers;
    WebView::Application::process_manager().for_each_process([&](WebView::Process& process) {
        if (process.type() == WebView::ProcessType::WebRTCClient)
            helpers.append(process.pid());
    });
    EXPECT_EQ(helpers.size(), 1u);
    for (auto pid : helpers) {
        // NB: This has the helper enter a sandbox in which it can make no socket.
        auto arguments = read_file(ByteString::formatted("/proc/{}/cmdline", pid)).split('\0');
        EXPECT(arguments.contains_slow("--disable-network"sv));
        EXPECT(!has_ip_socket(pid));
    }
}
