/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "HeadlessTest.h"
#include <AK/Array.h>
#include <AK/Atomic.h>
#include <AK/HashMap.h>
#include <AK/JsonObject.h>
#include <AK/LexicalPath.h>
#include <AK/StringBuilder.h>
#include <LibCore/EventLoop.h>
#include <LibCore/System.h>
#include <LibCore/Timer.h>
#include <LibGfx/SystemTheme.h>
#include <LibTest/TestCase.h>
#include <LibThreading/Thread.h>
#include <LibURL/Parser.h>
#include <LibWebCommon/AppSettings.h>
#include <LibWebCommon/Page/InputEvent.h>
#include <LibWebView/HeadlessWebView.h>
#include <LibWebView/Utilities.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>

namespace {

// Serves a few pages, which 127.0.0.1, localhost and app.localhost all reach: three origins of one server.
class TestHttpServer {
public:
    TestHttpServer()
    {
        m_socket = MUST(Core::System::socket(AF_INET, SOCK_STREAM, 0));

        int reuse_address = 1;
        MUST(Core::System::setsockopt(m_socket, SOL_SOCKET, SO_REUSEADDR, &reuse_address, sizeof(reuse_address)));

        sockaddr_in address {};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        MUST(Core::System::bind(m_socket, reinterpret_cast<sockaddr*>(&address), sizeof(address)));
        MUST(Core::System::listen(m_socket, 16));
        // accept() must not block when a connection that poll() reported is gone by then.
        MUST(Core::System::fcntl(m_socket, F_SETFL, O_NONBLOCK));

        socklen_t address_size = sizeof(address);
        VERIFY(::getsockname(m_socket, reinterpret_cast<sockaddr*>(&address), &address_size) == 0);
        m_port = ntohs(address.sin_port);

        m_thread = Threading::Thread::construct("TestHttpServer"sv, [this] -> intptr_t {
            run();
            return 0;
        });
        m_thread->start();
    }

    ~TestHttpServer()
    {
        m_shutting_down.store(true);
        (void)m_thread->join();
        (void)Core::System::close(m_socket);
    }

    URL::URL url(StringView host, StringView path) const
    {
        return URL::Parser::basic_parse(ByteString::formatted("http://{}:{}{}", host, m_port, path)).release_value();
    }

    u16 port() const { return m_port; }

    Web::OriginPattern origin(StringView host) const
    {
        return Web::OriginPattern::parse(ByteString::formatted("http://{}:{}", host, m_port)).release_value();
    }

private:
    // A connection made to wake accept() can be lost to a signal, so poll and recheck for shutdown instead.
    void run()
    {
        while (!m_shutting_down.load()) {
            pollfd poll_fd { .fd = m_socket, .events = POLLIN, .revents = 0 };
            auto ready = Core::System::poll({ &poll_fd, 1 }, 100);
            if (ready.is_error() && ready.error().code() != EINTR)
                return;
            if (ready.is_error() || ready.value() == 0)
                continue;

            auto client = ::accept(m_socket, nullptr, nullptr);
            if (client < 0) {
                if (errno == EAGAIN || errno == ECONNABORTED)
                    continue;
                return;
            }
            // Accepted sockets inherit O_NONBLOCK on some platforms.
            MUST(Core::System::fcntl(client, F_SETFL, 0));
            respond(client);
            (void)Core::System::close(client);
        }
    }

    ByteString page(StringView path) const
    {
        if (path == "/page"sv) {
            // A link over the whole viewport, to another origin.
            return ByteString::formatted("<!DOCTYPE html><title>App</title><a href=\"http://localhost:{}/other\" "
                                         "style=\"position:fixed;left:0;top:0;width:800px;height:600px\">Out</a>",
                m_port);
        }
        if (path == "/other"sv)
            return "<!DOCTYPE html><title>Other</title>";
        if (path == "/landed"sv)
            return "<!DOCTYPE html><title>Landed</title>";
        if (path == "/init"sv)
            return "<!DOCTYPE html><title>Waiting</title><script>document.title = (window.injected || 'missing') + ',' + typeof parasol;</script>";
        if (path == "/message"sv)
            return "<!DOCTYPE html><title>Message</title><script>parasol.postMessage({ clicked: 'save', n: 1 });</script>";
        return {};
    }

