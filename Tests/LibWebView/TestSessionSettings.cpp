/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "HeadlessTest.h"
#include "PageServer.h"
#include <AK/HashMap.h>
#include <AK/String.h>
#include <AK/Utf16String.h>
#include <AK/Vector.h>
#include <LibCore/File.h>
#include <LibFetch/Loader/LoaderConfig.h>
#include <LibTest/TestCase.h>
#include <LibWebView/BrowsingSession.h>
#include <LibWebView/HeadlessWebView.h>
#include <LibWebView/SessionSettings.h>
#include <LibWebView/Settings.h>
#include <LibWebView/WebContentClient.h>
#include <LibWebView/WebContentPage.h>

// What sessions use that have a proxy socket is in TestProxySocket.cpp.

namespace {

// The title of this page says what the page, its worker and its service worker think where the user is, over and over.
// The service worker has a process of its own.
constexpr auto describing_page = R"html(<!DOCTYPE html>
<title></title>
<script src="/describe.js"></script>
<script>
    let worker = "";
    let serviceWorker = "";
    new Worker("/worker.js").onmessage = event => (worker = event.data);
    navigator.serviceWorker.onmessage = event => (serviceWorker = event.data);
    navigator.serviceWorker.register("/service-worker.js");
    navigator.serviceWorker.ready.then(registration => {
        setInterval(() => {
            registration.active.postMessage(null);
            if (worker && serviceWorker)
                document.title = [describe(), worker, serviceWorker].join(" | ");
        }, 50);
    });
</script>
)html"sv;

constexpr auto describe_script = R"js(
    function describe() {
        const timeZone = new Intl.DateTimeFormat().resolvedOptions().timeZone;
        return `${navigator.languages} ${timeZone} ${new Date(0).getTimezoneOffset()}`;
    }
)js"sv;

Test::PageResponse respond_with_page(StringView path)
{
    if (path == "/describe.js"sv)
        return { .content_type = "text/javascript"sv, .body = describe_script };
    if (path == "/worker.js"sv)
        return { .content_type = "text/javascript"sv, .body = "importScripts('/describe.js'); setInterval(() => postMessage(describe()), 50);"sv };
    if (path == "/service-worker.js"sv)
        return { .content_type = "text/javascript"sv, .body = "importScripts('/describe.js'); onmessage = event => event.source.postMessage(describe());"sv };
    return { .body = describing_page };
}

// A view with that page, and every title that it had.
struct DescribingView {
    AK_MAKE_NONCOPYABLE(DescribingView);
    AK_MAKE_NONMOVABLE(DescribingView);

public:
    DescribingView(WebView::BrowsingSession& session, URL::URL const& url)
        : view(Test::create_view_in_session(session))
    {
        view->on_title_change = [this](Utf16String const& title) {
            if (!title.is_empty())
                titles.append(title);
        };
        view->load_from_browser_ui(url);
        EXPECT(Test::spin_until([&] { return !titles.is_empty() && titles.last().contains(u'|'); }));
    }

    ~DescribingView() { view->on_title_change = nullptr; }

    // Whether the page, the worker and the service worker all say this now.
    void expect(StringView description)
    {
        auto title = Utf16String::formatted("{} | {} | {}", description, description, description);
        EXPECT(Test::spin_until([&] { return titles.last() == title; }));
        EXPECT_EQ(titles.last(), title);
    }

    NonnullOwnPtr<WebView::HeadlessWebView> view;
    Vector<Utf16String> titles;
};

}

TEST_CASE(session_settings_languages_for_platform)
{
    using WebView::Settings;

    Vector<String> default_languages { "en-US"_string, "en"_string };
    EXPECT_EQ(Settings::languages_for_platform({}), default_languages);
    EXPECT_EQ(Settings::languages_for_platform({ "xx-nonsense"_string }), default_languages);
    EXPECT_EQ(Settings::languages_for_platform({ "de-DE"_string, "en"_string }), (Vector<String> { "de-DE"_string, "de"_string }));
    EXPECT_EQ(Settings::languages_for_platform({ "xx-nonsense"_string, "fr"_string }), (Vector<String> { "fr"_string }));
}

