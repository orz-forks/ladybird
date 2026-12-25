/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <LibSandbox/Policy.h>

namespace WebRTCClient {

enum class NetworkAccess : u8 {
    Denied,
    Allowed,
    // Only the browser's proxy, over connections that the Browser makes for the helper.
    ThroughProxySocket,
};

// The process that launches the WebRTC helper reads this as well as the helper itself. With network access, the
// helper exchanges datagrams with its peers and nothing else. The network is denied to one that reaches its peers
// through the proxy socket.
inline Sandbox::Policy sandbox_policy(NetworkAccess network_access)
{
    return {
        .name = "webrtc"sv,
        .network_access = network_access == NetworkAccess::Allowed ? Sandbox::NetworkAccess::Datagrams : Sandbox::NetworkAccess::Denied,
    };
}

}