    Optional<ByteString> redirect(StringView path) const
    {
        if (path == "/redirect-out"sv)
            return ByteString::formatted("http://localhost:{}/other", m_port);
        // Out to another origin and back, as single sign-on goes.
        if (path == "/bounce"sv)
            return ByteString::formatted("http://localhost:{}/bounce-back", m_port);
        if (path == "/bounce-back"sv)
            return ByteString::formatted("http://127.0.0.1:{}/landed", m_port);
        return {};
    }

    void respond(int client)
    {
        StringBuilder request;
        Array<u8, 4096> buffer;
        while (!request.string_view().contains("\r\n\r\n"sv)) {
            auto read = Core::System::read(client, buffer);
            if (read.is_error() || read.value() == 0)
                return;
            request.append(StringView { buffer.span().trim(read.value()) });
        }

        auto request_line = request.string_view().lines().first();
        auto parts = request_line.split_view(' ');
        auto path = parts.size() >= 2 ? parts[1] : ""sv;

        ByteString response;
        if (auto location = redirect(path); location.has_value()) {
            response = ByteString::formatted("HTTP/1.1 302 Found\r\nLocation: {}\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", *location);
        } else if (auto body = page(path); !body.is_empty()) {
            response = ByteString::formatted("HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}", body.length(), body);
        } else {
            response = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"sv;
        }
        (void)write_all(client, response.bytes());
    }

    static bool write_all(int fd, ReadonlyBytes bytes)
    {
        while (!bytes.is_empty()) {
            auto written = Core::System::write(fd, bytes);
            if (written.is_error() || written.value() == 0)
                return false;
            bytes = bytes.slice(written.value());
        }
        return true;
    }

    int m_socket { -1 };
    u16 m_port { 0 };
    RefPtr<Threading::Thread> m_thread;
    Atomic<bool> m_shutting_down { false };
};

class TestApplication : public Test::HeadlessApplication {
    WEB_VIEW_APPLICATION(TestApplication)

public:
    explicit TestApplication(Optional<ByteString> ladybird_binary_path)
        : Test::HeadlessApplication(move(ladybird_binary_path))
    {
    }