TEST_CASE(session_settings_of_a_container_leave_the_rest_to_the_browser)
{
    Test::HeadlessTestEnvironment environment { "TestSessionSettings"sv };
    auto application = TRY_OR_FAIL(environment.create_application());
    auto& browser_settings = WebView::Application::settings();

    auto work = WebView::Application::session_for_container("work"_string);
    auto play = WebView::Application::session_for_container("play"_string);
    auto expect_nothing_of_its_own = [&](WebView::BrowsingSession const& session) {
        EXPECT_EQ(session.preferred_languages(), browser_settings.languages());
        EXPECT(!session.time_zone().has_value());
        EXPECT(session.http2_enabled());
        EXPECT(session.uses_browser_proxy_autoconfig());
        EXPECT(!session.proxy_credentials().has_value());
    };
    expect_nothing_of_its_own(*work);

    application->set_container_settings("work"_string,
        {
            .proxy_credentials = HTTP::ProxyCredentials { "work", "01ab" },
            .preferred_languages = { "fr-FR"_string },
            .time_zone = "Asia/Tokyo"_string,
            .http2 = false,
            .proxy = HTTP::ProxyConfiguration {},
        });
    EXPECT_EQ(work->preferred_languages(), (Vector<String> { "fr-FR"_string }));
    EXPECT_EQ(work->time_zone(), "Asia/Tokyo"sv);
    EXPECT(!work->http2_enabled());
    EXPECT(!work->uses_browser_proxy_autoconfig());
    EXPECT(work->proxy_credentials() == HTTP::ProxyCredentials("work", "01ab"));
    expect_nothing_of_its_own(*play);
    expect_nothing_of_its_own(WebView::Application::default_session());

    application->set_container_settings("work"_string, {});
    browser_settings.set_languages({ "de-DE"_string });
    expect_nothing_of_its_own(*work);
    expect_nothing_of_its_own(WebView::Application::default_session());
}

TEST_CASE(session_settings_reach_open_pages_and_workers)
{
    Test::HeadlessTestEnvironment environment { "TestSessionSettings"sv };
    auto application = TRY_OR_FAIL(environment.create_application());
    size_t page_loads = 0;
    Test::PageServer server { [&](StringView path) {
        if (path == "/"sv)
            ++page_loads;
        return respond_with_page(path);
    } };
    auto url = server.url("localhost"sv, "/"sv);

    DescribingView ordinary { WebView::Application::default_session(), url };
    DescribingView of_container { WebView::Application::session_for_container("work"_string), url };
    auto title_at_first = ordinary.titles.last().to_byte_string();
    auto description_at_first = title_at_first.view().split_view(" | "sv).first();
    ordinary.expect(description_at_first);
    of_container.expect(description_at_first);

    WebView::SessionSettings const french { .preferred_languages = { "fr-FR"_string, "fr"_string }, .time_zone = "Asia/Tokyo"_string };
    WebView::SessionSettings const german { .preferred_languages = { "de-DE"_string }, .time_zone = "America/Phoenix"_string };
    application->set_main_session_settings(french);
    ordinary.expect("fr-FR,fr Asia/Tokyo -540"sv);
    application->set_container_settings("work"_string, german);
    of_container.expect("de-DE America/Phoenix 420"sv);

    application->set_main_session_settings({});
    ordinary.expect(description_at_first);
    application->set_container_settings("work"_string, {});
    of_container.expect(description_at_first);

    // Neither has ever heard of the other's settings.
    for (auto const& title : ordinary.titles)
        EXPECT(!title.contains(u"de-DE"sv) && !title.contains(u"America/Phoenix"sv));
    for (auto const& title : of_container.titles)
        EXPECT(!title.contains(u"fr-FR"sv) && !title.contains(u"Asia/Tokyo"sv));
    EXPECT_EQ(page_loads, 2u);
}

