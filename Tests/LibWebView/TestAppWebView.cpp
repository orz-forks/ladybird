/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "HeadlessTest.h"
#include "PageServer.h"
#include <AK/ByteString.h>
#include <AK/JsonValue.h>
#include <AK/LexicalPath.h>
#include <LibCore/EventLoop.h>
#include <LibCore/TCPServer.h>
#include <LibCore/Timer.h>
#include <LibGfx/SystemTheme.h>
#include <LibTest/TestCase.h>
#include <LibURL/Origin.h>
#include <LibWebCommon/AppSettings.h>
#include <LibWebCommon/Page/InputEvent.h>
#include <LibWebView/CanonicalTraversable.h>
#include <LibWebView/HeadlessWebView.h>
#include <LibWebView/Utilities.h>
#include <signal.h>

namespace {

// Serves a few pages, which 127.0.0.1, localhost and app.localhost all reach: three origins of one server.
class TestServer {
public:
    URL::URL url(StringView host, StringView path) const { return m_server.url(host, path); }

    u16 port() const { return *url("127.0.0.1"sv, "/"sv).port(); }

    // Where no server listens. Unlike port 1, fetch lets requests to the port through.
    URL::URL url_of_closed_port(StringView host) const
    {
        return URL::Parser::basic_parse(ByteString::formatted("http://{}:{}/", host, m_closed_port)).release_value();
    }

    Web::OriginPattern origin(StringView host) const
    {
        return Web::OriginPattern::parse(ByteString::formatted("http://{}:{}", host, port())).release_value();
    }

    bool moves_out { false };

private:
    Test::PageResponse respond(StringView path)
    {
        if (path == "/page"sv) {
            // A link over the whole viewport, to another origin.
            m_response_text = ByteString::formatted("<!DOCTYPE html><title>App</title><a href=\"http://localhost:{}/other\" "
                                                    "style=\"position:fixed;left:0;top:0;width:800px;height:600px\">Out</a>",
                port());
            return { .body = m_response_text };
        }
        if (path == "/other"sv)
            return { .body = "<!DOCTYPE html><title>Other</title>"sv };
        if (path == "/landed"sv)
            return { .body = "<!DOCTYPE html><title>Landed</title>"sv };
        if (path == "/init"sv)
            return { .body = "<!DOCTYPE html><title>Waiting</title><script>document.title = (window.injected || 'missing') + ',' + typeof parasol;</script>"sv };
        if (path == "/message"sv)
            return { .body = "<!DOCTYPE html><title>Message</title><script>parasol.postMessage({ clicked: 'save', n: 1 });</script>"sv };

        if (path == "/redirect-out"sv)
            return redirect("localhost"sv, "/other"sv);
        if (path == "/redirect-to-mail"sv)
            return { .status = "302 Found"sv, .headers = "Location: mailto:someone@example.org\r\n"sv };
        // No server listens where this redirect ends.
        if (path == "/redirect-to-nowhere"sv)
            return { .status = "302 Found"sv, .headers = "Location: http://localhost:1/\r\n"sv };
        if (path == "/redirect-to-closed-port"sv) {
            m_response_text = ByteString::formatted("Location: {}\r\n", url_of_closed_port("localhost"sv));
            return { .status = "302 Found"sv, .headers = m_response_text };
        }
        if (path == "/frame-of-closed-port"sv) {
            m_response_text = ByteString::formatted("<!DOCTYPE html><title>Frame</title><iframe src=\"{}\"></iframe>", url_of_closed_port("localhost"sv));
            return { .body = m_response_text };
        }
        // What comes of these depends on the start of their bodies, which cannot be decoded.
        if (path == "/broken-error"sv)
            return { .status = "503 Service Unavailable"sv, .headers = "Content-Encoding: gzip\r\n"sv, .body = "not gzip"sv };
        if (path == "/broken-without-a-type"sv)
            return { .content_type = ""sv, .headers = "Content-Encoding: gzip\r\n"sv, .body = "not gzip"sv };
        if (path == "/register-worker"sv) {
            return { .body = "<!DOCTYPE html><title>Registering</title><script>navigator.serviceWorker.register('/worker.js')"
                             ".then(() => navigator.serviceWorker.ready).then(() => { document.title = 'Registered'; });</script>"sv };
        }
        if (path == "/worker.js"sv) {
            m_response_text = ByteString::formatted("addEventListener('fetch', event => {{ switch (new URL(event.request.url).pathname) {{"
                                                    "case '/worker-fetches': event.respondWith(fetch('{}', {{ mode: 'no-cors' }})); break;"
                                                    "case '/worker-fails': event.respondWith(Response.error()); break;"
                                                    "case '/worker-answers': event.respondWith(new Response('<title>Worker</title>', {{ headers: {{ 'Content-Type': 'text/html' }} }})); break;"
                                                    "}} }});",
                url_of_closed_port("127.0.0.1"sv));
            return { .content_type = "text/javascript"sv, .body = m_response_text };
        }
        // A page that moves to another origin once moves_out is set.
        if (path == "/moving"sv)
            return moves_out ? redirect("localhost"sv, "/other"sv) : Test::PageResponse { .body = "<!DOCTYPE html><title>Moving</title>"sv };
        if (path == "/held"sv)
            return { .body = "<!DOCTYPE html><title>Held</title>"sv, .hold = true };
        // Out to another origin and back, as single sign-on goes.
        if (path == "/bounce"sv)
            return redirect("localhost"sv, "/bounce-back"sv);
        if (path == "/bounce-back"sv)
            return redirect("127.0.0.1"sv, "/landed"sv);
        if (path == "/redirect-to-sign-in"sv)
            return redirect("localhost"sv, "/sign-in"sv);
        if (path == "/sign-in"sv)
            return { .status = "401 Unauthorized"sv, .headers = "WWW-Authenticate: Basic realm=\"test\"\r\n"sv };

        return { .status = "404 Not Found"sv };
    }

