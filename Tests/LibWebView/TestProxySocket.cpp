/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "HeadlessTest.h"
#include "ProxySocketServers.h"
#include <AK/AllOf.h>
#include <AK/AnyOf.h>
#include <AK/Array.h>
#include <AK/Atomic.h>
#include <AK/Base64.h>
#include <AK/HashTable.h>
#include <AK/JsonArray.h>
#include <AK/JsonValue.h>
#include <AK/MutexProtected.h>
#include <AK/OwnPtr.h>
#include <AK/ScopeGuard.h>
#include <AK/Utf16String.h>
#include <LibCore/DirIterator.h>
#include <LibCore/Directory.h>
#include <LibCore/Environment.h>
#include <LibCore/EventLoop.h>
#include <LibCore/File.h>
#include <LibCore/HelperProcessNames.h>
#include <LibCore/InheritedHandles.h>
#include <LibCore/Process.h>
#include <LibCore/System.h>
#include <LibCore/Timer.h>
#include <LibFetch/Loader/LoaderConfig.h>
#include <LibFileSystem/FileSystem.h>
#include <LibHTTP/HeaderList.h>
#include <LibHTTP/Proxy.h>
#include <LibIPC/Connection.h>
#include <LibIPC/ThreadSafeMessagePoster.h>
#include <LibIPC/Transport.h>
#include <LibRequests/NetworkError.h>
#include <LibRequests/Request.h>
#include <LibRequests/RequestClient.h>
#include <LibRequests/RequestControlClient.h>
#include <LibRequests/RequestTimingInfo.h>
#include <LibTest/TestCase.h>
#include <LibThreading/Thread.h>
#include <LibURL/Parser.h>
#include <LibWebView/Application.h>
#include <LibWebView/BrowserProcess.h>
#include <LibWebView/BrowsingSession.h>
#include <LibWebView/HeadlessWebView.h>
#include <LibWebView/HelperProcess.h>
#include <LibWebView/Process.h>
#include <LibWebView/ProcessManager.h>
#include <LibWebView/RequestServerManager.h>
#include <LibWebView/SessionSettings.h>
#include <LibWebView/Settings.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

// With a proxy socket, every request and every call goes through it. Neither the RequestServer nor the WebRTCClient
// reaches anything else.

