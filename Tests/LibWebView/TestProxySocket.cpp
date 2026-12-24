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
#include <LibCore/DirIterator.h>
#include <LibCore/Environment.h>
#include <LibCore/File.h>
#include <LibCore/System.h>
#include <LibFileSystem/FileSystem.h>
#include <LibHTTP/HeaderList.h>
#include <LibIPC/Connection.h>
#include <LibRequests/NetworkError.h>
#include <LibRequests/Request.h>
#include <LibRequests/RequestClient.h>
#include <LibRequests/RequestControlClient.h>
#include <LibRequests/RequestTimingInfo.h>
#include <LibTest/TestCase.h>
#include <LibURL/Parser.h>
#include <LibWebView/Application.h>
#include <LibWebView/BrowsingSession.h>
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
    ProxiedBrowser()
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
    Test::TestProxy proxy { environment.directory(), origin.tcp_port() };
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
