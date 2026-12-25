/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "HeadlessTest.h"
#include "PageServer.h"
#include <AK/LexicalPath.h>
#include <LibCore/AnonymousBuffer.h>
#include <LibCore/EventLoop.h>
#include <LibCore/Timer.h>
#include <LibGfx/SystemTheme.h>
#include <LibTest/TestCase.h>
#include <LibWebView/CanonicalNavigation.h>
#include <LibWebView/CanonicalTraversable.h>
#include <LibWebView/HeadlessWebView.h>
#include <LibWebView/Utilities.h>

namespace {

class TestFixture {
public:
    explicit TestFixture(StringView name)
        : m_environment(name)
        , m_application(MUST(m_environment.create_application()))
        , m_theme(MUST(Gfx::load_system_theme(LexicalPath::join(WebView::s_ladybird_resource_root, "themes"sv, "Default.ini"sv).string())))
    {
    }

    NonnullOwnPtr<WebView::HeadlessWebView> create_view() const { return WebView::HeadlessWebView::create(m_theme, { 800, 600 }); }
    Test::HeadlessApplication& application() { return *m_application; }

private:
    Test::HeadlessTestEnvironment m_environment;
    NonnullOwnPtr<Test::HeadlessApplication> m_application;
    Core::AnonymousBuffer m_theme;
};

void spin_until(StringView what, Function<bool()> condition)
{
    if (!Test::spin_until(move(condition), AK::Duration::from_seconds(30))) {
        warnln("FAIL: {} did not happen within 30 seconds", what);
        VERIFY_NOT_REACHED();
    }
}

void load_page(WebView::HeadlessWebView& view, URL::URL const& url)
{
    IGNORE_USE_IN_ESCAPING_LAMBDA bool loaded = false;
    view.on_load_finish = [&](URL::URL const& loaded_url) { loaded |= loaded_url == url; };
    view.load_from_browser_ui(url);
    spin_until("the page load"sv, [&] { return loaded; });
    view.on_load_finish = nullptr;
}

void open_and_close_page(TestFixture const& fixture, URL::URL const& url, Function<bool()> may_close = [] { return true; })
{
    auto view = fixture.create_view();
    load_page(*view, url);
    spin_until("what the page does before it closes"sv, move(may_close));
    IGNORE_USE_IN_ESCAPING_LAMBDA bool closed = false;
    view->on_close = [&] { closed = true; };
    view->prepare_for_close_without_prompting()();
    spin_until("the close"sv, [&] { return closed; });
}

// A page that sends a beacon as it goes, which the server holds back and then redirects. It is for the page's process to
// follow that.
struct BeaconServer {
    URL::URL page() const { return server.url("127.0.0.1"sv, "/page"sv); }

    Vector<ByteString> requests;
    Test::PageServer server { [this](StringView path) {
        requests.append(path);
        if (path == "/moved"sv)
            return Test::PageResponse { .status = "307 Temporary Redirect"sv, .headers = "Location: /destination\r\n"sv, .hold = true };
        return Test::PageResponse { .body = "<!DOCTYPE html><script>onpagehide = () => navigator.sendBeacon('/moved', 'last')</script>"sv };
    } };
};

// Pages of a worker that sends such a request as soon as it runs, which is on its way as the page closes.
struct WorkerServer {
    static constexpr auto page_of_dedicated_worker = "/dedicated"sv;
    static constexpr auto page_of_shared_worker = "/shared"sv;

    Vector<ByteString> requests;
    Test::PageServer server { [this](StringView path) {
        requests.append(path);
        if (path == page_of_dedicated_worker)
            return Test::PageResponse { .body = "<!DOCTYPE html><script>new Worker('/worker.js#dedicated')</script>"sv };
        if (path == page_of_shared_worker)
            return Test::PageResponse { .body = "<!DOCTYPE html><script>new SharedWorker('/worker.js#shared')</script>"sv };
        if (path == "/worker.js"sv)
            return Test::PageResponse { .content_type = "text/javascript"sv, .body = "fetch('/moved-' + location.hash.slice(1), { method: 'POST', keepalive: true, body: 'last' })"sv };
        if (path == "/moved-dedicated"sv)
            return Test::PageResponse { .status = "307 Temporary Redirect"sv, .headers = "Location: /destination-dedicated\r\n"sv, .hold = true };
        if (path == "/moved-shared"sv)
            return Test::PageResponse { .status = "307 Temporary Redirect"sv, .headers = "Location: /destination-shared\r\n"sv, .hold = true };
        return Test::PageResponse {};
    } };

