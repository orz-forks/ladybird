/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "HeadlessTest.h"
#include <AK/String.h>
#include <AK/Vector.h>
#include <LibTest/TestCase.h>
#include <LibWebView/BrowsingSession.h>
#include <LibWebView/SessionSettings.h>
#include <LibWebView/Settings.h>

// What sessions use that have a proxy socket is in TestProxySocket.cpp.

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
