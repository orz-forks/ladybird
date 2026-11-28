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

// What sets a container apart besides its site data.
struct ContainerSettings {
    // A temporary container keeps its site data in memory, so that it is gone once its session ends.
    bool is_temporary { false };
    // Empty: the browser's own proxy. An empty configuration: no proxy.
    Optional<HTTP::ProxyConfiguration> proxy;
    // Empty: the browser's languages.
    Optional<Vector<String>> preferred_languages;
    // An IANA time zone. Empty: the system's, or the one the browser was started with.
    Optional<String> time_zone;

    bool operator==(ContainerSettings const&) const = default;
};

// Lowercase ASCII letters, digits and '-', 1 to 32 of them: a container's ID names its directory.
WEBVIEW_API bool is_valid_container_id(StringView);

}
