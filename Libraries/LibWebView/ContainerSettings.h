/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/StringView.h>
#include <LibWebView/Export.h>

namespace WebView {

// What sets a container apart besides its site data.
struct ContainerSettings {
    // A temporary container keeps its site data in memory, so that it is gone once its session ends.
    bool is_temporary { false };

    bool operator==(ContainerSettings const&) const = default;
};

// Lowercase ASCII letters, digits and '-', 1 to 32 of them: a container's ID names its directory.
WEBVIEW_API bool is_valid_container_id(StringView);

}
