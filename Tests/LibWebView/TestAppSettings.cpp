/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <LibTest/TestCase.h>
#include <LibURL/Parser.h>
#include <LibWebCommon/AppSettings.h>

namespace {

URL::URL url(StringView input)
{
    auto url = URL::Parser::basic_parse(input);
    VERIFY(url.has_value());
    return url.release_value();
}

Web::OriginPattern pattern(StringView input)
{
    auto pattern = Web::OriginPattern::parse(input);
    VERIFY(pattern.has_value());
    return pattern.release_value();
}

}

TEST_CASE(app_settings_origin_patterns_parse)
{
    auto docs = pattern("https://Docs.Example.com"sv);
    EXPECT_EQ(docs.scheme, "https"sv);
    EXPECT_EQ(docs.host, "docs.example.com"sv);
    EXPECT(!docs.port.has_value());
    EXPECT(!docs.subdomains);

    auto local = pattern("http://127.0.0.1:8740"sv);
    EXPECT_EQ(local.host, "127.0.0.1"sv);
    EXPECT(local.port == 8740);

    // The scheme's own port is no port of the pattern's, as it is no port of a URL's.
    EXPECT(!pattern("https://example.com:443"sv).port.has_value());

    auto ipv6 = pattern("http://[::1]:8080"sv);
    EXPECT_EQ(ipv6.host, "[::1]"sv);
    EXPECT(ipv6.port == 8080);

    auto wildcard = pattern("https://*.example.com"sv);
    EXPECT_EQ(wildcard.host, "example.com"sv);
    EXPECT(wildcard.subdomains);
    EXPECT(pattern("http://*.localhost:8080"sv).port == 8080);

    EXPECT_EQ(pattern("https://bücher.example"sv).host, "xn--bcher-kva.example"sv);

    EXPECT_EQ(pattern("https://*.example.com:8443"sv).to_string(), "https://*.example.com:8443"sv);
}

TEST_CASE(app_settings_origin_patterns_refuse_more_than_an_origin)
{
    for (auto input : {
             "https://example.com/"sv,
             "https://example.com/path"sv,
             "https://example.com?query"sv,
             "https://example.com#fragment"sv,
             "https://user@example.com"sv,
             "ftp://example.com"sv,
             "file:///etc"sv,
             "example.com"sv,
             "https://"sv,
             "https://*."sv,
             "https://example.com:port"sv,
             "https://*.127.0.0.1"sv,
             "https://*.[::1]"sv,
             "https://a.*.example.com"sv,
             "https://*example.com"sv,
             "https://*.*.example.com"sv,
             "**"sv,
             "*:443"sv,
             "https://*"sv,
         }) {
        if (Web::OriginPattern::parse(input).has_value())
            FAIL(ByteString::formatted("{} parsed as an origin pattern", input));
    }
}

TEST_CASE(app_settings_origin_patterns_match_the_origin_of_a_url)
{
    auto example = pattern("https://example.com"sv);
    EXPECT(example.matches(url("https://example.com/a/b?c#d"sv)));
    EXPECT(example.matches(url("https://EXAMPLE.com:443/"sv)));
    EXPECT(!example.matches(url("http://example.com/"sv)));
    EXPECT(!example.matches(url("https://example.com:8443/"sv)));
    EXPECT(!example.matches(url("https://sub.example.com/"sv)));
    EXPECT(!example.matches(url("https://example.org/"sv)));

    auto local = pattern("http://127.0.0.1:8740"sv);
    EXPECT(local.matches(url("http://127.0.0.1:8740/notes"sv)));
    EXPECT(!local.matches(url("http://127.0.0.1/"sv)));
    EXPECT(!local.matches(url("http://localhost:8740/"sv)));

    EXPECT(pattern("http://example.com"sv).matches(url("http://example.com:80/"sv)));

    auto wildcard = pattern("https://*.example.com"sv);
    EXPECT(wildcard.matches(url("https://a.example.com/"sv)));
    EXPECT(wildcard.matches(url("https://a.b.example.com/"sv)));
    EXPECT(!wildcard.matches(url("https://example.com/"sv)));
    EXPECT(!wildcard.matches(url("https://badexample.com/"sv)));
    EXPECT(!wildcard.matches(url("http://a.example.com/"sv)));

    EXPECT(pattern("https://xn--bcher-kva.example"sv).matches(url("https://Bücher.example/"sv)));
    EXPECT(pattern("http://[::1]:8080"sv).matches(url("http://[0:0::1]:8080/"sv)));

    // Whatever the patterns, a view may go to about:blank, and to nothing that is not on the web.
    EXPECT(example.matches(url("about:blank"sv)));
    EXPECT(!example.matches(url("about:srcdoc"sv)));
    EXPECT(!example.matches(url("data:text/html,hi"sv)));
    EXPECT(!example.matches(url("javascript:1"sv)));
    EXPECT(!example.matches(url("file:///etc/passwd"sv)));

    auto every = pattern("*"sv);
    EXPECT(every.matches_every_origin());
    EXPECT_EQ(every.to_string(), "*"sv);
    EXPECT(every.matches(url("https://example.com/"sv)));
    EXPECT(every.matches(url("http://127.0.0.1:8740/x"sv)));
    EXPECT(every.matches(url("about:blank"sv)));
    EXPECT(!every.matches(url("data:text/html,hi"sv)));
    EXPECT(!every.matches(url("file:///etc/passwd"sv)));
    EXPECT(!pattern("https://example.com"sv).matches_every_origin());
}

TEST_CASE(app_settings_allow_top_level_navigations)
{
    Web::AppSettings settings;
    EXPECT(settings.allows_top_level_navigation_to(url("data:text/html,hi"sv)));

    settings.allowed_origins = Vector { pattern("https://example.com"sv), pattern("https://*.example.org"sv) };
    EXPECT(settings.allows_top_level_navigation_to(url("https://example.com/x"sv)));
    EXPECT(settings.allows_top_level_navigation_to(url("https://docs.example.org/"sv)));
    EXPECT(settings.allows_top_level_navigation_to(url("about:blank"sv)));
    EXPECT(!settings.allows_top_level_navigation_to(url("https://example.org/"sv)));
    EXPECT(!settings.allows_top_level_navigation_to(url("data:text/html,hi"sv)));

    settings.allowed_origins = Vector<Web::OriginPattern> {};
    EXPECT(settings.allows_top_level_navigation_to(url("about:blank"sv)));
    EXPECT(!settings.allows_top_level_navigation_to(url("https://example.com/"sv)));
}
