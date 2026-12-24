/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/ByteString.h>
#include <AK/NonnullOwnPtr.h>
#include <AK/Noncopyable.h>
#include <AK/StringView.h>
#include <AK/Types.h>
#include <AK/kmalloc.h>

namespace Test {

// The port of a socket for IPv4.
u16 port_of(int socket);

// Has the system refuse whatever comes to the port of a UDP socket on the loopback interface, as if it was closed. Nobody
// else can take the port meanwhile.
void refuse_datagrams(int socket);

// What a server does about a request that has arrived whole, whatever it asks for.
enum class Http3Answer {
    // Answers with 200 and the body.
    Whole,
    // Answers with 200 and the body, of which it says that there is more to come. It never does.
    Part,
    // Leaves the client waiting.
    None,
    // Refuses one request without having looked at it, as a server does that no longer wants to use the connection, and
    // answers the next one with the whole body "h3".
    Rejection,
    // Ends the connection, and everything that comes to the port is refused from then on.
    HangUp,
};

// An HTTP/3 server on the loopback interface, on a thread of its own.
class Http3Server {
    AK_ALLOC_WITH_KMALLOC;
    AK_MAKE_NONCOPYABLE(Http3Server);
    AK_MAKE_NONMOVABLE(Http3Server);

public:
    // Both are in PEM.
    Http3Server(StringView certificate, StringView key);
    ~Http3Server();

    u16 port() const;
    size_t accepted_connections() const;
    size_t received_requests() const;

    // Every request is answered with the last of these, and with the whole body "h3" before the first.
    void set_answer(Http3Answer, ByteString body = "h3"sv);

private:
    class Impl;
    NonnullOwnPtr<Impl> m_impl;
};

}