    bool were_requested(StringView path, StringView other_path) const { return requests.contains_slow(path) && requests.contains_slow(other_path); }
};

size_t number_of(Vector<ByteString> const& paths, StringView wanted)
{
    size_t count = 0;
    for (auto const& path : paths)
        count += path == wanted;
    return count;
}

enum class NavigatesBy : u8 {
    BrowserUI,
    Script,
};

enum class ClosesBy : u8 {
    BrowserUI,
    Script,
};

}

// A UI in another process keeps the view until it hears that the tab closed, and so do these tests.
TEST_CASE(closed_tab_ends_its_navigation)
{
    TestFixture fixture { "TestClosedTabNavigation"sv };
    IGNORE_USE_IN_ESCAPING_LAMBDA size_t held_requests = 0;
    Test::PageServer server { [&](StringView path) {
        if (path == "/held"sv)
            ++held_requests;
        return Test::PageResponse { .body = "<!DOCTYPE html>"sv, .hold = path == "/held"sv };
    } };
    auto page_url = server.url("127.0.0.1"sv, "/page"sv);

    auto expect_close_to_end_the_navigation = [&](StringView host, NavigatesBy navigates_by, ClosesBy closes_by) {
        auto view = fixture.create_view();
        load_page(*view, page_url);
        IGNORE_USE_IN_ESCAPING_LAMBDA bool closed = false;
        view->on_close = [&] { closed = true; };

        auto held_requests_before = held_requests;
        auto held_url = server.url(host, "/held"sv);
        if (navigates_by == NavigatesBy::BrowserUI)
            view->load_from_browser_ui(held_url);
        else
            view->run_javascript(MUST(String::formatted("location.href = '{}'", held_url)));
        spin_until("the navigation's request"sv, [&] { return held_requests > held_requests_before; });
        EXPECT(view->traversable().has_uncommitted_navigation());

        if (closes_by == ClosesBy::BrowserUI)
            view->prepare_for_close_without_prompting()();
        else
            view->run_javascript("window.close()"_string);
        spin_until("the close"sv, [&] { return closed; });

        EXPECT(!view->traversable().has_uncommitted_navigation());
        spin_until("the request's cancellation"sv, [&] { return server.held_requests_were_cancelled(); });
        EXPECT_EQ(view->traversable().active_document().creation_url(), page_url);
    };
    auto expect_every_close_to_end_the_navigation = [&] {
        for (auto host : { "127.0.0.1"sv, "localhost"sv }) {
            for (auto navigates_by : { NavigatesBy::BrowserUI, NavigatesBy::Script }) {
                for (auto closes_by : { ClosesBy::BrowserUI, ClosesBy::Script })
                    expect_close_to_end_the_navigation(host, navigates_by, closes_by);
            }
        }
    };

    // The page's process ends with the tab.
    expect_every_close_to_end_the_navigation();

    // The process goes on for another tab of the site.
    auto other_view = fixture.create_view();
    load_page(*other_view, page_url);
    expect_every_close_to_end_the_navigation();
}