    Test::PageResponse redirect(StringView host, StringView path)
    {
        m_response_text = ByteString::formatted("Location: {}\r\n", url(host, path));
        return { .status = "302 Found"sv, .headers = m_response_text };
    }

    static u16 port_without_a_server()
    {
        auto server = MUST(Core::TCPServer::try_create());
        MUST(server->listen(IPv4Address { 127, 0, 0, 1 }, 0));
        return *server->local_port();
    }

    u16 m_closed_port { port_without_a_server() };
    // What a response made from the port holds until it is sent.
    ByteString m_response_text;
    Test::PageServer m_server { [this](StringView path) { return respond(path); } };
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

struct LoadFailure {
    URL::URL url;
    Requests::NetworkError error;
};

// Runs code that starts a load, and returns the failures that the view told of before the load finished.
template<typename Navigate>
Vector<LoadFailure> failures_of(StringView what, WebView::ViewImplementation& view, Navigate navigate)
{
    Vector<LoadFailure> failures;
    bool finished = false;
    view.on_load_failure = [&](URL::URL const& url, Requests::NetworkError error) {
        EXPECT(!finished);
        failures.append({ url, error });
    };
    view.on_load_finish = [&](URL::URL const&) { finished = true; };
    navigate();
    wait_for(ByteString::formatted("{} to finish", what), [&] { return finished && !view.is_loading(); });
    view.on_load_finish = nullptr;
    view.on_load_failure = nullptr;
    return failures;
}

void expect_no_failure(WebView::ViewImplementation& view, URL::URL const& url)
{
    auto what = url.serialize();
    auto failures = failures_of(what, view, [&] { view.load_from_browser_ui(url); });
    if (!failures.is_empty()) {
        warnln("FAIL: {} told of {} at {}", url, Requests::network_error_to_string(failures[0].error), failures[0].url);
        VERIFY_NOT_REACHED();
    }
}

void expect_failure(Vector<LoadFailure> const& failures, URL::URL const& url, Requests::NetworkError error)
{
    if (failures.size() != 1 || failures[0].url != url || failures[0].error != error) {
        warnln("FAIL: the view told of {} failures, not of one at {}: {}", failures.size(), url, Requests::network_error_to_string(error));
        for (auto const& failure : failures)
            warnln("    {}: {}", failure.url, Requests::network_error_to_string(failure.error));
        VERIFY_NOT_REACHED();
    }
}

struct Evaluation {
    Optional<JsonValue> value;
    Optional<String> error;
    u8 error_kind { 0 };
};

Evaluation evaluate(WebView::ViewImplementation& view, StringView source, Function<void()> meanwhile = nullptr, Optional<Vector<Web::OriginPattern>> origins = {})
{
    static u64 next_request_id = 1;
    auto request_id = next_request_id++;
    Optional<Evaluation> evaluation;
    view.on_evaluate_javascript_result = [&](u64 id, Optional<JsonValue> const& value, Optional<String> const& error, u8 error_kind) {
        if (id == request_id)
            evaluation = Evaluation { value, error, error_kind };
    };
    view.evaluate_javascript(request_id, MUST(String::from_utf8(source)), move(origins));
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

void allowlist_keeps_the_view_to_its_origins(Core::AnonymousBuffer const& theme, TestServer const& server)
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

    bool asked_for_credentials = false;
    auto on_request_authentication = move(view->on_request_authentication);
    view->on_request_authentication = [&](auto, auto const&, auto) { asked_for_credentials = true; };
    auto sign_in = expect_blocked("a redirect to another origin's sign-in"sv, *view, [&] { view->load_from_browser_ui(server.url("127.0.0.1"sv, "/redirect-to-sign-in"sv)); });
    view->on_request_authentication = move(on_request_authentication);
    EXPECT_EQ(sign_in.url, server.url("localhost"sv, "/sign-in"sv));
    EXPECT(!asked_for_credentials);
    expect_url(*view, page);
    outln("a redirect to another origin is refused without asking for credentials there");

    view->load_from_browser_ui(server.url("127.0.0.1"sv, "/bounce"sv));
    expect_url(*view, server.url("127.0.0.1"sv, "/landed"sv));
    outln("redirects through another origin and back are allowed");

    auto to_mail = expect_blocked("a redirect to mailto:"sv, *view, [&] { view->load_from_browser_ui(server.url("127.0.0.1"sv, "/redirect-to-mail"sv)); });
    EXPECT_EQ(to_mail.url.serialize(), "mailto:someone@example.org"sv);
    expect_url(*view, server.url("127.0.0.1"sv, "/landed"sv));
    outln("a redirect to another application's scheme is refused");

    auto to_nowhere = expect_blocked("a redirect to another origin without a server"sv, *view, [&] { view->load_from_browser_ui(server.url("127.0.0.1"sv, "/redirect-to-nowhere"sv)); });
    EXPECT_EQ(to_nowhere.url.serialize(), "http://localhost:1/"sv);
    expect_url(*view, server.url("127.0.0.1"sv, "/landed"sv));
    outln("a redirect to another origin that does not answer is refused, and no error page takes the page's place");

    load(*view, server.url("app.localhost"sv, "/other"sv));
    outln("a subdomain of a wildcard pattern is allowed");

    load(*view, URL::about_blank());
    outln("about:blank is allowed");
}

void expect_the_page_stayed(WebView::ViewImplementation& view, URL::URL const& url, StringView title)
{
    expect_url(view, url);
    expect_value(view, "document.title"sv, ByteString::formatted("\"{}\"", title));
    // The step it is at is still its own: another traversal starts from there.
    EXPECT_EQ(view.traversable().session_history().current_entry().url, url);
}

void run(WebView::ViewImplementation& view, StringView source)
{
    view.run_javascript(MUST(String::from_utf8(source)));
}

void allowlist_holds_in_the_session_history(Core::AnonymousBuffer const& theme, TestServer& server)
{
    auto view = WebView::HeadlessWebView::create(theme, { 800, 600 });
    wait_for("the initial about:blank to load"sv, [&] { return !view->is_loading(); });

    // An entry made before the view had an allowlist, whose document is loaded again or still there.
    auto page = server.url("127.0.0.1"sv, "/page"sv);
    auto landed = server.url("127.0.0.1"sv, "/landed"sv);
    auto other = server.url("localhost"sv, "/other"sv);
    load(*view, other);
    load(*view, page);
    view->set_app_settings({ .allowed_origins = Vector { server.origin("127.0.0.1"sv) }, .init_scripts = {}, .messaging_origins = {} });
    auto back = expect_blocked("a traversal to an entry of another origin"sv, *view, [&] { view->traverse_the_history_by_delta(-1); });
    EXPECT_EQ(back.url, other);
    EXPECT(back.user_involvement == Web::HTML::UserNavigationInvolvement::BrowserUI);
    expect_the_page_stayed(*view, page, "App"sv);
    auto back_by_script = expect_blocked("a script's traversal to an entry of another origin"sv, *view, [&] { run(*view, "history.back()"sv); });
    EXPECT_EQ(back_by_script.url, other);
    EXPECT(back_by_script.user_involvement == Web::HTML::UserNavigationInvolvement::None);
    expect_the_page_stayed(*view, page, "App"sv);
    outln("a traversal to an entry of another origin is refused, and the page stays");

    // pushState() gives the page the address of a redirect without a request for it.
    auto redirect_out = server.url("127.0.0.1"sv, "/redirect-out"sv);
    auto by_script = expect_blocked("a script's reload that redirects to another origin"sv, *view, [&] {
        run(*view, "history.pushState({}, '', '/redirect-out'); location.reload()"sv);
    });
    EXPECT_EQ(by_script.url, other);
    EXPECT(by_script.user_involvement == Web::HTML::UserNavigationInvolvement::None);
    expect_the_page_stayed(*view, redirect_out, "App"sv);
    auto by_ui = expect_blocked("a reload that redirects to another origin"sv, *view, [&] { view->reload(); });
    EXPECT_EQ(by_ui.url, other);
    EXPECT(by_ui.user_involvement == Web::HTML::UserNavigationInvolvement::BrowserUI);
    expect_the_page_stayed(*view, redirect_out, "App"sv);
    auto by_navigation_api = expect_blocked("a reload by the navigation API"sv, *view, [&] { run(*view, "navigation.reload()"sv); });
    EXPECT_EQ(by_navigation_api.url, other);
    expect_the_page_stayed(*view, redirect_out, "App"sv);
    outln("a reload that redirects to another origin is refused, and the page stays");

    auto to_mail = expect_blocked("a reload that redirects to mailto:"sv, *view, [&] {
        run(*view, "history.replaceState({}, '', '/redirect-to-mail'); location.reload()"sv);
    });
    EXPECT_EQ(to_mail.url.serialize(), "mailto:someone@example.org"sv);
    expect_the_page_stayed(*view, server.url("127.0.0.1"sv, "/redirect-to-mail"sv), "App"sv);
    run(*view, "history.replaceState({}, '', '/redirect-out')"sv);
    wait_for("the page to have its address back"sv, [&] { return view->url() == redirect_out; });
    outln("a reload that redirects to another application's scheme is refused");

    // The entry's document is loaded again when the view goes back to it, as the ones after it are.
    load(*view, landed);
    auto traversed = expect_blocked("a traversal that redirects to another origin"sv, *view, [&] { view->traverse_the_history_by_delta(-1); });
    EXPECT_EQ(traversed.url, other);
    expect_the_page_stayed(*view, landed, "Landed"sv);
    auto traversed_by_navigation_api = expect_blocked("a traversal by the navigation API"sv, *view, [&] { run(*view, "navigation.back()"sv); });
    EXPECT_EQ(traversed_by_navigation_api.url, other);
    expect_the_page_stayed(*view, landed, "Landed"sv);
    view->traverse_the_history_by_delta(-2);
    wait_for("the entry before the refused one"sv, [&] { return view->url() == page && !view->is_loading(); });
    outln("a traversal that redirects to another origin is refused, and the ones around it go on");

    // An address that was a page when the view first went there.
    auto moving = server.url("127.0.0.1"sv, "/moving"sv);
    load(*view, moving);
    server.moves_out = true;
    auto moved = expect_blocked("a reload of a page that moved out"sv, *view, [&] { run(*view, "location.reload()"sv); });
    server.moves_out = false;
    EXPECT_EQ(moved.url, other);
    expect_the_page_stayed(*view, moving, "Moving"sv);
    view->reload();
    expect_the_page_stayed(*view, moving, "Moving"sv);
    outln("a page that moved to another origin stays when it is reloaded, until it is back");

    // Frames may go anywhere, also when they are loaded again.
    auto frame = ByteString::formatted("new Promise(resolve => {{ const frame = document.createElement('iframe'); let loads = 0;"
                                       "frame.onload = () => {{ if (++loads === 1) frame.contentWindow.location.replace('/redirect-out'); else resolve(frame.contentWindow.length); }};"
                                       "frame.src = '/landed'; document.body.append(frame); }})");
    expect_value(*view, frame, "0"sv);
    outln("a frame that redirects to another origin loads");
}

void evaluation_answers_with_json(Core::AnonymousBuffer const& theme, TestServer const& server)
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

void evaluation_keeps_to_the_origins_asked_for(Core::AnonymousBuffer const& theme, TestServer const& server)
{
    auto view = WebView::HeadlessWebView::create(theme, { 800, 600 });
    wait_for("the initial about:blank to load"sv, [&] { return !view->is_loading(); });
    auto title_in = [&](StringView host) {
        return evaluate(*view, "document.title"sv, nullptr, Vector { server.origin(host) });
    };
    auto expect_not_run = [](Evaluation const& evaluation) {
        EXPECT_EQ(evaluation.error_kind, WebView::ViewImplementation::EVALUATE_JAVASCRIPT_DOCUMENT_REPLACED);
        EXPECT(!evaluation.value.has_value());
    };
    auto expect_title_is = [](Evaluation const& evaluation, StringView json) {
        EXPECT_EQ(evaluation.error_kind, WebView::ViewImplementation::EVALUATE_JAVASCRIPT_SUCCEEDED);
        EXPECT(evaluation.value.has_value() && evaluation.value->serialized() == json);
    };
    expect_not_run(title_in("127.0.0.1"sv));

    load(*view, server.url("localhost"sv, "/other"sv));
    expect_not_run(title_in("127.0.0.1"sv));
    expect_title_is(title_in("localhost"sv), "\"Other\""sv);
    outln("a script for some origins runs in no document of another one");

    // The view shows the address of the page it goes to, and still the page it leaves.
    auto held = server.url("127.0.0.1"sv, "/held"sv);
    view->load_from_browser_ui(held);
    EXPECT_EQ(view->displayed_url(), held);
    expect_not_run(title_in("127.0.0.1"sv));
    expect_title_is(title_in("localhost"sv), "\"Other\""sv);
    view->stop_loading();
    outln("nor while a page of those origins is on its way");

    load(*view, server.url("127.0.0.1"sv, "/page"sv));
    expect_title_is(title_in("127.0.0.1"sv), "\"App\""sv);
    load(*view, URL::about_blank());
    expect_not_run(title_in("127.0.0.1"sv));
    outln("nor in about:blank, which has the origin of whoever opened it");
}

void init_scripts_and_messages(Core::AnonymousBuffer const& theme, TestServer const& server)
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

void load_failures_are_told(Core::AnonymousBuffer const& theme, TestServer const& server)
{
    auto view = WebView::HeadlessWebView::create(theme, { 800, 600 });
    wait_for("the initial about:blank to load"sv, [&] { return !view->is_loading(); });
    auto page = server.url("127.0.0.1"sv, "/page"sv);
    auto closed = server.url_of_closed_port("localhost"sv);

    auto redirected = failures_of("a redirect to a closed port"sv, *view, [&] { view->load_from_browser_ui(server.url("127.0.0.1"sv, "/redirect-to-closed-port"sv)); });
    expect_failure(redirected, closed, Requests::NetworkError::UnableToConnect);
    expect_url(*view, closed);
    auto reloaded = failures_of("a reload of a closed port"sv, *view, [&] { view->reload(); });
    expect_failure(reloaded, closed, Requests::NetworkError::UnableToConnect);
    expect_no_failure(*view, page);
    auto traversed = failures_of("a traversal to a closed port"sv, *view, [&] { view->traverse_the_history_by_delta(-1); });
    expect_failure(traversed, closed, Requests::NetworkError::UnableToConnect);
    outln("a load, a reload and a traversal that the network fails are told, where their redirects had led");

    // An empty response of an HTTP error, a port that fetch blocks, and a frame.
    expect_no_failure(*view, server.url("127.0.0.1"sv, "/missing"sv));
    expect_no_failure(*view, server.url("127.0.0.1"sv, "/redirect-to-nowhere"sv));
    expect_no_failure(*view, server.url("127.0.0.1"sv, "/frame-of-closed-port"sv));
    expect_value(*view, "window.length"sv, "1"sv);
    expect_no_failure(*view, page);
    outln("an error page that the network has no part in is not told, nor one in a frame");

    for (auto path : { "/broken-error"sv, "/broken-without-a-type"sv }) {
        auto url = server.url("127.0.0.1"sv, path);
        expect_failure(failures_of(path, *view, [&] { view->load_from_browser_ui(url); }), url, Requests::NetworkError::Unknown);
        expect_url(*view, url);
        expect_value(*view, "document.body.textContent.includes('network error')"sv, "true"sv);
    }
    expect_no_failure(*view, page);
    outln("a response that breaks off before it says what it is ends as one that never came");

    bool failed = false;
    view->on_load_failure = [&](auto const&, auto) { failed = true; };
    view->set_app_settings({ .allowed_origins = Vector { server.origin("127.0.0.1"sv) }, .init_scripts = {}, .messaging_origins = {} });
    auto blocked = expect_blocked("a redirect to a closed port of another origin"sv, *view, [&] { view->load_from_browser_ui(server.url("127.0.0.1"sv, "/redirect-to-closed-port"sv)); });
    EXPECT_EQ(blocked.url, closed);
    expect_url(*view, page);
    EXPECT(!failed);
    view->set_app_settings({ .allowed_origins = {}, .init_scripts = {}, .messaging_origins = {} });
    outln("a navigation that the view refuses is not told as a failure");

    auto other = server.url("localhost"sv, "/other"sv);
    view->on_load_failure = [&](auto const&, auto) { view->load_from_browser_ui(other); };
    view->load_from_browser_ui(closed);
    wait_for("the load that the failure starts"sv, [&] { return view->url() == other && !view->is_loading(); });
    expect_title(*view, "Other"sv);
    view->on_load_failure = nullptr;
    outln("the embedder may load another page instead");

    // The worker answers for its origin from here on.
    load(*view, server.url("127.0.0.1"sv, "/register-worker"sv));
    expect_title(*view, "Registered"sv);
    expect_no_failure(*view, server.url("127.0.0.1"sv, "/worker-answers"sv));
    expect_title(*view, "Worker"sv);
    for (auto path : { "/worker-fetches"sv, "/worker-fails"sv }) {
        auto url = server.url("127.0.0.1"sv, path);
        expect_failure(failures_of(path, *view, [&] { view->load_from_browser_ui(url); }), url, Requests::NetworkError::Unknown);
    }
    outln("a service worker's failure is told without its error");
}

}

TEST_CASE(app_web_view)
{
    Test::HeadlessTestEnvironment environment { "TestAppWebView"sv, 180 };
    signal(SIGPIPE, SIG_IGN);

    auto app = TRY_OR_FAIL(environment.create_application());

    auto theme_path = LexicalPath::join(WebView::s_ladybird_resource_root, "themes"sv, "Default.ini"sv);
    auto theme = TRY_OR_FAIL(Gfx::load_system_theme(theme_path.string()));

    TestServer server;
    allowlist_keeps_the_view_to_its_origins(theme, server);
    allowlist_holds_in_the_session_history(theme, server);
    evaluation_answers_with_json(theme, server);
    evaluation_keeps_to_the_origins_asked_for(theme, server);
    init_scripts_and_messages(theme, server);
    load_failures_are_told(theme, server);
}
