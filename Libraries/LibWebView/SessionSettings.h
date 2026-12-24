/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Optional.h>
#include <AK/String.h>
#include <AK/StringView.h>
#include <AK/Vector.h>
#include <LibHTTP/Proxy.h>
#include <LibWebView/Export.h>

namespace WebView {

// What sets a session apart besides its site data. The sessions of containers have settings of their own, and all others
// share those of the ordinary session.
// NB: They hold secrets, so they are never logged.
struct SessionSettings {
    // A temporary container keeps its site data in memory, so that it is gone once its session ends.
    bool is_temporary { false };
    // What the session names itself with to the proxy on the proxy socket. Without them, its requests fail there.
    Optional<HTTP::ProxyCredentials> proxy_credentials {};
    // Empty: the browser's languages.
    Vector<String> preferred_languages {};
    // An IANA time zone. Empty: the system's, or the one the browser was started with.
    Optional<String> time_zone {};
    // Whether requests may use HTTP/2.
    bool http2 { true };
    // Empty: the browser's own proxy. An empty configuration: no proxy. A browser with a proxy socket does not look here.
    Optional<HTTP::ProxyConfiguration> proxy {};

    bool operator==(SessionSettings const&) const = default;
};

// Lowercase ASCII letters, digits and '-', 1 to 32 of them: a container's ID names its directory.
WEBVIEW_API bool is_valid_container_id(StringView);

}