TEST_CASE(session_settings_are_in_requests)
{
    Test::HeadlessTestEnvironment environment { "TestSessionSettings"sv };
    auto application = TRY_OR_FAIL(environment.create_application());
    HashMap<ByteString, ByteString> accept_language_by_path;
    Test::PageServer server { [&](StringView path, StringView request_head) -> Test::PageResponse {
        static constexpr auto name = "accept-language:"sv;
        for (auto line : request_head.split_view("\r\n"sv)) {
            if (line.starts_with(name, CaseSensitivity::CaseInsensitive))
                accept_language_by_path.set(path, line.substring_view(name.length()).trim_whitespace());
        }
        return { .body = "<!DOCTYPE html><title>loaded</title>"sv };
    } };

    auto accept_language_of_page = [&](WebView::HeadlessWebView& view, StringView path) {
        bool loaded = false;
        view.on_title_change = [&](Utf16String const& title) { loaded = title == "loaded"sv; };
        view.load_from_browser_ui(server.url("localhost"sv, path));
        EXPECT(Test::spin_until([&] { return loaded; }));
        view.on_title_change = nullptr;
        return accept_language_by_path.get(path).value_or({});
    };
    auto accept_language_of_fetch = [&](WebView::HeadlessWebView& view, StringView path) {
        view.run_javascript(MUST(String::formatted("fetch('{}');", path)));
        EXPECT(Test::spin_until([&] { return accept_language_by_path.contains(path); }));
        return accept_language_by_path.get(path).value_or({});
    };
    auto ordinary = Test::create_view();
    auto of_container = Test::create_view_in_session(WebView::Application::session_for_container("work"_string));

    EXPECT_EQ(accept_language_of_page(*ordinary, "/1"sv), "en-US,en"sv);
    EXPECT_EQ(accept_language_of_page(*of_container, "/2"sv), "en-US,en"sv);

    application->set_main_session_settings({ .preferred_languages = { "fr-FR"_string, "fr"_string } });
    EXPECT_EQ(accept_language_of_fetch(*ordinary, "/3"sv), "fr-FR,fr"sv);
    EXPECT_EQ(accept_language_of_fetch(*of_container, "/4"sv), "en-US,en"sv);
    EXPECT_EQ(accept_language_of_page(*ordinary, "/5"sv), "fr-FR,fr"sv);
    EXPECT_EQ(accept_language_of_page(*of_container, "/6"sv), "en-US,en"sv);

    application->set_container_settings("work"_string, { .preferred_languages = { "de-DE"_string } });
    EXPECT_EQ(accept_language_of_fetch(*ordinary, "/7"sv), "fr-FR,fr"sv);
    EXPECT_EQ(accept_language_of_fetch(*of_container, "/8"sv), "de-DE"sv);
    EXPECT_EQ(accept_language_of_page(*ordinary, "/9"sv), "fr-FR,fr"sv);
    EXPECT_EQ(accept_language_of_page(*of_container, "/10"sv), "de-DE"sv);

    // What the browser requests itself goes by the settings of the ordinary session.
    EXPECT_EQ(Web::current_loader_config()->config.preferred_languages, (Vector<String> { "fr-FR"_string, "fr"_string }));
}

TEST_CASE(session_settings_of_private_sessions_are_the_main_ones)
{
    Test::HeadlessTestEnvironment environment { "TestSessionSettings"sv };
    auto application = TRY_OR_FAIL(environment.create_application());
    auto work = WebView::Application::session_for_container("work"_string);
    auto private_session = WebView::Application::session_for_new_view(WebView::IsPrivate::Yes);

    WebView::SessionSettings settings {
        .is_temporary = true,
        .proxy_credentials = HTTP::ProxyCredentials { "_main", "01ab" },
        .preferred_languages = { "fr-FR"_string },
        .time_zone = "Asia/Tokyo"_string,
        .http2 = false,
        .proxy = HTTP::ProxyConfiguration {},
    };
    application->set_main_session_settings(settings);
    // Only a container is ever temporary.
    settings.is_temporary = false;
    EXPECT(WebView::Application::default_session().settings() == settings);
    EXPECT(private_session->settings() == settings);
    EXPECT(work->settings() == WebView::SessionSettings {});
    EXPECT(WebView::Application::session_for_container("play"_string)->settings() == WebView::SessionSettings {});
}

