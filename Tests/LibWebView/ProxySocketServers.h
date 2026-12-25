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
    // It says that it does, on a port that refuses everything.
    OnClosedPort,
};

// https://device.test on this machine: HTTP/1.1 over TLS on 127.0.0.1. It answers every request with the body "h1".
// When it serves HTTP/3 as well, those answers say so, and what comes over HTTP/3 is answered with the body "h3" unless
// the test says otherwise.
class TestOrigin {
    AK_MAKE_NONCOPYABLE(TestOrigin);
    AK_MAKE_NONMOVABLE(TestOrigin);

public:
    explicit TestOrigin(ServesHttp3 = ServesHttp3::No);
    ~TestOrigin();

    // The root that issued the origin's certificate, as PEM. No system trusts it.
    static StringView ca_certificate();

    u16 tcp_port() const { return m_tcp_port; }
    // Where it says that it serves HTTP/3, or zero.
    u16 udp_port() const { return m_udp_port; }
    size_t http3_connections() const { return m_http3_server ? m_http3_server->accepted_connections() : 0; }
    // Only there if it serves HTTP/3.
    Http3Server& http3_server() { return *m_http3_server; }

    // The method of every request that came over TCP, in the order they came.
    Vector<ByteString> tcp_requests();

    // For each connection over TCP, in the order they came, whether the client would have used HTTP/2 on it.
    Vector<bool> offers_of_http2();

private:
    SSL_CTX* m_tls_context { nullptr };
    MutexProtected<Vector<ByteString>> m_tcp_requests;
    MutexProtected<Vector<bool>> m_offers_of_http2;
    OwnPtr<Http3Server> m_http3_server;
    int m_closed_port_socket { -1 };
    u16 m_udp_port { 0 };
    u16 m_tcp_port { 0 };
    OwnPtr<SocketServer> m_tcp_server;
};

// An HTTP proxy that listens on a UNIX socket. Wherever a tunnel is to go, it leads to the test's origin.
//
// It speaks SOCKS5 as well, to the helper of WebRTC. There it is a proxy that sends datagrams on to another one, so it
// has a single address that it made up. It reads the datagrams, and they go nowhere.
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

    // What a client of WebRTC asks for. None of these is a command of RFC 1928, whose UDP ASSOCIATE wants a UDP socket on
    // the side of the client. Here, the datagrams go over the connection itself.
    enum class Command : u8 {
        Udp = 0x05,
        ListInterfaces = 0x80,
        MulticastDNS = 0x81,
    };

    struct Call {
        ByteString username;
        ByteString password;
        Command command { Command::Udp };

        bool operator==(Call const&) const = default;
    };

    // What a client finds in its socket after all that came through a UDP tunnel, once the proxy has closed it.
    enum class TunnelEnd {
        // An error, as if the connection broke off.
        Reset,
        // Nothing more. A tunnel that is closed while something is on its way to the proxy ends with a reset even so.
        Clean,
    };

    TestProxy(StringView directory, u16 origin_tcp_port, u16 origin_udp_port = 0);
    ~TestProxy();

    ByteString const& path() const { return m_path; }

    // Every HTTP request that a connection to the proxy began with, in the order they came.
    Vector<Seen> seen();

    // Every command of SOCKS5, in the order they came.
    Vector<Call> calls();

    size_t open_udp_tunnels() const { return m_open_udp_tunnels.load(); }

    // Closes the UDP tunnels that are open, which may take a moment.
    void close_udp_tunnels();

    // Whether requests for a UDP tunnel are answered with 503.
    Atomic<bool> refuses_udp { false };

    Atomic<TunnelEnd> udp_tunnel_end { TunnelEnd::Reset };

private:
    class Connection;

    ByteString m_path;
    MutexProtected<Vector<Seen>> m_seen;
    MutexProtected<Vector<Call>> m_calls;
    Atomic<size_t> m_open_udp_tunnels { 0 };
    // A tunnel is closed once this is no longer what it was when the tunnel opened.
    Atomic<u32> m_udp_tunnel_generation { 0 };
    OwnPtr<SocketServer> m_server;
};

}
