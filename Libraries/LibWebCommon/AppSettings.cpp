/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/AnyOf.h>
#include <AK/StringBuilder.h>
#include <LibURL/Host.h>
#include <LibURL/Parser.h>
#include <LibURL/URL.h>
#include <LibWebCommon/AppSettings.h>

namespace Web {

Optional<OriginPattern> OriginPattern::parse(StringView input)
{
    if (input == "*"sv)
        return OriginPattern { .scheme = {}, .host = "*"_string, .port = {}, .subdomains = false };

    auto separator = input.find("://"sv);
    if (!separator.has_value())
        return {};
    auto scheme = input.substring_view(0, *separator);
    if (scheme != "http"sv && scheme != "https"sv)
        return {};

    auto rest = input.substring_view(*separator + 3);
    auto subdomains = rest.starts_with("*."sv);
    if (subdomains)
        rest = rest.substring_view(2);

    // NB: The URL parser would take these as the start of a path, a query, a fragment or credentials, and drop what
    //     follows them instead of refusing it.
    if (rest.is_empty() || any_of(rest, [](char c) { return c == '/' || c == '\\' || c == '?' || c == '#' || c == '@' || c == '*'; }))
        return {};

    auto url = URL::Parser::basic_parse(ByteString::formatted("{}://{}/", scheme, rest));
    if (!url.has_value())
        return {};
    auto host = url->host();
    if (!host.has_value() || host->is_empty_host())
        return {};
    if (subdomains && !host->is_domain())
        return {};

    return OriginPattern {
        .scheme = MUST(String::from_utf8(scheme)),
        .host = MUST(String::from_utf8(url->serialized_host())),
        .port = url->port(),
        .subdomains = subdomains,
    };
}

static bool is_about_blank(URL::URL const& url)
{
    return url.scheme() == "about"sv && url.serialize_path() == "blank"sv;
}

bool OriginPattern::matches(URL::URL const& url) const
{
    if (is_about_blank(url))
        return true;
    if (matches_every_origin())
        return url.scheme() == "http"sv || url.scheme() == "https"sv;
    if (url.scheme() != scheme)
        return false;

    auto default_port = URL::default_port_for_scheme(scheme).value_or(0);
    if (url.port_or_default() != port.value_or(default_port))
        return false;

    auto url_host = url.serialized_host();
    auto pattern_host = host.bytes_as_string_view();
    if (!subdomains)
        return url_host == pattern_host;

    // A subdomain of the host, which the host itself is not.
    return url_host.length() > pattern_host.length() + 1
        && url_host.ends_with(pattern_host)
        && url_host[url_host.length() - pattern_host.length() - 1] == '.';
}

String OriginPattern::to_string() const
{
    if (matches_every_origin())
        return "*"_string;
    StringBuilder builder;
    builder.appendff("{}://", scheme);
    if (subdomains)
        builder.append("*."sv);
    builder.append(host);
    if (port.has_value())
        builder.appendff(":{}", *port);
    return builder.to_string_without_validation();
}

bool any_matches(ReadonlySpan<OriginPattern> patterns, URL::URL const& url)
{
    return any_of(patterns, [&](auto const& pattern) { return pattern.matches(url); });
}

bool AppSettings::allows_top_level_navigation_to(URL::URL const& url) const
{
    // NB: about:blank goes with every allowlist, an empty one too.
    if (!allowed_origins.has_value() || is_about_blank(url))
        return true;
    return any_matches(*allowed_origins, url);
}

}
