/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "Http3Server.h"
#include <AK/Array.h>
#include <AK/Atomic.h>
#include <AK/ByteBuffer.h>
#include <AK/IPv4Address.h>
#include <AK/MutexProtected.h>
#include <AK/RefPtr.h>
#include <AK/Vector.h>
#include <LibCore/Handle.h>
#include <LibCore/SocketAddress.h>
#include <LibCore/System.h>
#include <LibThreading/Thread.h>
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/quic.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

namespace Test {

// https://www.rfc-editor.org/rfc/rfc9114#section-6.2.1
// The type of a control stream, then a SETTINGS frame without settings.
static constexpr Array<u8, 3> control_stream_start { 0x00, 0x04, 0x00 };

static int select_http3(SSL*, unsigned char const** selected, unsigned char* selected_length, unsigned char const* offered, unsigned int offered_length, void*)
{
    static constexpr Array<unsigned char, 3> supported { 2, 'h', '3' };
    if (SSL_select_next_proto(const_cast<unsigned char**>(selected), selected_length, supported.data(), supported.size(), offered, offered_length) != OPENSSL_NPN_NEGOTIATED)
        return SSL_TLSEXT_ERR_ALERT_FATAL;
    return SSL_TLSEXT_ERR_OK;
}

static SSL_CTX* create_context(StringView certificate, StringView key)
{
    auto* context = SSL_CTX_new(OSSL_QUIC_server_method());
    VERIFY(context);

    auto* certificate_bio = BIO_new_mem_buf(certificate.characters_without_null_termination(), static_cast<int>(certificate.length()));
    auto* x509 = PEM_read_bio_X509(certificate_bio, nullptr, nullptr, nullptr);
    VERIFY(x509);
    VERIFY(SSL_CTX_use_certificate(context, x509) == 1);
    X509_free(x509);
    BIO_free(certificate_bio);

    auto* key_bio = BIO_new_mem_buf(key.characters_without_null_termination(), static_cast<int>(key.length()));
    auto* private_key = PEM_read_bio_PrivateKey(key_bio, nullptr, nullptr, nullptr);
    VERIFY(private_key);
    VERIFY(SSL_CTX_use_PrivateKey(context, private_key) == 1);
    EVP_PKEY_free(private_key);
    BIO_free(key_bio);

    SSL_CTX_set_alpn_select_cb(context, select_http3, nullptr);
    return context;
}

u16 port_of(int socket)
{
    sockaddr_in address {};
    socklen_t address_length = sizeof(address);
    VERIFY(::getsockname(socket, reinterpret_cast<sockaddr*>(&address), &address_length) == 0);
    return ntohs(address.sin_port);
}

void refuse_datagrams(int socket)
{
    // A connected socket only takes the datagrams of its peer, which is itself here.
    auto address = Core::SocketAddress { IPv4Address { 127, 0, 0, 1 }, port_of(socket) }.to_sockaddr_in();
    VERIFY(::connect(socket, reinterpret_cast<sockaddr const*>(&address), sizeof(address)) == 0);
}

class Http3Server::Impl {
    AK_ALLOC_WITH_KMALLOC;
    AK_MAKE_NONCOPYABLE(Impl);
    AK_MAKE_NONMOVABLE(Impl);

public:
    Impl(StringView certificate, StringView key)
        : m_context(create_context(certificate, key))
    {
        m_socket = MUST(Core::System::socket(AF_INET, SOCK_DGRAM, 0));
        MUST(Core::System::set_close_on_exec(m_socket, true));
        MUST(Core::System::set_socket_blocking(m_socket.native(), false));

        auto address = Core::SocketAddress { IPv4Address { 127, 0, 0, 1 }, 0 }.to_sockaddr_in();
        MUST(Core::System::bind(m_socket.native(), reinterpret_cast<sockaddr const*>(&address), sizeof(address)));
        m_port = port_of(m_socket.native());

        m_listener = SSL_new_listener(m_context, 0);
        VERIFY(m_listener);
        VERIFY(SSL_set_fd(m_listener, m_socket.fd()) == 1);
        VERIFY(SSL_set_blocking_mode(m_listener, 0) == 1);
        VERIFY(SSL_listen(m_listener) == 1);

        m_thread = Threading::Thread::construct("Http3Server"sv, [this] -> intptr_t {
            run();
            return 0;
        });
        m_thread->start();
    }