// A reload is a session history step, and so is the close, which is queued after it.
TEST_CASE(closed_tab_ends_its_reload)
{
    TestFixture fixture { "TestClosedTabReload"sv };
    IGNORE_USE_IN_ESCAPING_LAMBDA Vector<ByteString> requests;
    Test::PageServer server { [&](StringView path) {
        requests.append(path);
        return Test::PageResponse {
            .body = "<!DOCTYPE html><script>onpagehide = () => navigator.sendBeacon('/gone')</script>"sv,
            .hold = path == "/page"sv && number_of(requests, path) > 1,
        };
    } };
    auto page_url = server.url("127.0.0.1"sv, "/page"sv);

    for (auto reloads : { 1, 2 }) {
        for (auto reloads_by : { NavigatesBy::BrowserUI, NavigatesBy::Script }) {
            for (auto closes_by : { ClosesBy::BrowserUI, ClosesBy::Script }) {
                requests.clear();
                auto view = fixture.create_view();
                load_page(*view, page_url);
                IGNORE_USE_IN_ESCAPING_LAMBDA bool closed = false;
                view->on_close = [&] { closed = true; };

                for (int i = 0; i < reloads; ++i) {
                    if (reloads_by == NavigatesBy::BrowserUI)
                        view->reload();
                    else
                        view->run_javascript("location.reload()"_string);
                }
                spin_until("the reload's request"sv, [&] { return number_of(requests, "/page"sv) > 1; });

                if (closes_by == ClosesBy::BrowserUI)
                    view->prepare_for_close_without_prompting()();
                else
                    view->run_javascript("window.close()"_string);
                spin_until("the close"sv, [&] { return closed; });
                spin_until("the page's pagehide event"sv, [&] { return number_of(requests, "/gone"sv) > 0; });
                spin_until("the request's cancellation"sv, [&] { return server.held_requests_were_cancelled(); });
                // The reload after the one that was ended never starts.
                EXPECT_EQ(number_of(requests, "/page"sv), 2u);
            }
        }
    }
}

TEST_CASE(closed_tab_sends_its_last_requests)
{
    TestFixture fixture { "TestClosedTabLastRequests"sv };
    BeaconServer beacons;
    open_and_close_page(fixture, beacons.page());
    spin_until("the beacon"sv, [&] { return beacons.requests.contains_slow("/moved"sv); });
    // NB: A process that had nothing left to send would be ended by now.
    (void)Test::spin_until([] { return false; }, AK::Duration::from_milliseconds(5500));
    EXPECT(!beacons.server.held_requests_were_cancelled());
    beacons.server.send_held_responses();
    spin_until("the redirected beacon"sv, [&] { return beacons.requests.contains_slow("/destination"sv); });
}

TEST_CASE(quitting_browser_sends_last_requests_of_closed_tabs)
{
    TestFixture fixture { "TestClosedTabQuit"sv };
    BeaconServer beacons;
    open_and_close_page(fixture, beacons.page());
    auto answer = Core::Timer::create_single_shot(AK::Duration::from_milliseconds(500), [&] { beacons.server.send_held_responses(); });
    answer->start();
    fixture.application().quit_after_last_requests();
    EXPECT(!Core::EventLoop::current().was_exit_requested());
    EXPECT_EQ(Core::EventLoop::current().exec(), 0);
    EXPECT(beacons.requests.contains_slow("/destination"sv));
}

TEST_CASE(closed_tab_sends_the_last_requests_of_its_workers)
{
    TestFixture fixture { "TestClosedTabWorkers"sv };
    WorkerServer workers;
    // NB: Two hosts, so that neither process has another page to stay for.
    open_and_close_page(fixture, workers.server.url("127.0.0.1"sv, WorkerServer::page_of_dedicated_worker), [&] { return workers.requests.contains_slow("/moved-dedicated"sv); });
    open_and_close_page(fixture, workers.server.url("localhost"sv, WorkerServer::page_of_shared_worker), [&] { return workers.requests.contains_slow("/moved-shared"sv); });
    // NB: A process that had nothing left to send would be ended by now.
    (void)Test::spin_until([] { return false; }, AK::Duration::from_milliseconds(5500));
    EXPECT(!workers.server.held_requests_were_cancelled());
    workers.server.send_held_responses();
    spin_until("the redirected requests"sv, [&] { return workers.were_requested("/destination-dedicated"sv, "/destination-shared"sv); });
}