#if defined(AK_OS_LINUX)
// Whether the process is a copy of the zygote, rather than one that was started from its executable.
static bool is_copy_of_zygote(pid_t pid)
{
    // NB: A copy shows the environment that its zygote was started with, where the zygote found the socket for requests.
    auto file = MUST(Core::File::open(ByteString::formatted("/proc/{}/environ", pid), Core::File::OpenMode::Read));
    auto environment = MUST(file->read_until_eof());
    return StringView { environment.bytes() }.contains("INHERITED_HANDLES=zygote:"sv);
}

// NB: No other test uses these time zones. So there is no zygote for them from the application of another test, whose
//     copies would have another environment than the renderers here.
TEST_CASE(session_settings_replace_the_zygote_for_another_time_zone)
{
    Test::HeadlessTestEnvironment environment { "TestSessionSettings"sv };
    auto application = TRY_OR_FAIL(environment.create_application());
    Test::PageServer server { [](StringView) -> Test::PageResponse {
        return { .content_type = "text/html"sv, .body = "<!DOCTYPE html><title>loading</title>"sv };
    } };

    struct Page {
        NonnullOwnPtr<WebView::HeadlessWebView> view;
        // NB: Each page is of another site, so that no two share a process.
        pid_t pid { -1 };
        bool is_copy_of_zygote { false };
    };
    auto time_zone_of = [](WebView::HeadlessWebView& view) {
        Utf16String title;
        view.on_title_change = [&](Utf16String const& new_title) { title = new_title; };
        view.run_javascript("document.title = ''; document.title = `${new Intl.DateTimeFormat().resolvedOptions().timeZone} ${new Date(0).getTimezoneOffset()}`;"_string);
        EXPECT(Test::spin_until([&] { return title.contains(u' '); }));
        view.on_title_change = nullptr;
        return title.to_byte_string();
    };
    size_t page_count = 0;
    auto open_page = [&](WebView::BrowsingSession& session) -> Page {
        auto view = Test::create_view_in_session(session);
        bool loaded = false;
        auto url = server.url(ByteString::formatted("site{}.test", ++page_count), "/"sv);
        view->on_load_finish = [&](URL::URL const& finished) { loaded |= finished == url; };
        view->load_from_browser_ui(url);
        EXPECT(Test::spin_until([&] { return loaded; }));
        view->on_load_finish = nullptr;
        auto pid = view->page().client().pid();
        return { move(view), pid, is_copy_of_zygote(pid) };
    };
    auto& ordinary_session = WebView::Application::default_session();
    auto container = WebView::Application::session_for_container("work"_string);
    static constexpr auto in_dubai = "Asia/Dubai -240"sv;
    static constexpr auto in_honolulu = "Pacific/Honolulu 600"sv;

    auto first = open_page(ordinary_session);
    auto time_zone_of_system = time_zone_of(*first.view);

    application->set_main_session_settings({ .time_zone = "Asia/Dubai"_string });
    auto second = open_page(ordinary_session);
    EXPECT_EQ(time_zone_of(*second.view), in_dubai);
    EXPECT(second.is_copy_of_zygote);

    // The container still follows the system.
    auto of_container = open_page(*container);
    EXPECT_EQ(time_zone_of(*of_container.view), time_zone_of_system);
    EXPECT(!of_container.is_copy_of_zygote);

    application->set_main_session_settings({ .time_zone = "Pacific/Honolulu"_string });
    auto third = open_page(ordinary_session);
    EXPECT_EQ(time_zone_of(*third.view), in_honolulu);
    EXPECT(third.is_copy_of_zygote);

    application->set_container_settings("work"_string, { .time_zone = "Pacific/Honolulu"_string });
    auto second_of_container = open_page(*container);
    EXPECT_EQ(time_zone_of(*second_of_container.view), in_honolulu);
    EXPECT(second_of_container.is_copy_of_zygote);

    application->set_main_session_settings({});
    auto fourth = open_page(ordinary_session);
    EXPECT_EQ(time_zone_of(*fourth.view), time_zone_of_system);
    EXPECT(fourth.is_copy_of_zygote);

    // The zygotes of these are gone.
    for (auto* page : { &second, &third }) {
        EXPECT_EQ(time_zone_of(*page->view), time_zone_of_system);
        EXPECT_EQ(page->view->page().client().pid(), page->pid);
    }
}
#endif