    ~Impl()
    {
        m_shutting_down.store(true);
        (void)m_thread->join();

        // NB: The connections use the listener's socket, and the listener leaves closing it to us.
        m_connections.clear();
        SSL_free(m_listener);
        SSL_CTX_free(m_context);
    }

    u16 port() const { return m_port; }
    size_t accepted_connections() const { return m_accepted_connections.load(); }
    size_t received_requests() const { return m_received_requests.load(); }

    void set_answer(Http3Answer kind, ByteString body)
    {
        m_answer.with_locked([&](auto& answer) { answer = { kind, move(body) }; });
    }

private:
    struct Answer {
        Http3Answer kind { Http3Answer::Whole };
        ByteString body { "h3"sv };
    };

    // The rest of a response. It keeps its stream, as freeing that would tell the client that it is over.
    struct Response {
        SSL* stream { nullptr };
        ByteBuffer bytes {};
        size_t sent { 0 };
        bool ends { false };
    };

    struct Connection {
        AK_ALLOC_WITH_KMALLOC;
        AK_MAKE_NONCOPYABLE(Connection);
        AK_MAKE_NONMOVABLE(Connection);

    public:
        explicit Connection(SSL* ssl)
            : ssl(ssl)
        {
        }

        ~Connection()
        {
            for (auto* stream : incoming_streams)
                SSL_free(stream);
            for (auto& response : responses)
                SSL_free(response.stream);
            SSL_free(control_stream);
            SSL_free(ssl);
        }

        SSL* ssl { nullptr };
        SSL* control_stream { nullptr };
        Vector<SSL*> incoming_streams;
        Vector<Response> responses;
    };

    void run()
    {
        while (!m_shutting_down.load()) {
            SSL_handle_events(m_listener);
            while (auto* ssl = SSL_accept_connection(m_listener, SSL_ACCEPT_CONNECTION_NO_BLOCK)) {
                VERIFY(SSL_set_blocking_mode(ssl, 0) == 1);
                VERIFY(SSL_set_default_stream_mode(ssl, SSL_DEFAULT_STREAM_MODE_NONE) == 1);
                VERIFY(SSL_set_incoming_stream_policy(ssl, SSL_INCOMING_STREAM_POLICY_ACCEPT, 0) == 1);
                m_connections.append(make<Connection>(ssl));
                m_accepted_connections.fetch_add(1);
            }
            for (auto& connection : m_connections)
                serve(*connection);
            (void)Core::System::sleep_ms(2);
        }
    }

    void serve(Connection& connection)
    {
        // NB: Before the handshake is done, streams cannot be written to.
        if (SSL_do_handshake(connection.ssl) != 1)
            return;

        if (!connection.control_stream) {
            connection.control_stream = SSL_new_stream(connection.ssl, SSL_STREAM_FLAG_UNI);
            if (connection.control_stream)
                (void)write(connection.control_stream, control_stream_start.span());
        }

        while (auto* stream = SSL_accept_stream(connection.ssl, SSL_ACCEPT_STREAM_NO_BLOCK))
            connection.incoming_streams.append(stream);
        connection.incoming_streams.remove_all_matching([&](auto* stream) {
            return read(connection, stream) == StreamIsDone::Yes;
        });
        connection.responses.remove_all_matching([](auto& response) {
            return write_more(response) == StreamIsDone::Yes;
        });
    }

    enum class StreamIsDone {
        No,
        Yes,
    };

    // Drops what the client sends, and answers once it has sent all of a request. The client's control stream and those
    // of its QPACK never end, and must not be freed before the connection is, as that would tell the client to stop
    // sending on them.
    StreamIsDone read(Connection& connection, SSL* stream)
    {
        Array<u8, 4096> buffer;
        size_t received = 0;
        ERR_clear_error();
        while (SSL_read_ex(stream, buffer.data(), buffer.size(), &received) == 1) { }

        auto error = SSL_get_error(stream, 0);
        if (error == SSL_ERROR_WANT_READ)
            return StreamIsDone::No;
        if (error == SSL_ERROR_ZERO_RETURN && SSL_get_stream_type(stream) == SSL_STREAM_TYPE_BIDI) {
            m_received_requests.fetch_add(1);
            answer(connection, stream);
            return StreamIsDone::Yes;
        }
        SSL_free(stream);
        return StreamIsDone::Yes;
    }

