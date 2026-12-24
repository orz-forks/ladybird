/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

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

// https://device.test on this machine: HTTP/1.1 over TLS on 127.0.0.1. It answers every request with the body "h1".
class TestOrigin {
    AK_MAKE_NONCOPYABLE(TestOrigin);
    AK_MAKE_NONMOVABLE(TestOrigin);

public:
    TestOrigin();
    ~TestOrigin();

    // The root that issued the origin's certificate, as PEM. No system trusts it.
    static StringView ca_certificate();

    u16 tcp_port() const { return m_tcp_port; }

private:
    SSL_CTX* m_tls_context { nullptr };
    u16 m_tcp_port { 0 };
    OwnPtr<SocketServer> m_tcp_server;
};

// An HTTP proxy that listens on a UNIX socket. Wherever a tunnel is to go, it leads to the test's origin.
class TestProxy {
    AK_MAKE_NONCOPYABLE(TestProxy);
    AK_MAKE_NONMOVABLE(TestProxy);

public:
    struct Seen {
        // Where the tunnel was to go, or the whole head of a request for anything else.
        ByteString target;
        ByteString authorization;
    };

    TestProxy(StringView directory, u16 origin_tcp_port);
    ~TestProxy();

    ByteString const& path() const { return m_path; }

    // Every request that a connection to the proxy began with, in the order they came.
    Vector<Seen> seen();

private:
    ByteString m_path;
    MutexProtected<Vector<Seen>> m_seen;
    OwnPtr<SocketServer> m_server;
};

}