namespace {

constexpr auto credentials_variable = "LADYBIRD_PROXY_CREDENTIALS"sv;
constexpr auto credentials = "_main:7f3a09c4d2b85e6177f0a1c3e5d7092b4c6e8fa0b1d2c3e4f5061728394a5b6c"sv;

// Writes the root that issued the origin's certificate to a file. Returns what has the browser trust it.
ByteString write_certificate(Test::HeadlessTestEnvironment const& environment)
{
    auto path = ByteString::formatted("{}/ca.pem", environment.directory());
    auto file = MUST(Core::File::open(path, Core::File::OpenMode::Write));
    MUST(file->write_until_depleted(Test::TestOrigin::ca_certificate().bytes()));
    return ByteString::formatted("--certificate={}", path);
}

// The browser, started with the socket of a proxy that leads to an origin it trusts.
struct ProxiedBrowser {
    explicit ProxiedBrowser(Test::ServesHttp3 serves_http3 = Test::ServesHttp3::No, Vector<StringView> const& other_arguments = {})
        : origin(serves_http3)
    {
        MUST(Core::Environment::set(credentials_variable, credentials, Core::Environment::Overwrite::Yes));
        proxy_argument = ByteString::formatted("--proxy-socket={}", proxy.path());
        certificate_argument = write_certificate(environment);
        Vector arguments { proxy_argument.view(), certificate_argument.view() };
        arguments.extend(other_arguments);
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

// The browser, which reaches the origin by itself. Names under "test" are this machine for it.
struct DirectBrowser {
    explicit DirectBrowser(Test::ServesHttp3 serves_http3)
        : origin(serves_http3)
    {
        certificate_argument = write_certificate(environment);
        Array arguments { certificate_argument.view() };
        application = MUST(environment.create_application(arguments));
    }

    Test::HeadlessTestEnvironment environment { "TestProxySocket"sv };
    Test::TestOrigin origin;
    ByteString certificate_argument;
    OwnPtr<Test::HeadlessApplication> application;
};

// In test mode, the languages of the system do not count, and a browser has no profile that another one could have.
class ApplicationOutsideTestMode : public Test::HeadlessApplication {
protected:
    using Test::HeadlessApplication::HeadlessApplication;

private:
    virtual void create_platform_options(WebView::BrowserOptions& browser_options, WebView::RequestServerOptions&, WebView::WebContentOptions&) override
    {
        browser_options.headless_mode = WebView::HeadlessMode::Test;
        browser_options.disable_sql_database = WebView::DisableSQLDatabase::Yes;
    }
};

// A browser on a German system.
class GermanApplication final : public ApplicationOutsideTestMode {
    WEB_VIEW_APPLICATION(GermanApplication)

public:
    explicit GermanApplication(Optional<ByteString> ladybird_binary_path)
        : ApplicationOutsideTestMode(move(ladybird_binary_path))
    {
    }

    virtual Vector<String> platform_preferred_languages() const override { return { "de-DE"_string }; }
};

// A browser that joins one that already runs with its profile.
class JoiningApplication final : public ApplicationOutsideTestMode {
    WEB_VIEW_APPLICATION(JoiningApplication)

public:
    explicit JoiningApplication(Optional<ByteString> ladybird_binary_path)
        : ApplicationOutsideTestMode(move(ladybird_binary_path))
    {
    }

private:
    virtual bool should_coordinate_browser_process() const override { return true; }
};

// What the browser that runs with a profile is asked to open.
class RunningBrowser {
    AK_MAKE_NONCOPYABLE(RunningBrowser);
    AK_MAKE_NONMOVABLE(RunningBrowser);

public:
    struct Request {
        bool wants_window { false };
        Vector<ByteString> urls;
        bool operator==(Request const&) const = default;
    };

    explicit RunningBrowser(ByteString const& profile_path)
    {
        auto runtime_directory = ByteString::formatted("{}/runtime", profile_path);
        MUST(Core::Directory::create(runtime_directory, Core::Directory::CreateDirectories::Yes));
        // NB: The browser that joins it waits for its answer without running an event loop, so it needs a thread.
        m_thread = Threading::Thread::construct("RunningBrowser"sv, [this, runtime_directory] -> intptr_t {
            Core::EventLoop event_loop;
            WebView::BrowserProcess browser_process;
            auto note = [this](bool wants_window, Vector<URL::URL> const& urls) {
                Request request { .wants_window = wants_window, .urls = {} };
                for (auto const& url : urls)
                    request.urls.append(url.serialize().to_byte_string());
                m_requests.with_locked([&](auto& requests) { requests.append(move(request)); });
            };
            browser_process.on_new_tab = [&](auto const& urls) { note(false, urls); };
            browser_process.on_new_window = [&](auto const& urls, auto) { note(true, urls); };
            VERIFY(MUST(browser_process.connect({}, WebView::NewWindow::No, runtime_directory, {}, {}, {})) == WebView::BrowserProcess::ProcessDisposition::ContinueMainProcess);
            m_is_running.store(true);

            auto timer = Core::Timer::create_repeating(AK::Duration::from_milliseconds(5), [] { });
            timer->start();
            event_loop.spin_until([&] { return m_should_end.load(); });
            return 0;
        });
        m_thread->start();
        while (!m_is_running.load())
            MUST(Core::System::sleep_ms(1));
    }

    ~RunningBrowser()
    {
        m_should_end.store(true);
        (void)m_thread->join();
    }

    Vector<Request> requests()
    {
        return m_requests.with_locked([](auto const& requests) { return requests; });
    }

private:
    MutexProtected<Vector<Request>> m_requests;
    Atomic<bool> m_is_running { false };
    Atomic<bool> m_should_end { false };
    RefPtr<Threading::Thread> m_thread;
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

// Like Test::spin_until(), for a condition that changes without the event loop hearing of it.
bool poll_until(Function<bool()> condition, AK::Duration timeout = AK::Duration::from_seconds(10))
{
    auto timer = Core::Timer::create_repeating(AK::Duration::from_milliseconds(5), [] { });
    timer->start();
    return Test::spin_until(move(condition), timeout);
}

constexpr auto proxied_url = "https://device.test/"sv;

// A request that a test does something about while it is under way.
struct PendingRequest {
    AK_MAKE_NONCOPYABLE(PendingRequest);
    AK_MAKE_NONMOVABLE(PendingRequest);

public:
    PendingRequest(WebView::RequestServerInstance& instance, ByteString const& method, StringView body = {}, Connection connection = Connection::KeepAlive, StringView url = proxied_url)
    {
        auto headers = HTTP::HeaderList::create();
        if (connection == Connection::Close)
            headers->append(HTTP::Header { "Connection"sv, "close"sv });

        request = instance.ui_client().start_request(method, URL::Parser::basic_parse(url).release_value(), HTTP::Cookie::SameSiteContext::same_site(), *headers, body.bytes());
        VERIFY(request);
        request->set_unbuffered_request_callbacks(
            [](auto, auto, auto const&, auto) { },
            [this](Requests::ResponseData data) {
                response.body = ByteString::formatted("{}{}", response.body, StringView { data.bytes() });
            },
            [](auto) { },
            [this](u64, Requests::RequestTimingInfo const& timing, Optional<Requests::NetworkError> error) {
                response.error = error;
                response.timing = timing;
                is_finished = true;
            });
    }

    ~PendingRequest()
    {
        if (!is_finished)
            request->stop();
    }

    // Returns what came of the response, and fails the test if that takes too long.
    Response const& wait_until_finished(AK::Duration timeout = AK::Duration::from_seconds(10))
    {
        if (!Test::spin_until([&] { return is_finished; }, timeout)) {
            FAIL("The request did not finish in time"sv);
            response.error = Requests::NetworkError::CanceledByEmbedder;
        }
        return response;
    }

    RefPtr<Requests::Request> request;
    Response response;
    bool is_finished { false };
};

Response fetch(WebView::RequestServerInstance& instance, ByteString const& method, StringView body, Connection connection, StringView url = proxied_url)
{
    PendingRequest request { instance, method, body, connection, url };
    return request.wait_until_finished();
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

// Runs the test with a browser that has reached its origin over HTTP/3, so that what comes next uses that connection.
// The origin has got one request over TCP by then, and one over HTTP/3.
template<typename Browser, typename Callback>
void run_with_http3_connection(Callback test)
{
    // NB: A RequestServer gives HTTP/3 two seconds to connect, which a busy machine may not make, and then leaves it
    //     alone for minutes. A new browser tries it again.
    static constexpr int attempt_count = 3;
    for (int attempt = 1; attempt <= attempt_count; ++attempt) {
        Browser browser { Test::ServesHttp3::Yes };
        auto instance = MUST(WebView::Application::request_server_manager().browser_instance(WebView::Application::default_session()));
        // NB: The proxy leads to the origin whatever the port, but nothing else does.
        auto url = ByteString::formatted("https://device.test:{}/", browser.origin.tcp_port());
        if (!expect_answer_of_origin(fetch(*instance, "GET", {}, Connection::Close, url)))
            return;
        auto response = fetch(*instance, "GET", {}, Connection::KeepAlive, url);
        if (response.body == "h1"sv && attempt < attempt_count)
            continue;

        expect_answer_over_http3(response);
        if (response.body != "h3"sv)
            return;
        EXPECT_EQ(browser.origin.tcp_requests().size(), 1u);
        EXPECT_EQ(browser.origin.http3_server().received_requests(), 1u);
        test(browser, *instance, url);
        return;
    }
}

void wait_for(AK::Duration duration)
{
    (void)Test::spin_until([] { return false; }, duration);
}

// Has the RequestServer take in all that the browser has told it. Requests reach it another way, and may be faster.
void wait_until_told(WebView::RequestServerInstance& instance)
{
    // NB: It answers this one without doing anything, as there is no such request.
    auto answer = instance.control_client().designate_request_adopter({}, 0);
    EXPECT(Test::spin_until([&] { return answer->is_resolved(); }));
}

ByteString authorization_with(StringView proxy_credentials)
{
    return ByteString::formatted("Basic {}", MUST(encode_base64(proxy_credentials.bytes())));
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

// How long the process has kept a processor busy, in steps of ten milliseconds.
AK::Duration cpu_time_of(pid_t pid)
{
    auto stat = read_file(ByteString::formatted("/proc/{}/stat", pid));
    // The name of the process, which may have spaces, is the second field and ends with the last parenthesis.
    auto fields = stat.substring_view(stat.view().find_last(')').value() + 2).split_view(' ');
    auto ticks = fields[11].to_number<i64>().value() + fields[12].to_number<i64>().value();
    return AK::Duration::from_milliseconds(ticks * 1000 / sysconf(_SC_CLK_TCK));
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

// A page that makes peer connections.
class CallingPage {
    AK_MAKE_NONCOPYABLE(CallingPage);
    AK_MAKE_NONMOVABLE(CallingPage);

public:
    explicit CallingPage(WebView::BrowsingSession& session)
        : m_view(Test::create_view_in_session(session))
    {
        m_view->on_title_change = [this](Utf16String const& title) { m_title = title; };
        m_view->load_html("<!DOCTYPE html><title>loaded</title>"sv);
        EXPECT(Test::spin_until([&] { return m_title == "loaded"sv; }));
    }

    struct Gathered {
        Vector<ByteString> candidates;
        // All that the page can read of them: the candidates themselves, the session description and the statistics.
        ByteString everything;
    };

    // Returns the name of the exception that comes of it, or nothing.
    ByteString make_connection()
    {
        m_title = {};
        m_view->run_javascript(R"js(
            try {
                new RTCPeerConnection();
                document.title = "made";
            } catch (exception) {
                document.title = exception.name;
            }
        )js"_string);
        EXPECT(Test::spin_until([&] { return !m_title.is_empty(); }));
        return m_title == "made"sv ? ByteString {} : m_title.to_byte_string();
    }

    // Makes a connection, which stays, and waits until it has all of its candidates.
    Gathered gather_candidates()
    {
        m_title = {};
        m_view->run_javascript(R"js(
            (async () => {
                const connection = new RTCPeerConnection();
                globalThis.connections = [...(globalThis.connections ?? []), connection];
                connection.onconnectionstatechange = () => {
                    document.title = connection.connectionState;
                };
                const candidates = [];
                connection.onicecandidate = event => {
                    if (event.candidate && event.candidate.candidate !== "")
                        candidates.push(event.candidate.candidate);
                };
                const gathered = new Promise(resolve => {
                    connection.onicegatheringstatechange = () => {
                        if (connection.iceGatheringState === "complete")
                            resolve();
                    };
                });
                connection.createDataChannel("channel");
                await connection.setLocalDescription();
                await gathered;
                const statistics = [...(await connection.getStats()).values()];
                document.title = JSON.stringify([candidates, connection.localDescription.sdp, statistics]);
            })();
        )js"_string);
        EXPECT(Test::spin_until([&] { return m_title.starts_with(u"["sv); }));

        Gathered gathered { .candidates = {}, .everything = m_title.to_byte_string() };
        auto json = JsonValue::from_string(gathered.everything);
        if (json.is_error()) {
            FAIL(ByteString::formatted("The page says '{}'", gathered.everything));
            return gathered;
        }
        json.value().as_array().at(0).as_array().for_each([&](JsonValue const& candidate) {
            gathered.candidates.append(candidate.as_string().to_byte_string());
        });
        return gathered;
    }

    // Waits until the last connection has ended, along with the process that had it.
    void expect_end_of_connection()
    {
        EXPECT(Test::spin_until([&] { return m_title == "closed"sv && helpers().is_empty(); }));
    }

    // The processes that have the page's connections.
    Vector<pid_t> helpers() const
    {
        Vector<pid_t> helpers;
        WebView::Application::process_manager().for_each_process([&](WebView::Process& process) {
            if (process.type() == WebView::ProcessType::WebRTCClient && process.owner_child_id() == m_view->page().client().child_id())
                helpers.append(process.pid());
        });
        return helpers;
    }

private:
    Utf16String m_title;
    NonnullOwnPtr<WebView::HeadlessWebView> m_view;
};

Vector<ByteString> arguments_of(pid_t pid)
{
    return read_file(ByteString::formatted("/proc/{}/cmdline", pid)).split('\0');
}

// The page of a proxied session may see that there is an address, but not which.
void expect_only_a_name(CallingPage::Gathered const& gathered)
{
    EXPECT_EQ(gathered.candidates.size(), 1u);
    for (auto const& candidate : gathered.candidates) {
        // https://www.rfc-editor.org/rfc/rfc8839#section-5.1
        // candidate:<foundation> <component> <transport> <priority> <address> <port> typ <type>
        auto fields = candidate.split(' ');
        EXPECT(fields.size() >= 8);
        if (fields.size() >= 8) {
            EXPECT(fields[4].ends_with(".local"sv));
            EXPECT_EQ(fields[7], "host"sv);
        }
    }
    // NB: These are the addresses that the proxy makes up, and that the helper has stand for the names of servers.
    EXPECT(!gathered.everything.contains("198.18."sv));
    EXPECT(!gathered.everything.contains("198.19."sv));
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

    auto expected_authorization = authorization_with(credentials);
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

// Tabs of a container may be there before the UI has said anything about it, and stay as it says something else.
TEST_CASE(proxy_socket_requests_of_a_container_go_by_its_settings_as_they_are)
{
    ProxiedBrowser browser;
    auto& application = *browser.application;
    auto container = WebView::Application::session_for_container("work"_string);
    auto instance = TRY_OR_FAIL(WebView::Application::request_server_manager().browser_instance(*container));
    auto pid = process_of(*instance);
    auto fetch_with = [&](WebView::SessionSettings settings) {
        application.set_container_settings("work"_string, move(settings));
        wait_until_told(*instance);
        return fetch(*instance, "GET", {}, Connection::Close);
    };
    EXPECT(fetch(*instance, "GET", {}, Connection::Close).error == Requests::NetworkError::ProxyFailed);

    HTTP::ProxyCredentials first { "work", "01ab" };
    expect_answer_of_origin(fetch_with({ .proxy_credentials = first }));
    expect_answer_of_origin(fetch_with({ .proxy_credentials = first, .http2 = false }));
    expect_answer_of_origin(fetch_with({ .proxy_credentials = HTTP::ProxyCredentials { "work", "23cd" }, .http2 = false }));
    expect_answer_of_origin(fetch_with({ .proxy_credentials = first }));
    EXPECT(fetch_with({}).error == Requests::NetworkError::ProxyFailed);

    Vector<ByteString> authorizations;
    for (auto const& request : browser.proxy.seen())
        authorizations.append(request.authorization);
    EXPECT_EQ(authorizations, (Vector<ByteString> { authorization_with("work:01ab"sv), authorization_with("work:01ab"sv), authorization_with("work:23cd"sv), authorization_with("work:01ab"sv) }));
    EXPECT_EQ(browser.origin.offers_of_http2(), (Vector<bool> { true, false, false, true }));
    EXPECT_EQ(process_of(*instance), pid);
}

TEST_CASE(proxy_socket_requests_of_ordinary_and_private_sessions_go_by_the_same_settings)
{
    ProxiedBrowser browser;
    auto& application = *browser.application;
    application.set_container_settings("work"_string, { .proxy_credentials = HTTP::ProxyCredentials { "work", "01ab" } });

    auto private_session = WebView::Application::session_for_new_view(WebView::IsPrivate::Yes);
    auto container = WebView::Application::session_for_container("work"_string);
    Vector<NonnullRefPtr<WebView::RequestServerInstance>> instances;
    Vector<pid_t> processes;
    for (auto* session : { &WebView::Application::default_session(), private_session.ptr(), container.ptr() }) {
        instances.append(TRY_OR_FAIL(WebView::Application::request_server_manager().browser_instance(*session)));
        processes.append(process_of(*instances.last()));
    }

    struct Seen {
        Vector<ByteString> authorizations;
        Vector<bool> offers_of_http2;
        bool operator==(Seen const&) const = default;
    };
    // What the proxy and the origin see of one request of each, in this order.
    auto fetch_with_each = [&] {
        auto earlier_requests = browser.proxy.seen().size();
        auto earlier_connections = browser.origin.offers_of_http2().size();
        for (auto& instance : instances) {
            wait_until_told(*instance);
            (void)fetch(*instance, "GET", {}, Connection::Close);
        }
        Seen seen;
        for (auto const& request : browser.proxy.seen().span().slice(earlier_requests))
            seen.authorizations.append(request.authorization);
        seen.offers_of_http2.extend(Vector<bool> { browser.origin.offers_of_http2().span().slice(earlier_connections) });
        return seen;
    };
    auto of_browser_at_start = authorization_with(credentials);
    auto of_browser_later = authorization_with("_main:23cd"sv);
    auto of_container = authorization_with("work:01ab"sv);

    EXPECT(fetch_with_each() == (Seen { { of_browser_at_start, of_browser_at_start, of_container }, { true, true, true } }));
    application.set_main_session_settings({ .proxy_credentials = HTTP::ProxyCredentials { "_main", "23cd" } });
    EXPECT(fetch_with_each() == (Seen { { of_browser_later, of_browser_later, of_container }, { true, true, true } }));
    application.set_main_session_settings({ .proxy_credentials = HTTP::ProxyCredentials { "_main", "23cd" }, .http2 = false });
    EXPECT(fetch_with_each() == (Seen { { of_browser_later, of_browser_later, of_container }, { false, false, true } }));
    application.set_main_session_settings({});
    EXPECT(fetch_with_each() == (Seen { { of_container }, { true } }));

    for (size_t i = 0; i < instances.size(); ++i)
        EXPECT_EQ(process_of(*instances[i]), processes[i]);
}

TEST_CASE(proxy_socket_options_that_do_not_fit_are_refused)
{
    auto error_with = [](Vector<ByteString> const& options) -> Optional<ByteString> {
        Test::HeadlessTestEnvironment environment { "TestProxySocket"sv };
        Vector<StringView> arguments;
        for (auto const& option : options)
            arguments.append(option);
        auto application = environment.create_application(arguments);
        return application.is_error() ? application.error().string_literal().to_byte_string() : Optional<ByteString> {};
    };
    auto with_path_length = [](size_t length) {
        return ByteString::formatted("--proxy-socket=/{}", ByteString::repeated('a', length - 1));
    };
    auto has_no_address = "--proxy-socket must be an absolute path shorter than 108 bytes"sv;
    EXPECT_EQ(error_with({ "--proxy-socket=proxy.sock" }), has_no_address);
    EXPECT_EQ(error_with({ with_path_length(108) }), has_no_address);
    EXPECT(!error_with({ with_path_length(107) }).has_value());

    // The script would choose the proxy for each request.
    EXPECT_EQ(error_with({ "--proxy-socket=/nonexistent/proxy.sock", "--proxy-autoconfig-url=http://127.0.0.1:1/proxy.pac" }),
        "--proxy-autoconfig-url cannot be used with --proxy-socket"sv);
}

// The variables stay for the native applications of extensions, which reach the network by themselves.
TEST_CASE(proxy_socket_goes_before_the_proxies_of_the_environment)
{
    static constexpr auto variable = "http_proxy"sv;
    static constexpr auto elsewhere = "http://127.0.0.1:1"sv;
    MUST(Core::Environment::set(variable, elsewhere, Core::Environment::Overwrite::Yes));
    ScopeGuard forget_variable = [] { MUST(Core::Environment::unset(variable)); };

    ProxiedBrowser browser;
    EXPECT(WebView::Application::request_server_options().proxy_configuration.is_empty());
    EXPECT_EQ(Core::Environment::get(variable), elsewhere);

    auto password = credentials.substring_view(credentials.find(':').value() + 1);
    for (auto type : { WebView::ProcessType::RequestServer, WebView::ProcessType::WebContent, WebView::ProcessType::WebRTCClient }) {
        for (auto const& entry : WebView::Process::helper_process_environment(type)) {
            EXPECT(!entry.contains(password));
            EXPECT(!entry.contains(elsewhere));
        }
    }
}

TEST_CASE(proxy_socket_credentials_have_to_be_whole)
{
    for (auto malformed : { ""sv, "_main"sv, "_main:"sv }) {
        Test::HeadlessTestEnvironment environment { "TestProxySocket"sv };
        MUST(Core::Environment::set(credentials_variable, malformed, Core::Environment::Overwrite::Yes));
        Array arguments { "--proxy-socket=/nonexistent/proxy.sock"sv };
        EXPECT(environment.create_application(arguments).is_error());
        EXPECT(!Core::Environment::has(credentials_variable));
    }
}

TEST_CASE(without_a_proxy_socket_credentials_for_one_are_forgotten)
{
    Test::HeadlessTestEnvironment environment { "TestProxySocket"sv };
    MUST(Core::Environment::set(credentials_variable, credentials, Core::Environment::Overwrite::Yes));
    auto application = TRY_OR_FAIL(environment.create_application());
    EXPECT(!Core::Environment::has(credentials_variable));
    EXPECT(!WebView::Application::default_session().proxy_credentials().has_value());
}

TEST_CASE(proxy_socket_or_not_credentials_do_not_stay_in_the_memory_of_the_environment)
{
    for (auto has_proxy_socket : { false, true }) {
        Test::HeadlessTestEnvironment environment { "TestProxySocket"sv };
        // NB: The environment takes this text itself, rather than a copy, as it has that of the variables that a process
        //     was started with.
        auto variable = ByteString::formatted("{}={}", credentials_variable, credentials);
        Vector<char> text;
        text.append(variable.characters(), variable.length() + 1);
        VERIFY(putenv(text.data()) == 0);

        Vector<StringView> arguments;
        if (has_proxy_socket)
            arguments.append("--proxy-socket=/nonexistent/proxy.sock"sv);
        auto application = TRY_OR_FAIL(environment.create_application(arguments));
        EXPECT(!Core::Environment::has(credentials_variable));
        EXPECT_EQ(WebView::Application::default_session().proxy_credentials().has_value(), has_proxy_socket);

        auto value = text.span().slice(credentials_variable.length() + 1);
        EXPECT_EQ(value.size(), credentials.length() + 1);
        EXPECT(all_of(value, [](char c) { return c == '\0'; }));
    }
}

// The browser that runs with the profile reaches the network in its own way, which may not be through this proxy.
TEST_CASE(proxy_socket_has_no_running_browser_open_urls)
{
    // NB: The path of the socket that the browsers meet at has to be short.
    Test::HeadlessTestEnvironment environment { "Join"sv };
    auto profile_path = ByteString::formatted("{}/p", environment.directory());
    auto profile_argument = ByteString::formatted("--profile-path={}", profile_path);
    RunningBrowser running_browser { profile_path };
    auto join = [&](Vector<StringView> arguments) {
        arguments.append(profile_argument);
        return environment.create_application<JoiningApplication>(arguments);
    };
    using Request = RunningBrowser::Request;

    EXPECT(!join({ "http://device.test/"sv }).is_error());
    EXPECT_EQ(running_browser.requests(), (Vector<Request> { { false, { "http://device.test/" } } }));

    EXPECT(join({ "--proxy-socket=/nonexistent/proxy.sock"sv, "http://device.test/"sv }).is_error());
    EXPECT_EQ(running_browser.requests().size(), 2u);
    EXPECT(running_browser.requests().last() == (Request { true, {} }));

    // A browser that has nothing to open, as one that an embedder starts, joins as it does without a proxy socket.
    EXPECT(!join({ "--proxy-socket=/nonexistent/proxy.sock"sv }).is_error());
    EXPECT_EQ(running_browser.requests().size(), 3u);
    EXPECT(running_browser.requests().last() == (Request { true, {} }));
}

// The settings file always has a list of languages, which was made of the system's if the user has never set one.
TEST_CASE(proxy_socket_or_not_decides_whether_saved_languages_count)
{
    for (auto has_proxy_socket : { false, true }) {
        Test::HeadlessTestEnvironment environment { "TestProxySocket"sv };
        auto profile_path = ByteString::formatted("{}/profile", environment.directory());
        auto config_path = ByteString::formatted("{}/config", profile_path);
        MUST(Core::Directory::create(config_path, Core::Directory::CreateDirectories::Yes));
        auto settings_file = MUST(Core::File::open(ByteString::formatted("{}/Settings.json", config_path), Core::File::OpenMode::Write));
        MUST(settings_file->write_until_depleted(R"({ "languages": [ "fr" ] })"sv.bytes()));
        settings_file->close();

        auto profile_argument = ByteString::formatted("--profile-path={}", profile_path);
        Vector<StringView> arguments { profile_argument, "--disable-content-blocker"sv };
        if (has_proxy_socket)
            arguments.append("--proxy-socket=/nonexistent/proxy.sock"sv);
        auto application = TRY_OR_FAIL(environment.create_application<GermanApplication>(arguments));
        EXPECT_EQ(WebView::Application::settings().languages(), (Vector<String> { "fr"_string }));

        auto expected_languages = has_proxy_socket ? Vector<String> { "de-DE"_string, "de"_string } : Vector<String> { "fr"_string };
        EXPECT_EQ(WebView::Application::default_session().preferred_languages(), expected_languages);
        EXPECT_EQ(WebView::Application::session_for_container("work"_string)->preferred_languages(), expected_languages);
        EXPECT_EQ(Web::current_loader_config()->config.preferred_languages, expected_languages);
    }
}

// What about:settings shows of the languages and the DNS server, which are not used with a proxy socket.
TEST_CASE(proxy_socket_or_not_decides_where_languages_and_dns_are_set)
{
    // NB: Only one tab of the page shows, so what each element would do in it is asked.
    static constexpr auto sections = R"js((() => {
        const has_place = selector => getComputedStyle(document.querySelector(selector)).display !== "none";
        const text_of = selector => document.querySelector(selector).textContent.trim().split(":")[0];
        return [
            has_place("#languages-settings"), text_of("#languages-description"),
            has_place("#dns-settings-container"), has_place("#custom-dns-settings"), has_place("#dns-proxy-note") && text_of("#dns-proxy-note"),
        ].join("|");
    })())js"sv;
    static constexpr auto dialog = R"js(`${document.querySelector("#languages-dialog").open} ${location.hash}`)js"sv;

    for (auto has_proxy_socket : { false, true }) {
        Test::HeadlessTestEnvironment environment { "TestProxySocket"sv };
        Vector<StringView> arguments;
        if (has_proxy_socket)
            arguments.append("--proxy-socket=/nonexistent/proxy.sock"sv);
        auto application = TRY_OR_FAIL(environment.create_application(arguments));
        WebView::Application::settings().set_dns_settings(WebView::DNSOverUDP { "127.0.0.1", 1, false });

        auto view = Test::create_view();
        auto evaluate = [&](StringView source) {
            static u64 s_request_id = 0;
            Optional<ByteString> answer;
            view->on_evaluate_javascript_result = [&](u64 id, Optional<JsonValue> const& value, Optional<String> const& error, u8) {
                if (id == s_request_id)
                    answer = value.has_value() && value->is_string() ? value->as_string().to_byte_string() : ByteString::formatted("{}", error);
            };
            view->evaluate_javascript(++s_request_id, MUST(String::from_utf8(source)));
            EXPECT(Test::spin_until([&] { return answer.has_value(); }));
            view->on_evaluate_javascript_result = nullptr;
            return answer.value_or({});
        };
        // The page gets the settings some time after it has loaded, and moves on by itself then.
        auto expect_soon = [&](StringView source, StringView expected) {
            for (int attempt = 0; attempt < 250 && evaluate(source) != expected; ++attempt)
                wait_for(AK::Duration::from_milliseconds(20));
            EXPECT_EQ(evaluate(source), expected);
        };
        auto expected_sections = has_proxy_socket
            ? "false|Set in parasol, for tabs without a container and for each container|false|false|Set in parasol, DNS servers and hosts included"sv
            : "true|Languages that websites are asked to use, in order of preference.|true|true|false"sv;
        auto expected_dialog = has_proxy_socket ? "false #browsing"sv : "true #editLanguages"sv;

        view->load_from_browser_ui(URL::Parser::basic_parse("about:settings#editLanguages"sv).release_value());
        expect_soon(sections, expected_sections);
        expect_soon(dialog, expected_dialog);

        // From here on the page only hears of what changes.
        WebView::Application::settings().set_dns_settings(WebView::DNSOverUDP { "127.0.0.1", 2, false });
        WebView::Application::settings().set_languages({ "fr"_string });
        view->run_javascript(R"js(document.querySelector("#languages-dialog").close();)js"_string);
        expect_soon(dialog, "false #browsing"sv);
        view->run_javascript(R"js(location.hash = "editLanguages";)js"_string);
        expect_soon(dialog, expected_dialog);
        wait_for(AK::Duration::from_milliseconds(200));
        expect_soon(dialog, expected_dialog);
        expect_soon(sections, expected_sections);
    }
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

// Only the RequestServer sees which version of HTTP a request uses, so it needs to know whatever the proxy is.
TEST_CASE(proxy_socket_or_not_the_session_decides_about_http2)
{
    auto expect_http2_setting = [](WebView::BrowsingSession const& session, bool expected) {
        auto pair = MUST(IPC::Transport::create_paired());
        auto client = make_ref_counted<Requests::RequestControlClient>(move(pair.local));
        auto request_server = MUST(pair.remote_handle.create_transport());
        WebView::apply_session_network_settings(*client, session);

        using SetHttp2Enabled = Messages::RequestServerControl::SetHttp2Enabled;
        Optional<bool> enabled;
        request_server->set_up_read_hook([] { });
        Test::spin_until([&] {
            (void)request_server->read_as_many_messages_as_possible_without_blocking([&](IPC::Transport::Message&& bytes) {
                auto message = MUST(RequestServerControlEndpoint::decode_message(bytes.bytes.bytes(), bytes.attachments));
                if (message->message_id() == SetHttp2Enabled::static_message_id())
                    enabled = static_cast<SetHttp2Enabled const&>(*message).enabled();
            });
            return enabled.has_value();
        });
        EXPECT_EQ(enabled, expected);
    };
    auto expect_http2_settings = [&](WebView::Application& application) {
        application.set_container_settings("work"_string, { .http2 = false });
        expect_http2_setting(WebView::Application::default_session(), true);
        expect_http2_setting(WebView::Application::session_for_container("work"_string), false);
    };

    {
        ProxiedBrowser browser;
        expect_http2_settings(*browser.application);
    }
    {
        DirectBrowser browser { Test::ServesHttp3::No };
        expect_http2_settings(*browser.application);
    }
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

// The proxy cannot know that a UDP port is closed before something is sent there, so it makes a tunnel, and closes it as
// the server is connected to.
TEST_CASE(proxy_socket_falls_back_from_a_closed_udp_port_at_once)
{
    for (auto method : { "GET"sv, "POST"sv }) {
        ProxiedBrowser browser { Test::ServesHttp3::OnClosedPort };
        auto instance = TRY_OR_FAIL(WebView::Application::request_server_manager().browser_instance(WebView::Application::default_session()));
        if (!expect_answer_of_origin(fetch(*instance, "GET", {}, Connection::Close)))
            return;

        auto start = MonotonicTime::now();
        expect_answer_of_origin(fetch(*instance, method, method == "POST"sv ? "body"sv : ""sv, Connection::KeepAlive));
        auto duration = MonotonicTime::now() - start;
        // NB: libcurl waits for a second when the tunnel has a clean end.
        if (duration >= AK::Duration::from_milliseconds(700))
            FAIL(ByteString::formatted("The request took {} ms", duration.to_milliseconds()));

        EXPECT_EQ(browser.origin.tcp_requests(), (Vector<ByteString> { "GET"sv, method }));
        auto seen = browser.proxy.seen();
        EXPECT_EQ(seen.size(), 3u);
        if (seen.size() == 3)
            EXPECT(!seen[0].is_udp && seen[1].is_udp && !seen[2].is_udp);
    }
}

// As when the user switches HTTP/3 off, while nothing uses the connection.
TEST_CASE(proxy_socket_sends_a_post_over_tcp_after_an_idle_udp_tunnel_closed)
{
    for (auto tunnel_end : { Test::TestProxy::TunnelEnd::Reset, Test::TestProxy::TunnelEnd::Clean }) {
        run_with_http3_connection<ProxiedBrowser>([&](ProxiedBrowser& browser, auto& instance, StringView url) {
            browser.proxy.udp_tunnel_end.store(tunnel_end);
            browser.proxy.refuses_udp.store(true);
            browser.proxy.close_udp_tunnels();
            EXPECT(poll_until([&] { return browser.proxy.open_udp_tunnels() == 0; }));

            expect_answer_of_origin(fetch(instance, "POST", "body"sv, Connection::KeepAlive, url));
            EXPECT_EQ(browser.origin.tcp_requests(), (Vector<ByteString> { "GET"sv, "POST"sv }));
            EXPECT_EQ(browser.origin.http3_server().received_requests(), 1u);
        });
    }
}

// A server may have acted on a request that it did not answer. Only one that has the same effect the second time is sent
// again.
TEST_CASE(proxy_socket_does_not_repeat_a_post_that_was_sent)
{
    for (auto uses_new_connection : { false, true }) {
        for (auto method : { "GET"sv, "PUT"sv, "POST"sv }) {
            run_with_http3_connection<ProxiedBrowser>([&](ProxiedBrowser& browser, auto& instance, StringView url) {
                auto& http3_server = browser.origin.http3_server();
                if (uses_new_connection) {
                    browser.proxy.close_udp_tunnels();
                    EXPECT(poll_until([&] { return browser.proxy.open_udp_tunnels() == 0; }));
                }

                http3_server.set_answer(Test::Http3Answer::None);
                PendingRequest request { instance, method, method == "GET"sv ? ""sv : "body"sv, Connection::KeepAlive, url };
                EXPECT(poll_until([&] { return http3_server.received_requests() == 2; }));
                EXPECT_EQ(http3_server.accepted_connections(), uses_new_connection ? 2u : 1u);

                // As when the user switches HTTP/3 off.
                browser.proxy.refuses_udp.store(true);
                browser.proxy.close_udp_tunnels();
                auto const& response = request.wait_until_finished();
                Vector<ByteString> expected_tcp_requests { "GET"sv };
                if (method == "POST"sv) {
                    EXPECT(response.error.has_value());
                } else {
                    expect_answer_of_origin(response);
                    expected_tcp_requests.append(method);
                }
                EXPECT_EQ(browser.origin.tcp_requests(), expected_tcp_requests);
                EXPECT_EQ(http3_server.received_requests(), 2u);
            });
        }
    }
}

// As when the user picks another proxy, which carries UDP as well.
TEST_CASE(proxy_socket_does_not_repeat_a_post_over_a_new_udp_tunnel)
{
    for (auto tunnel_end : { Test::TestProxy::TunnelEnd::Reset, Test::TestProxy::TunnelEnd::Clean }) {
        for (auto method : { "GET"sv, "POST"sv }) {
            run_with_http3_connection<ProxiedBrowser>([&](ProxiedBrowser& browser, auto& instance, StringView url) {
                auto& http3_server = browser.origin.http3_server();
                http3_server.set_answer(Test::Http3Answer::None);
                PendingRequest request { instance, method, method == "GET"sv ? ""sv : "body"sv, Connection::KeepAlive, url };
                EXPECT(poll_until([&] { return http3_server.received_requests() == 2; }));
                // NB: While the RequestServer still has something to send, it finds out that the tunnel is gone.
                wait_for(AK::Duration::from_milliseconds(200));

                http3_server.set_answer(Test::Http3Answer::Whole);
                browser.proxy.udp_tunnel_end.store(tunnel_end);
                browser.proxy.close_udp_tunnels();
                auto const& response = request.wait_until_finished(AK::Duration::from_seconds(2));
                size_t tcp_request_count = 1;
                size_t http3_request_count = 2;
                if (method == "POST"sv) {
                    EXPECT(response.error.has_value());
                } else if (tunnel_end == Test::TestProxy::TunnelEnd::Clean) {
                    expect_answer_of_origin(response);
                    ++tcp_request_count;
                } else {
                    // NB: libcurl hears of a reset, and sends the request again by itself, which is over HTTP/3.
                    expect_answer_over_http3(response);
                    ++http3_request_count;
                }
                EXPECT_EQ(browser.origin.tcp_requests().size(), tcp_request_count);
                EXPECT_EQ(http3_server.received_requests(), http3_request_count);
            });
        }
    }
}

TEST_CASE(proxy_socket_repeats_a_post_that_the_server_refused_to_look_at)
{
    run_with_http3_connection<ProxiedBrowser>([&](ProxiedBrowser& browser, auto& instance, StringView url) {
        auto& http3_server = browser.origin.http3_server();
        http3_server.set_answer(Test::Http3Answer::Rejection);
        expect_answer_over_http3(fetch(instance, "POST", "body"sv, Connection::KeepAlive, url));
        EXPECT_EQ(http3_server.received_requests(), 3u);
    });
}

TEST_CASE(proxy_socket_does_not_repeat_a_request_with_an_answer)
{
    run_with_http3_connection<ProxiedBrowser>([&](ProxiedBrowser& browser, auto& instance, StringView url) {
        auto& http3_server = browser.origin.http3_server();
        // NB: All that comes of this answer is the status.
        http3_server.set_answer(Test::Http3Answer::Part, {});
        PendingRequest request { instance, "GET", {}, Connection::KeepAlive, url };
        EXPECT(poll_until([&] { return http3_server.received_requests() == 2; }));
        // Once this answer is there, so is the one before it.
        http3_server.set_answer(Test::Http3Answer::Whole);
        expect_answer_over_http3(fetch(instance, "GET", {}, Connection::KeepAlive, url));

        browser.proxy.refuses_udp.store(true);
        browser.proxy.close_udp_tunnels();
        EXPECT(request.wait_until_finished().error.has_value());
        EXPECT_EQ(browser.origin.tcp_requests(), (Vector<ByteString> { "GET"sv }));
    });
}

// As above, where a server ends the connection as it goes away.
TEST_CASE(without_a_proxy_socket_a_post_that_was_sent_is_not_repeated_either)
{
    for (auto method : { "GET"sv, "POST"sv }) {
        run_with_http3_connection<DirectBrowser>([&](DirectBrowser& browser, auto& instance, StringView url) {
            auto& http3_server = browser.origin.http3_server();
            http3_server.set_answer(Test::Http3Answer::HangUp);
            auto response = fetch(instance, method, method == "POST"sv ? "body"sv : ""sv, Connection::KeepAlive, url);
            if (method == "GET"sv) {
                expect_answer_of_origin(response);
                EXPECT_EQ(browser.origin.tcp_requests(), (Vector<ByteString> { "GET"sv, "GET"sv }));
            } else {
                EXPECT(response.error.has_value());
                EXPECT_EQ(browser.origin.tcp_requests(), (Vector<ByteString> { "GET"sv }));
            }
            EXPECT_EQ(http3_server.received_requests(), 2u);
        });
    }
}

// libcurl does not notice when a tunnel that carries HTTP/3 is at its end, and tries over and over.
TEST_CASE(proxy_socket_ends_requests_of_a_closed_udp_tunnel)
{
    for (auto tunnel_end : { Test::TestProxy::TunnelEnd::Reset, Test::TestProxy::TunnelEnd::Clean }) {
        run_with_http3_connection<ProxiedBrowser>([&](ProxiedBrowser& browser, auto& instance, StringView url) {
            browser.proxy.udp_tunnel_end.store(tunnel_end);
            browser.origin.http3_server().set_answer(Test::Http3Answer::Part, "part"sv);
            PendingRequest first { instance, "GET", {}, Connection::KeepAlive, url };
            PendingRequest second { instance, "GET", {}, Connection::KeepAlive, url };
            EXPECT(Test::spin_until([&] { return first.response.body == "part"sv && second.response.body == "part"sv; }));

            browser.origin.http3_server().set_answer(Test::Http3Answer::Whole);
            browser.proxy.close_udp_tunnels();
            EXPECT(first.wait_until_finished(AK::Duration::from_seconds(2)).error.has_value());
            EXPECT(second.wait_until_finished(AK::Duration::from_seconds(2)).error.has_value());

            // NB: The connection is still in libcurl's pool. libcurl only looks at it again for a request that comes more
            //     than a second later, and then takes two seconds to close it.
            wait_for(AK::Duration::from_milliseconds(1200));
            auto pid = process_of(instance);
            auto cpu_time_before = cpu_time_of(pid);
            expect_answer_over_http3(fetch(instance, "GET", {}, Connection::KeepAlive, url));
            wait_for(AK::Duration::from_seconds(1));
            auto cpu_time = cpu_time_of(pid) - cpu_time_before;
            if (cpu_time >= AK::Duration::from_milliseconds(200))
                FAIL(ByteString::formatted("The RequestServer was busy for {} ms", cpu_time.to_milliseconds()));
        });
    }
}

// The transfer of a finished request stays with libcurl until the client has taken the response, and its connection may
// be in use by others.
TEST_CASE(proxy_socket_leaves_a_finished_request_of_a_closed_udp_tunnel_alone)
{
    for (auto tunnel_end : { Test::TestProxy::TunnelEnd::Reset, Test::TestProxy::TunnelEnd::Clean }) {
        run_with_http3_connection<ProxiedBrowser>([&](ProxiedBrowser& browser, auto& instance, StringView url) {
            browser.proxy.udp_tunnel_end.store(tunnel_end);
            auto& http3_server = browser.origin.http3_server();
            // NB: This is more than the socket to the client holds.
            auto body = ByteString::repeated('x', 4 * MiB);
            http3_server.set_answer(Test::Http3Answer::Whole, body);
            PendingRequest finished { instance, "GET", {}, Connection::KeepAlive, url };
            finished.request->set_body_delivery_paused(true);
            EXPECT(poll_until([&] { return http3_server.received_requests() == 2; }));

            http3_server.set_answer(Test::Http3Answer::None);
            PendingRequest unfinished { instance, "GET", {}, Connection::KeepAlive, url };
            EXPECT(poll_until([&] { return http3_server.received_requests() == 3; }));
            // Nothing tells when the RequestServer has all of the response.
            wait_for(AK::Duration::from_seconds(1));

            browser.proxy.refuses_udp.store(true);
            browser.proxy.close_udp_tunnels();
            expect_answer_of_origin(unfinished.wait_until_finished());
            finished.request->resume_body_delivery();
            auto const& response = finished.wait_until_finished();
            EXPECT(!response.error.has_value());
            EXPECT_EQ(response.body.length(), body.length());
            EXPECT(response.body == body);
        });
    }
}

TEST_CASE(proxy_socket_carries_webrtc)
{
    for (auto is_sandboxed : { true, false }) {
        ProxiedBrowser browser { Test::ServesHttp3::No, is_sandboxed ? Vector<StringView> {} : Vector { "--disable-sandbox"sv } };
        auto main_credentials = HTTP::ProxyCredentials::parse(credentials).release_value();

        CallingPage page { WebView::Application::default_session() };
        expect_only_a_name(page.gather_candidates());
        Vector<Test::TestProxy::Call> expected_calls {
            { main_credentials.username, main_credentials.password, Test::TestProxy::Command::ListInterfaces },
            { main_credentials.username, main_credentials.password, Test::TestProxy::Command::Udp },
        };
        EXPECT(browser.proxy.calls() == expected_calls);

        // The connection is still there, so this is what the helper has while it is in use.
        auto helpers = page.helpers();
        EXPECT_EQ(helpers.size(), 1u);
        for (auto pid : helpers) {
            EXPECT(!has_ip_socket(pid));
            // NB: The process inherits the filters that the test runs under, in a container for one.
            if (is_sandboxed)
                EXPECT(seccomp_filter_count_of(pid) > seccomp_filter_count_of(getpid()));

            auto arguments = arguments_of(pid);
            EXPECT(arguments.contains_slow("--proxy-socket"sv));
            EXPECT(arguments.contains_slow(is_sandboxed ? "/ladybird/proxy"sv : browser.proxy.path().view()));
            EXPECT_EQ(arguments.contains_slow("--connect-broker-fd"sv), is_sandboxed);
            EXPECT(!arguments.contains_slow("--disable-network"sv));

            for (auto file : { "cmdline"sv, "environ"sv })
                EXPECT(!read_file(ByteString::formatted("/proc/{}/{}", pid, file)).contains(main_credentials.password));
        }
    }
}

TEST_CASE(proxy_socket_without_credentials_keeps_webrtc_off_the_network)
{
    ProxiedBrowser browser;

    // The browser was started with credentials for the ordinary session alone.
    auto container = WebView::Application::session_for_container("work"_string);
    CallingPage page { *container };
    EXPECT(page.gather_candidates().candidates.is_empty());

    auto helpers = page.helpers();
    EXPECT_EQ(helpers.size(), 1u);
    for (auto pid : helpers) {
        // NB: This has the helper enter a sandbox in which it can make no socket.
        auto arguments = arguments_of(pid);
        EXPECT(arguments.contains_slow("--disable-network"sv));
        // Neither does it get anything that would lead to the proxy.
        EXPECT(!arguments.contains_slow("--proxy-socket"sv));
        EXPECT(!arguments.contains_slow("--connect-broker-fd"sv));
        EXPECT(!has_ip_socket(pid));
    }

    // The proxy takes connections in the order they were made, so it would have seen one of the container's by the time
    // this page has its candidates.
    CallingPage page_of_main_session { WebView::Application::default_session() };
    expect_only_a_name(page_of_main_session.gather_candidates());
    for (auto const& call : browser.proxy.calls())
        EXPECT_EQ(call.username, "_main"sv);
}

TEST_CASE(proxy_socket_webrtc_of_a_session_uses_its_login)
{
    ProxiedBrowser browser;
    browser.application->set_container_settings("work"_string, { .proxy_credentials = HTTP::ProxyCredentials { "work", "01ab" } });

    auto private_session = WebView::Application::session_for_new_view(WebView::IsPrivate::Yes);
    auto container = WebView::Application::session_for_container("work"_string);
    for (auto* session : { &WebView::Application::default_session(), private_session.ptr(), container.ptr() }) {
        auto expected = session == container.ptr() ? "work:01ab"sv : credentials;
        auto earlier_calls = browser.proxy.calls().size();
        CallingPage page { *session };
        expect_only_a_name(page.gather_candidates());
        auto calls = browser.proxy.calls();
        EXPECT_EQ(calls.size(), earlier_calls + 2);
        for (auto const& call : calls.span().slice(earlier_calls))
            EXPECT_EQ(ByteString::formatted("{}:{}", call.username, call.password), expected);
    }
}

// As with requests, a page may be there before the UI has said anything about its session, and stays as it says something
// else.
TEST_CASE(proxy_socket_webrtc_goes_by_credentials_as_they_are)
{
    ProxiedBrowser browser;
    auto& application = *browser.application;
    auto container = WebView::Application::session_for_container("work"_string);

    // Each login that the proxy saw since the last time, once.
    size_t earlier_calls = 0;
    auto logins_of_new_calls = [&] {
        Vector<ByteString> logins;
        auto calls = browser.proxy.calls();
        for (auto const& call : calls.span().slice(earlier_calls)) {
            auto login = ByteString::formatted("{}:{}", call.username, call.password);
            if (!logins.contains_slow(login))
                logins.append(move(login));
        }
        earlier_calls = calls.size();
        return logins;
    };

    CallingPage page_of_main_session { WebView::Application::default_session() };
    expect_only_a_name(page_of_main_session.gather_candidates());
    EXPECT_EQ(logins_of_new_calls(), (Vector<ByteString> { credentials }));
    auto helpers_of_main_session = page_of_main_session.helpers();
    EXPECT_EQ(helpers_of_main_session.size(), 1u);

    CallingPage page { *container };
    EXPECT(page.gather_candidates().candidates.is_empty());

    HTTP::ProxyCredentials first { "work", "01ab" };
    HTTP::ProxyCredentials second { "work", "23cd" };
    application.set_container_settings("work"_string, { .proxy_credentials = first });
    page.expect_end_of_connection();
    expect_only_a_name(page.gather_candidates());
    EXPECT_EQ(logins_of_new_calls(), (Vector<ByteString> { "work:01ab" }));

    application.set_container_settings("work"_string, { .proxy_credentials = second });
    page.expect_end_of_connection();
    expect_only_a_name(page.gather_candidates());
    EXPECT_EQ(logins_of_new_calls(), (Vector<ByteString> { "work:23cd" }));

    // Nothing else about the session ends a call.
    auto helpers = page.helpers();
    application.set_container_settings("work"_string, { .proxy_credentials = second, .preferred_languages = { "de-DE"_string }, .http2 = false });
    expect_only_a_name(page.gather_candidates());
    EXPECT_EQ(page.helpers(), helpers);
    EXPECT_EQ(logins_of_new_calls(), (Vector<ByteString> { "work:23cd" }));

    application.set_container_settings("work"_string, {});
    page.expect_end_of_connection();
    EXPECT(page.gather_candidates().candidates.is_empty());
    EXPECT(logins_of_new_calls().is_empty());

    // All of that was about the container alone, and this is about the others.
    EXPECT_EQ(page_of_main_session.helpers(), helpers_of_main_session);
    helpers = page.helpers();
    application.set_main_session_settings({ .proxy_credentials = HTTP::ProxyCredentials { "_main", "45ef" } });
    page_of_main_session.expect_end_of_connection();
    expect_only_a_name(page_of_main_session.gather_candidates());
    EXPECT_EQ(logins_of_new_calls(), (Vector<ByteString> { "_main:45ef" }));
    EXPECT_EQ(page.helpers(), helpers);
}

TEST_CASE(proxy_socket_credentials_that_are_too_long_do_not_stop_the_browser)
{
    ProxiedBrowser browser;
    // This is more than fits into a pipe that nothing reads.
    browser.application->set_container_settings("work"_string, { .proxy_credentials = HTTP::ProxyCredentials { "work", ByteString::repeated('0', 128 * KiB) } });

    auto container = WebView::Application::session_for_container("work"_string);
    CallingPage page { *container };
    EXPECT_EQ(page.make_connection(), "OperationError"sv);
    EXPECT(page.helpers().is_empty());
}

// A helper that is to go through the proxy must not go around it, so there is none without all that it takes.
TEST_CASE(proxy_socket_webrtc_helper_does_not_run_without_a_login)
{
    ProxiedBrowser browser;
    auto helper_path = TRY_OR_FAIL(WebView::Application::the().helper_process_paths(LADYBIRD_HELPER_PREFIX "webrtc"sv)).paths.first();

    // Starts a helper for a renderer that is gone right away, which one that works takes for a reason to end without an
    // error. Returns whether it did.
    auto runs_with = [&](StringView proxy_socket, Optional<StringView> login) {
        auto startup_channel = MUST(Core::System::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
        startup_channel[0].close();
        auto pipe = MUST(Core::System::pipe2(O_CLOEXEC));
        if (login.has_value())
            EXPECT_EQ(MUST(Core::System::write(pipe[1].fd(), login->bytes())), login->length());
        pipe[1].close();

        Array<ByteString, 2> arguments { "--proxy-socket"sv, proxy_socket };
        Vector<Core::InheritedHandle> inherited_handles { { "ipc"sv, startup_channel[1] } };
        if (login.has_value())
            inherited_handles.append({ "proxy-credentials"sv, pipe[0] });
        auto process = MUST(Core::Process::spawn({
            .executable = helper_path,
            .die_with_parent = true,
            .arguments = arguments,
            .inherited_handles = move(inherited_handles),
        }));
        return MUST(process.wait_for_termination()) == 0;
    };
    auto path = browser.proxy.path().view();
    EXPECT(runs_with(path, "name:password"sv));
    EXPECT(!runs_with(path, {}));
    EXPECT(!runs_with(path, ""sv));
    EXPECT(!runs_with(path, "name"sv));
    EXPECT(!runs_with(path, "name:"sv));
    EXPECT(!runs_with(""sv, "name:password"sv));
}

// The browser has its helpers log statistics, but not the WebRTCClient, which can't.
TEST_CASE(webrtc_without_a_proxy_socket_works_while_statistics_are_logged)
{
    Test::HeadlessTestEnvironment environment { "TestProxySocket"sv };
    auto statistics_argument = ByteString::formatted("--stats-log-dir={}/statistics", environment.directory());
    Array arguments { statistics_argument.view() };
    auto application = MUST(environment.create_application(arguments));

    CallingPage page { WebView::Application::default_session() };
    EXPECT_EQ(page.make_connection(), ""sv);
}
