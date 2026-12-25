/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/StringView.h>

namespace RequestServer {

// The socket the sandboxed RequestServer reaches the proxy through, and the WebRTCClient as well. Nothing listens there:
// the Browser's connect broker knows the name and connects the socket to the proxy.
static constexpr StringView brokered_proxy_socket_path = "/ladybird/proxy"sv;

}
