/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/NonnullOwnPtr.h>
#include <AK/Noncopyable.h>
#include <AK/StringView.h>
#include <AK/Types.h>
#include <AK/kmalloc.h>

namespace Test {

// An HTTP/3 server on the loopback interface, on a thread of its own. It answers every request the same, whatever the
// request asks for: 200, and the body "h3".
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

private:
    class Impl;
    NonnullOwnPtr<Impl> m_impl;
};

}