    // NB: Only in test mode does a link take a click the UI process delivers as the user's.
    virtual void create_platform_options(WebView::BrowserOptions& browser_options, WebView::RequestServerOptions&, WebView::WebContentOptions&) override
    {
        browser_options.headless_mode = WebView::HeadlessMode::Test;
        browser_options.disable_sql_database = WebView::DisableSQLDatabase::Yes;
    }
};

template<typename Condition>
void wait_for(StringView what, Condition condition)
{
    auto deadline = Core::Timer::create_single_shot(AK::Duration::from_seconds(30), [] { });
    deadline->start();
    Core::EventLoop::current().spin_until([&] { return condition() || !deadline->is_active(); });
    if (!condition()) {
        warnln("FAIL: {} within 30 seconds", what);
        VERIFY_NOT_REACHED();
    }
}

// Settles every load the view is in, then checks the view shows url.
void expect_url(WebView::ViewImplementation& view, URL::URL const& url)
{
    wait_for("the view to stop loading"sv, [&] { return !view.is_loading(); });
    if (view.url() != url) {
        warnln("FAIL: the view shows {}, not {}", view.url(), url);
        VERIFY_NOT_REACHED();
    }
}

void load(WebView::ViewImplementation& view, URL::URL const& url)
{
    bool loaded = false;
    view.on_load_finish = [&](URL::URL const& finished) { loaded |= finished == url; };
    view.load_from_browser_ui(url);
    wait_for(ByteString::formatted("{} to load", url), [&] { return loaded; });
    view.on_load_finish = nullptr;
    expect_url(view, url);
}

void click(WebView::ViewImplementation& view, Web::DevicePixelPoint position)
{
    view.enqueue_input_event(Web::MouseEvent {
        .type = Web::MouseEvent::Type::MouseDown,
        .position = position,
        .screen_position = position,
        .button = Web::UIEvents::MouseButton::Primary,
        .buttons = Web::UIEvents::MouseButton::Primary,
        .click_count = 1,
        .browser_data = nullptr,
    });
    view.enqueue_input_event(Web::MouseEvent {
        .type = Web::MouseEvent::Type::MouseUp,
        .position = position,
        .screen_position = position,
        .button = Web::UIEvents::MouseButton::Primary,
        .click_count = 1,
        .browser_data = nullptr,
    });
}

struct Blocked {
    URL::URL url;
    Web::HTML::UserNavigationInvolvement user_involvement;
};

// Runs code that starts a navigation the view refuses, and returns how it was reported.
template<typename Navigate>
Blocked expect_blocked(StringView what, WebView::ViewImplementation& view, Navigate navigate)
{
    Optional<Blocked> blocked;
    view.on_navigation_blocked = [&](URL::URL const& url, Web::HTML::UserNavigationInvolvement user_involvement) {
        blocked = Blocked { url, user_involvement };
    };
    navigate();
    wait_for(ByteString::formatted("{} to be refused", what), [&] { return blocked.has_value(); });
    view.on_navigation_blocked = nullptr;
    return blocked.release_value();
}

struct Evaluation {
    Optional<JsonValue> value;
    Optional<String> error;
    u8 error_kind { 0 };
};

Evaluation evaluate(WebView::ViewImplementation& view, StringView source, Function<void()> meanwhile = nullptr)
{
    static u64 next_request_id = 1;
    auto request_id = next_request_id++;
    Optional<Evaluation> evaluation;
    view.on_evaluate_javascript_result = [&](u64 id, Optional<JsonValue> const& value, Optional<String> const& error, u8 error_kind) {
        if (id == request_id)
            evaluation = Evaluation { value, error, error_kind };
    };
    view.evaluate_javascript(request_id, MUST(String::from_utf8(source)));
    if (meanwhile)
        meanwhile();
    wait_for(ByteString::formatted("{} to be evaluated", source), [&] { return evaluation.has_value(); });
    view.on_evaluate_javascript_result = nullptr;
    return evaluation.release_value();
}

void expect_value(WebView::ViewImplementation& view, StringView source, StringView json)
{
    auto evaluation = evaluate(view, source);
    if (evaluation.error_kind != WebView::ViewImplementation::EVALUATE_JAVASCRIPT_SUCCEEDED || !evaluation.value.has_value() || evaluation.value->serialized() != json) {
        warnln("FAIL: {} gave {} (error {}: {}), not {}", source, evaluation.value.map([](auto const& value) { return value.serialized(); }), evaluation.error_kind, evaluation.error, json);
        VERIFY_NOT_REACHED();
    }
}

void expect_error(WebView::ViewImplementation& view, StringView source, StringView message)
{
    auto evaluation = evaluate(view, source);
    if (evaluation.error_kind != WebView::ViewImplementation::EVALUATE_JAVASCRIPT_THREW || !evaluation.error.has_value() || !evaluation.error->bytes_as_string_view().contains(message)) {
        warnln("FAIL: {} gave error {}: {}, not one with {}", source, evaluation.error_kind, evaluation.error, message);
        VERIFY_NOT_REACHED();
    }
}

void expect_title(WebView::ViewImplementation& view, StringView title)
{
    auto json = ByteString::formatted("\"{}\"", title);
    wait_for(ByteString::formatted("the title {}", title), [&] {
        auto evaluation = evaluate(view, "document.title"sv);
        return evaluation.value.has_value() && evaluation.value->serialized() == json.view();
    });
}

void allowlist_keeps_the_view_to_its_origins(Core::AnonymousBuffer const& theme, TestHttpServer const& server)
{
    auto view = WebView::HeadlessWebView::create(theme, { 800, 600 });
    wait_for("the initial about:blank to load"sv, [&] { return !view->is_loading(); });
    auto subdomains = Web::OriginPattern::parse(ByteString::formatted("http://*.localhost:{}", server.port())).release_value();
    view->set_app_settings({ .allowed_origins = Vector { server.origin("127.0.0.1"sv), subdomains }, .init_scripts = {}, .messaging_origins = {} });

    auto page = server.url("127.0.0.1"sv, "/page"sv);
    load(*view, page);

    auto other = server.url("localhost"sv, "/other"sv);
    auto by_script = expect_blocked("a navigation by script"sv, *view, [&] {
        view->run_javascript(MUST(String::formatted("location.href = '{}';", other)));
    });
    EXPECT_EQ(by_script.url, other);
    EXPECT(by_script.user_involvement == Web::HTML::UserNavigationInvolvement::None);
    expect_url(*view, page);
    expect_value(*view, "document.title"sv, "\"App\""sv);
    outln("a script's navigation to another origin is refused, and the page stays");

    auto by_click = expect_blocked("a click on a link"sv, *view, [&] { click(*view, { 400, 300 }); });
    EXPECT_EQ(by_click.url, other);
    EXPECT(by_click.user_involvement == Web::HTML::UserNavigationInvolvement::Activation);
    expect_url(*view, page);
    outln("a click on a link to another origin is refused as the user's");

    auto by_ui = expect_blocked("a load from the UI"sv, *view, [&] { view->load_from_browser_ui(other); });
    EXPECT_EQ(by_ui.url, other);
    EXPECT(by_ui.user_involvement == Web::HTML::UserNavigationInvolvement::BrowserUI);
    expect_url(*view, page);
    outln("a load from the UI to another origin is refused");

    auto redirected = expect_blocked("a redirect to another origin"sv, *view, [&] { view->load_from_browser_ui(server.url("127.0.0.1"sv, "/redirect-out"sv)); });
    EXPECT_EQ(redirected.url, other);
    expect_url(*view, page);
    expect_value(*view, "document.title"sv, "\"App\""sv);
    outln("a redirect to another origin is refused where it ends, and the page stays");

    view->load_from_browser_ui(server.url("127.0.0.1"sv, "/bounce"sv));
    expect_url(*view, server.url("127.0.0.1"sv, "/landed"sv));
    outln("redirects through another origin and back are allowed");

    load(*view, server.url("app.localhost"sv, "/other"sv));
    outln("a subdomain of a wildcard pattern is allowed");

    load(*view, URL::about_blank());
    outln("about:blank is allowed");
}

void evaluation_answers_with_json(Core::AnonymousBuffer const& theme, TestHttpServer const& server)
{
    auto view = WebView::HeadlessWebView::create(theme, { 800, 600 });
    wait_for("the initial about:blank to load"sv, [&] { return !view->is_loading(); });
    load(*view, server.url("127.0.0.1"sv, "/page"sv));

    expect_value(*view, "document.title"sv, "\"App\""sv);
    expect_value(*view, "({ title: document.title, links: document.links.length })"sv, "{\"title\":\"App\",\"links\":1}"sv);
    expect_value(*view, "Promise.resolve(41).then(n => n + 1)"sv, "42"sv);
    expect_value(*view, "new Promise(resolve => setTimeout(() => resolve('later'), 10))"sv, "\"later\""sv);
    outln("evaluation answers with what the script or its promise gives, as JSON");

    expect_error(*view, "throw new TypeError('nope')"sv, "TypeError: nope"sv);
    expect_error(*view, "Promise.reject(new RangeError('rejected'))"sv, "RangeError: rejected"sv);
    expect_error(*view, "missingVariable"sv, "ReferenceError"sv);
    expect_error(*view, "("sv, "SyntaxError"sv);
    expect_error(*view, "const loop = {}; loop.loop = loop; loop"sv, "cannot be serialized"sv);
    outln("evaluation reports exceptions, rejections and what JSON cannot hold");

    auto replaced = evaluate(*view, "new Promise(() => {})"sv, [&] { view->load_from_browser_ui(server.url("127.0.0.1"sv, "/other"sv)); });
    EXPECT_EQ(replaced.error_kind, WebView::ViewImplementation::EVALUATE_JAVASCRIPT_DOCUMENT_REPLACED);
    outln("an evaluation whose document goes away ends");
}

void init_scripts_and_messages(Core::AnonymousBuffer const& theme, TestHttpServer const& server)
{
    auto view = WebView::HeadlessWebView::create(theme, { 800, 600 });
    wait_for("the initial about:blank to load"sv, [&] { return !view->is_loading(); });
    auto local = server.origin("127.0.0.1"sv);
    view->set_app_settings({
        .allowed_origins = {},
        .init_scripts = { { .source = "window.injected = 'ran';"_string, .origins = { local } } },
        .messaging_origins = Vector { local },
    });

    load(*view, server.url("127.0.0.1"sv, "/init"sv));
    expect_title(*view, "ran,object"sv);
    load(*view, server.url("localhost"sv, "/init"sv));
    expect_title(*view, "missing,undefined"sv);
    outln("init scripts run before the page's own, in pages of their origins only, which alone get parasol");

    struct Message {
        URL::Origin origin;
        JsonValue data;
    };
    Vector<Message> messages;
    view->on_page_message = [&](URL::Origin const& origin, JsonValue const& data) { messages.append({ origin, data }); };
    load(*view, server.url("127.0.0.1"sv, "/message"sv));
    wait_for("the page's message"sv, [&] { return !messages.is_empty(); });
    EXPECT(messages.first().origin == server.url("127.0.0.1"sv, "/"sv).origin());
    EXPECT_EQ(messages.first().data.serialized(), "{\"clicked\":\"save\",\"n\":1}"sv);

    expect_value(*view, "try { const loop = {}; loop.loop = loop; parasol.postMessage(loop); } catch (error) { error.name }"sv, "\"TypeError\""sv);
    expect_value(*view, "try { parasol.postMessage('x'.repeat(2 * 1024 * 1024)); } catch (error) { error.name }"sv, "\"RangeError\""sv);
    outln("parasol.postMessage reaches the embedder as JSON, and refuses what JSON cannot hold or 1 MiB cannot");

    // Messaging stops at once; the object stays out of the next document.
    view->set_app_settings({ .allowed_origins = {}, .init_scripts = {}, .messaging_origins = {} });
    expect_value(*view, "typeof parasol"sv, "\"undefined\""sv);
    load(*view, server.url("127.0.0.1"sv, "/init"sv));
    expect_title(*view, "missing,undefined"sv);
    EXPECT_EQ(messages.size(), 1u);
    outln("messaging stops at once when the embedder turns it off");
    view->on_page_message = nullptr;
}

}

TEST_CASE(app_web_view)
{
    Test::HeadlessTestEnvironment environment { "TestAppWebView"sv, 180 };
    signal(SIGPIPE, SIG_IGN);

    auto app = TRY_OR_FAIL(environment.create_application<TestApplication>());

    auto theme_path = LexicalPath::join(WebView::s_ladybird_resource_root, "themes"sv, "Default.ini"sv);
    auto theme = TRY_OR_FAIL(Gfx::load_system_theme(theme_path.string()));

    TestHttpServer server;
    allowlist_keeps_the_view_to_its_origins(theme, server);
    evaluation_answers_with_json(theme, server);
    init_scripts_and_messages(theme, server);
}