    // Takes the stream.
    void answer(Connection& connection, SSL* stream)
    {
        auto answer = m_answer.with_locked([](auto const& answer) { return answer; });

        if (answer.kind == Http3Answer::None || answer.kind == Http3Answer::HangUp) {
            connection.responses.append({ .stream = stream });
            if (answer.kind == Http3Answer::HangUp) {
                (void)SSL_shutdown_ex(connection.ssl, SSL_SHUTDOWN_FLAG_RAPID | SSL_SHUTDOWN_FLAG_NO_STREAM_FLUSH | SSL_SHUTDOWN_FLAG_NO_BLOCK, nullptr, 0);
                refuse_datagrams(m_socket.native());
            }
            return;
        }
        if (answer.kind == Http3Answer::Rejection) {
            // https://www.rfc-editor.org/rfc/rfc9114#section-8.1
            static constexpr u64 h3_request_rejected = 0x10b;
            SSL_STREAM_RESET_ARGS const reset { .quic_error_code = h3_request_rejected };
            VERIFY(SSL_stream_reset(stream, &reset, sizeof(reset)) == 1);
            SSL_free(stream);
            m_answer.with_locked([](auto& answer) { answer = {}; });
            return;
        }

        // https://www.rfc-editor.org/rfc/rfc9114#section-7.2
        // A HEADERS frame with only ":status: 200", which is in QPACK's static table, then the type of a DATA frame. Its
        // length comes next, as an integer of four bytes, which the first two bits say.
        static constexpr Array<u8, 6> response_start { 0x01, 0x03, 0x00, 0x00, 0xd9, 0x00 };
        auto length = answer.body.length() + (answer.kind == Http3Answer::Part ? 1 : 0);
        VERIFY(length < 0x4000'0000);
        ByteBuffer response;
        response.append(response_start.span());
        for (auto shift : { 24, 16, 8, 0 })
            response.append(static_cast<u8>((length | 0x8000'0000) >> shift));
        response.append(answer.body.bytes());
        SSL_set_mode(stream, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
        connection.responses.append({ .stream = stream, .bytes = move(response), .ends = answer.kind == Http3Answer::Whole });
    }

    static StreamIsDone write_more(Response& response)
    {
        ERR_clear_error();
        for (;;) {
            auto unsent = response.bytes.bytes().slice(response.sent);
            size_t written = 0;
            if (unsent.is_empty() || SSL_write_ex(response.stream, unsent.data(), unsent.size(), &written) != 1)
                break;
            response.sent += written;
        }
        if (response.sent < response.bytes.size() || !response.ends)
            return StreamIsDone::No;

        (void)SSL_stream_conclude(response.stream, 0);
        SSL_free(response.stream);
        return StreamIsDone::Yes;
    }

    // NB: Without SSL_MODE_ENABLE_PARTIAL_WRITE, a write that does not take everything fails.
    static bool write(SSL* stream, ReadonlyBytes bytes)
    {
        size_t written = 0;
        return SSL_write_ex(stream, bytes.data(), bytes.size(), &written) == 1;
    }

    SSL_CTX* m_context { nullptr };
    SSL* m_listener { nullptr };
    Core::SocketHandle m_socket;
    u16 m_port { 0 };

    // Only the thread uses them while it runs.
    Vector<NonnullOwnPtr<Connection>> m_connections;

    MutexProtected<Answer> m_answer;
    Atomic<size_t> m_accepted_connections { 0 };
    Atomic<size_t> m_received_requests { 0 };
    Atomic<bool> m_shutting_down { false };
    RefPtr<Threading::Thread> m_thread;
};

Http3Server::Http3Server(StringView certificate, StringView key)
    : m_impl(make<Impl>(certificate, key))
{
}

Http3Server::~Http3Server() = default;

u16 Http3Server::port() const
{
    return m_impl->port();
}

size_t Http3Server::accepted_connections() const
{
    return m_impl->accepted_connections();
}

size_t Http3Server::received_requests() const
{
    return m_impl->received_requests();
}

void Http3Server::set_answer(Http3Answer answer, ByteString body)
{
    m_impl->set_answer(answer, move(body));
}

}
