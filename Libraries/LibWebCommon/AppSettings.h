/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Optional.h>
#include <AK/String.h>
#include <AK/Vector.h>
#include <LibURL/Forward.h>
#include <LibWebCommon/Export.h>

namespace Web {

// A pattern of origins an embedder writes, such as https://docs.example.com, http://127.0.0.1:8740 or
// https://*.example.com, which matches the subdomains of example.com but not example.com itself. A lone * matches every
// http and https origin.
struct WEBCOMMON_API OriginPattern {
    String scheme;
    // As URLs serialize it: lowercase and in punycode, with an IPv6 address in brackets.
    String host;
    // None for the scheme's default port.
    Optional<u16> port;
    bool subdomains { false };

    static Optional<OriginPattern> parse(StringView);

    // NB: * is kept as a host of * with no scheme, which no other pattern has, so that it crosses IPC as any other.
    bool matches_every_origin() const { return scheme.is_empty() && host == "*"sv; }

    // Compares the URL's origin, not that of a document at the URL: a CSP sandbox gives a document an opaque origin.
    // about:blank always matches, and a URL that is neither http nor https never does.
    bool matches(URL::URL const&) const;

    String to_string() const;

    bool operator==(OriginPattern const&) const = default;
};

WEBCOMMON_API bool any_matches(ReadonlySpan<OriginPattern>, URL::URL const&);

struct WEBCOMMON_API InitScript {
    String source;
    Vector<OriginPattern> origins;

    bool operator==(InitScript const&) const = default;
};

// What an embedder showing a page in its own interface asks of the view.
struct WEBCOMMON_API AppSettings {
    // Top-level navigations to other origins are cancelled. None allows every navigation.
    Optional<Vector<OriginPattern>> allowed_origins;
    // Run in order in each new top-level document whose origin they match, before the page's own scripts.
    Vector<InitScript> init_scripts;
    // Top-level documents of these origins get a `parasol` object to post messages to the embedder with. None gives
    // none of them one.
    Optional<Vector<OriginPattern>> messaging_origins;

    bool allows_top_level_navigation_to(URL::URL const&) const;

    bool operator==(AppSettings const&) const = default;
};

}

#include <LibWebCommon/AppSettingsCodecs.h>
