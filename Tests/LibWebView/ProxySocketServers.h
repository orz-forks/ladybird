/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "Http3Server.h"
#include <AK/Atomic.h>
#include <AK/ByteString.h>
#include <AK/MutexProtected.h>
#include <AK/Noncopyable.h>
#include <AK/OwnPtr.h>
#include <AK/StringView.h>
#include <AK/Types.h>
#include <AK/Vector.h>

typedef struct ssl_ctx_st SSL_CTX;

namespace Test {

class SocketServer;

enum class ServesHttp3 {
    No,
    Yes,
};

// https://device.test on this machine: HTTP/1.1 over TLS on 127.0.0.1. It answers every request with the body "h1".
// When it serves HTTP/3 as well, those answers say so, and what comes over HTTP/3 is answered with the body "h3".
class TestOrigin {
    AK_MAKE_NONCOPYABLE(TestOrigin);
    AK_MAKE_NONMOVABLE(TestOrigin);

public:
    explicit TestOrigin(ServesHttp3 = ServesHttp3::No);
    ~TestOrigin();

    // The root that issued the origin's certificate, as PEM. No system trusts it.
    static StringView ca_certificate();

    u16 tcp_port() const { return m_tcp_port; }
    // Zero unless it serves HTTP/3.
    u16 udp_port() const { return m_http3_server ? m_http3_server->port() : 0; }
    size_t http3_connections() const { return m_http3_server ? m_http3_server->accepted_connections() : 0; }

private:
    SSL_CTX* m_tls_context { nullptr };
    OwnPtr<Http3Server> m_http3_server;
    u16 m_tcp_port { 0 };
    OwnPtr<SocketServer> m_tcp_server;
};

// An HTTP proxy that listens on a UNIX socket. Wherever a tunnel is to go, it leads to the test's origin.
class TestProxy {
    AK_MAKE_NONCOPYABLE(TestProxy);
    AK_MAKE_NONMOVABLE(TestProxy);

public:
    struct Seen {
        bool is_udp { false };
        // Where the tunnel was to go, which a URL names for UDP, or the whole head of a request for anything else.
        ByteString target;
        ByteString authorization;
    };

    TestProxy(StringView directory, u16 origin_tcp_port, u16 origin_udp_port = 0);
    ~TestProxy();

    ByteString const& path() const { return m_path; }

    // Every request that a connection to the proxy began with, in the order they came.
    Vector<Seen> seen();

    // Whether requests for a UDP tunnel are answered with 503.
    Atomic<bool> refuses_udp { false };

private:
    ByteString m_path;
    MutexProtected<Vector<Seen>> m_seen;
    OwnPtr<SocketServer> m_server;
};

}
