/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "ProxySocketServers.h"
#include <AK/Array.h>
#include <AK/ByteBuffer.h>
#include <AK/Function.h>
#include <AK/NonnullOwnPtr.h>
#include <AK/Optional.h>
#include <LibThreading/Thread.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace Test {

// The CA and DEVICE_NAME fixtures of Services/RequestServer/Rust/src/tests/certificate_exceptions.rs, which says what
// they are made for.
static constexpr auto ca_certificate_pem = R"(-----BEGIN CERTIFICATE-----
MIIBgjCCASmgAwIBAgIBATAKBggqhkjOPQQDAjAoMSYwJAYDVQQDDB1DZXJ0aWZp
Y2F0ZSBFeGNlcHRpb24gVGVzdCBDQTAgFw0xOTAxMDEwMDAwMDBaGA8yMDUwMDEw
MTAwMDAwMFowKDEmMCQGA1UEAwwdQ2VydGlmaWNhdGUgRXhjZXB0aW9uIFRlc3Qg
Q0EwWTATBgcqhkjOPQIBBggqhkjOPQMBBwNCAARicKivnEopuLE0a3Ge1Q4A4QD9
8ZDhUALhSDpJCucjrMthOtIOw+n5bC0XYLdFk8Ig/Ai+rZoHltMKclY9RPZUo0Iw
QDAdBgNVHQ4EFgQUuQcDBeo9vDgiFOQlsyLjvyzspEQwDwYDVR0TAQH/BAUwAwEB
/zAOBgNVHQ8BAf8EBAMCAQYwCgYIKoZIzj0EAwIDRwAwRAIgXcUAhf5GnKqnPKOh
UE8g17iKXHmTW55ZylcGQCDvZssCIB4Tf/yg8m/H9nR9njrbcODxRA5qoO55tyEY
ZhLWbL4T
-----END CERTIFICATE-----
)"sv;

static constexpr auto origin_certificate_pem = R"(-----BEGIN CERTIFICATE-----
MIIBizCCATGgAwIBAgIBAjAKBggqhkjOPQQDAjAoMSYwJAYDVQQDDB1DZXJ0aWZp
Y2F0ZSBFeGNlcHRpb24gVGVzdCBDQTAgFw0xOTAxMDEwMDAwMDBaGA8yMDUwMDEw
MTAwMDAwMFowFjEUMBIGA1UEAwwLZGV2aWNlLnRlc3QwWTATBgcqhkjOPQIBBggq
hkjOPQMBBwNCAAQllHHVLlGzeW2qe2LDUxUTyqlnWad6yMNOMGUJ5d5Vjz/F801p
BHvrKtp63luYgyBHMcIswIymJ+er5Uj/For5o1wwWjAMBgNVHRMBAf8EAjAAMBYG
A1UdEQQPMA2CC2RldmljZS50ZXN0MBMGA1UdJQQMMAoGCCsGAQUFBwMBMB0GA1Ud
DgQWBBRyc9Z5czumFggHABc6P1ozj1mpCjAKBggqhkjOPQQDAgNIADBFAiEAoOL6
1QLyuzy5QiAY818tCc0t7qpOJo6UUToh0k/2sTMCIBtIyrk1DOw+M9QzsVQKTe75
s93K5XqGaoqCySaqDC6V
-----END CERTIFICATE-----
)"sv;

static constexpr auto origin_key_pem = R"(-----BEGIN PRIVATE KEY-----
MIGHAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBG0wawIBAQQgsDK/7CUp/B0aeaWn
5tv8Z29tjRaXcZkXZ6NDdbXjzzqhRANCAAQllHHVLlGzeW2qe2LDUxUTyqlnWad6
yMNOMGUJ5d5Vjz/F801pBHvrKtp63luYgyBHMcIswIymJ+er5Uj/For5
-----END PRIVATE KEY-----
)"sv;

// Serves whoever connects to a listening socket, on a thread of its own. Destroying it closes every connection.
class SocketServer {
    AK_MAKE_NONCOPYABLE(SocketServer);
    AK_MAKE_NONMOVABLE(SocketServer);

public:
    AK_ALLOC_WITH_KMALLOC;

    class Connection {
    public:
        AK_ALLOC_WITH_KMALLOC;

        virtual ~Connection() = default;

        // What the connection waits for.
        virtual void append_descriptors(Vector<pollfd>&) const = 0;

        // Goes on for as long as nothing has to be waited for. Returns whether the connection stays open.
        virtual bool proceed() = 0;
    };

    // Takes over the listening socket. Each socket that it accepts goes to the function, which runs on the server's
    // thread, as the connections do. None of these sockets may block.
    SocketServer(StringView thread_name, int listener, Function<NonnullOwnPtr<Connection>(int socket)> make_connection)
        : m_listener(listener)
        , m_stop_event(eventfd(0, EFD_CLOEXEC))
        , m_make_connection(move(make_connection))
        , m_thread(Threading::Thread::construct(thread_name, [this] -> intptr_t {
            run();
            return 0;
        }))
    {
        VERIFY(m_stop_event >= 0);
        m_thread->start();
    }

    ~SocketServer()
    {
        u64 const stop = 1;
        VERIFY(write(m_stop_event, &stop, sizeof(stop)) == sizeof(stop));
        (void)m_thread->join();
        close(m_stop_event);
        close(m_listener);
    }

private:
    void run()
    {
        // The test's thread handles the signals of the process. Blocking them also keeps SIGPIPE from ending it when
        // OpenSSL writes to a socket that the other end has closed.
        sigset_t signals;
        sigfillset(&signals);
        VERIFY(pthread_sigmask(SIG_SETMASK, &signals, nullptr) == 0);

        Vector<NonnullOwnPtr<Connection>> connections;
        for (;;) {
            Vector<pollfd> descriptors;
            descriptors.append(pollfd { .fd = m_stop_event, .events = POLLIN, .revents = 0 });
            descriptors.append(pollfd { .fd = m_listener, .events = POLLIN, .revents = 0 });
            for (auto const& connection : connections)
                connection->append_descriptors(descriptors);

            if (poll(descriptors.data(), descriptors.size(), -1) < 0) {
                VERIFY(errno == EINTR);
                continue;
            }
            if (descriptors[0].revents != 0)
                return;

            // There are only ever a few, and one with nothing to do says so at once.
            connections.remove_all_matching([](auto& connection) { return !connection->proceed(); });

            if (auto accepted = accept4(m_listener, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC); accepted >= 0)
                connections.append(m_make_connection(accepted));
        }
    }

    int m_listener { -1 };
    int m_stop_event { -1 };
    Function<NonnullOwnPtr<Connection>(int socket)> m_make_connection;
    NonnullRefPtr<Threading::Thread> m_thread;
};

static int listen_on(sockaddr const* address, socklen_t address_length)
{
    auto listener = socket(address->sa_family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    VERIFY(listener >= 0);
    VERIFY(bind(listener, address, address_length) == 0);
    // A connection to a UNIX socket fails at once when the backlog is full.
    VERIFY(listen(listener, 1024) == 0);
    return listener;
}

static sockaddr_in loopback_address(u16 port)
{
    sockaddr_in address {};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    return address;
}

// What a header line says if it is of that name.
static Optional<StringView> header_value(StringView line, StringView name)
{
    auto separator = line.find(':');
    if (!separator.has_value() || !line.substring_view(0, *separator).equals_ignoring_ascii_case(name))
        return {};
    return line.substring_view(*separator + 1).trim_whitespace();
}

namespace {

class TLSConnection final : public SocketServer::Connection {
public:
    TLSConnection(SSL_CTX* context, int socket)
        : m_socket(socket)
        , m_ssl(SSL_new(context))
    {
        VERIFY(m_ssl);
        VERIFY(SSL_set_fd(m_ssl, m_socket) == 1);
        SSL_set_accept_state(m_ssl);
    }

    virtual ~TLSConnection() override
    {
        SSL_free(m_ssl);
        close(m_socket);
    }

    virtual void append_descriptors(Vector<pollfd>& descriptors) const override
    {
        descriptors.append(pollfd { .fd = m_socket, .events = m_awaited_event, .revents = 0 });
    }

    virtual bool proceed() override
    {
        // NB: The connections of the thread share its error queue, and SSL_get_error() goes by what is in there.
        ERR_clear_error();

        for (;;) {
            if (!m_response.is_empty()) {
                auto result = SSL_write(m_ssl, m_response.characters(), static_cast<int>(m_response.length()));
                if (result <= 0)
                    return can_wait_after(result);
                m_response = ByteString::empty();
                if (m_closes_after_response) {
                    SSL_shutdown(m_ssl);
                    return false;
                }
            }

            if (answer_next_request())
                continue;

            Array<u8, 16 * KiB> buffer;
            auto result = SSL_read(m_ssl, buffer.data(), static_cast<int>(buffer.size()));
            if (result <= 0)
                return can_wait_after(result);
            m_received.append(buffer.span().trim(result));
        }
    }

private:
    // Whether what gave this result can go on once the socket is ready again, rather than having failed or found the
    // end of the connection.
    bool can_wait_after(int result)
    {
        auto error = SSL_get_error(m_ssl, result);
        if (error == SSL_ERROR_WANT_READ) {
            m_awaited_event = POLLIN;
            return true;
        }
        if (error == SSL_ERROR_WANT_WRITE) {
            m_awaited_event = POLLOUT;
            return true;
        }
        return false;
    }

    // Returns whether a whole request had arrived.
    bool answer_next_request()
    {
        auto received = StringView { m_received.bytes() };
        auto head_length = received.find("\r\n\r\n"sv);
        if (!head_length.has_value())
            return false;

        size_t body_length = 0;
        bool closes = false;
        for (auto line : received.substring_view(0, *head_length).split_view("\r\n"sv)) {
            if (auto value = header_value(line, "Content-Length"sv); value.has_value())
                body_length = value->to_number<size_t>().value_or(0);
            if (auto value = header_value(line, "Connection"sv); value.has_value())
                closes = value->equals_ignoring_ascii_case("close"sv);
        }

        auto request_length = *head_length + 4 + body_length;
        if (m_received.size() < request_length)
            return false;
        m_received = MUST(m_received.slice(request_length, m_received.size() - request_length));

        static constexpr auto body = "h1"sv;
        m_response = ByteString::formatted("HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: {}\r\nCache-Control: no-store\r\n{}\r\n{}",
            body.length(), closes ? "Connection: close\r\n"sv : ""sv, body);
        m_closes_after_response = closes;
        return true;
    }

    int m_socket { -1 };
    SSL* m_ssl { nullptr };
    short m_awaited_event { POLLIN };
    ByteBuffer m_received;
    ByteString m_response;
    bool m_closes_after_response { false };
};

}

static SSL_CTX* create_origin_tls_context()
{
    auto* context = SSL_CTX_new(TLS_server_method());
    VERIFY(context);

    auto* certificate_source = BIO_new_mem_buf(origin_certificate_pem.characters_without_null_termination(), static_cast<int>(origin_certificate_pem.length()));
    auto* certificate = PEM_read_bio_X509(certificate_source, nullptr, nullptr, nullptr);
    VERIFY(certificate);
    VERIFY(SSL_CTX_use_certificate(context, certificate) == 1);
    X509_free(certificate);
    BIO_free(certificate_source);

    auto* key_source = BIO_new_mem_buf(origin_key_pem.characters_without_null_termination(), static_cast<int>(origin_key_pem.length()));
    auto* key = PEM_read_bio_PrivateKey(key_source, nullptr, nullptr, nullptr);
    VERIFY(key);
    VERIFY(SSL_CTX_use_PrivateKey(context, key) == 1);
    EVP_PKEY_free(key);
    BIO_free(key_source);

    return context;
}

TestOrigin::TestOrigin()
    : m_tls_context(create_origin_tls_context())
{
    auto address = loopback_address(0);
    auto listener = listen_on(reinterpret_cast<sockaddr const*>(&address), sizeof(address));
    socklen_t address_length = sizeof(address);
    VERIFY(getsockname(listener, reinterpret_cast<sockaddr*>(&address), &address_length) == 0);
    m_tcp_port = ntohs(address.sin_port);

    m_tcp_server = make<SocketServer>("TestOrigin"sv, listener, [context = m_tls_context](int socket) -> NonnullOwnPtr<SocketServer::Connection> {
        return make<TLSConnection>(context, socket);
    });
}

TestOrigin::~TestOrigin()
{
    m_tcp_server = nullptr;
    SSL_CTX_free(m_tls_context);
}

StringView TestOrigin::ca_certificate()
{
    return ca_certificate_pem;
}

namespace {

class ProxyConnection final : public SocketServer::Connection {
public:
    ProxyConnection(int client, u16 origin_tcp_port, MutexProtected<Vector<TestProxy::Seen>>& seen)
        : m_client { .fd = client }
        , m_origin_tcp_port(origin_tcp_port)
        , m_seen(seen)
    {
    }

    virtual ~ProxyConnection() override
    {
        close(m_client.fd);
        if (m_origin.fd >= 0)
            close(m_origin.fd);
    }

    virtual void append_descriptors(Vector<pollfd>& descriptors) const override
    {
        append_descriptor(descriptors, m_client, m_origin);
        append_descriptor(descriptors, m_origin, m_client);
    }

    virtual bool proceed() override
    {
        if (m_origin.fd < 0 && !read_request())
            return false;
        if (m_origin.fd < 0)
            return true;

        if (!copy(m_client, m_origin) || !copy(m_origin, m_client))
            return false;
        // The tunnel ends with either end, once the other one has what it sent.
        return !(m_client.has_ended && m_origin.unsent.is_empty()) && !(m_origin.has_ended && m_client.unsent.is_empty());
    }

private:
    struct End {
        int fd { -1 };
        ByteBuffer unsent {};
        // Whether everything it sent has been read, and it sends no more.
        bool has_ended { false };
    };

    static void append_descriptor(Vector<pollfd>& descriptors, End const& end, End const& other_end)
    {
        short events = 0;
        if (!end.has_ended && other_end.unsent.is_empty())
            events |= POLLIN;
        if (!end.unsent.is_empty())
            events |= POLLOUT;
        // NB: poll() tells of a descriptor whose other end is closed whatever it was asked for, so one that nothing is
        //     expected of is left out.
        descriptors.append(pollfd { .fd = events != 0 ? end.fd : -1, .events = events, .revents = 0 });
    }

    // Returns whether the end still takes what it is sent.
    static bool send_to(End& end)
    {
        while (!end.unsent.is_empty()) {
            auto sent = send(end.fd, end.unsent.data(), end.unsent.size(), MSG_NOSIGNAL);
            if (sent < 0)
                return errno == EAGAIN;
            end.unsent = MUST(end.unsent.slice(sent, end.unsent.size() - sent));
        }
        return true;
    }

    // Copies what has arrived for as long as the end that it goes to takes it. Returns whether that end still does.
    static bool copy(End& from, End& to)
    {
        for (;;) {
            if (!send_to(to))
                return false;
            if (from.has_ended || !to.unsent.is_empty())
                return true;

            Array<u8, 16 * KiB> buffer;
            auto received = recv(from.fd, buffer.data(), buffer.size(), 0);
            if (received > 0)
                to.unsent.append(buffer.span().trim(received));
            else if (received < 0 && errno == EAGAIN)
                return true;
            else
                from.has_ended = true;
        }
    }

    // Opens the tunnel once the whole request has arrived. Returns whether the connection stays open.
    bool read_request()
    {
        for (;;) {
            Array<u8, 4 * KiB> buffer;
            auto received = recv(m_client.fd, buffer.data(), buffer.size(), 0);
            if (received <= 0)
                return received < 0 && errno == EAGAIN;
            m_request.append(buffer.span().trim(received));

            auto request = StringView { m_request.bytes() };
            if (auto head_length = request.find("\r\n\r\n"sv); head_length.has_value())
                return answer(request.substring_view(0, *head_length), request.substring_view(*head_length + 4));
        }
    }

    bool answer(StringView head, StringView first_data)
    {
        auto lines = head.split_view("\r\n"sv);
        auto request_line = lines.is_empty() ? Vector<StringView> {} : lines.first().split_view(' ');
        auto is_connect = request_line.size() == 3 && request_line[0] == "CONNECT"sv;

        TestProxy::Seen seen;
        seen.target = is_connect ? request_line[1] : head;
        for (auto line : lines) {
            if (auto value = header_value(line, "Proxy-Authorization"sv); value.has_value())
                seen.authorization = *value;
        }
        m_seen.with_locked([&](auto& all_seen) { all_seen.append(move(seen)); });

        if (!is_connect) {
            m_client.unsent.append("HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n"sv.bytes());
            (void)send_to(m_client);
            return false;
        }

        auto address = loopback_address(m_origin_tcp_port);
        m_origin.fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        VERIFY(m_origin.fd >= 0);
        VERIFY(connect(m_origin.fd, reinterpret_cast<sockaddr const*>(&address), sizeof(address)) == 0);
        VERIFY(fcntl(m_origin.fd, F_SETFL, O_NONBLOCK) == 0);

        m_client.unsent.append("HTTP/1.1 200 Connection established\r\n\r\n"sv.bytes());
        m_origin.unsent.append(first_data.bytes());
        return true;
    }

    End m_client;
    End m_origin;
    ByteBuffer m_request;
    u16 m_origin_tcp_port { 0 };
    MutexProtected<Vector<TestProxy::Seen>>& m_seen;
};

}

TestProxy::TestProxy(StringView directory, u16 origin_tcp_port)
    : m_path(ByteString::formatted("{}/proxy.sock", directory))
{
    sockaddr_un address {};
    address.sun_family = AF_UNIX;
    VERIFY(m_path.length() < sizeof(address.sun_path));
    memcpy(address.sun_path, m_path.characters(), m_path.length());

    auto listener = listen_on(reinterpret_cast<sockaddr const*>(&address), sizeof(address));
    m_server = make<SocketServer>("TestProxy"sv, listener, [this, origin_tcp_port](int socket) -> NonnullOwnPtr<SocketServer::Connection> {
        return make<ProxyConnection>(socket, origin_tcp_port, m_seen);
    });
}

TestProxy::~TestProxy() = default;

Vector<TestProxy::Seen> TestProxy::seen()
{
    return m_seen.with_locked([](auto const& seen) { return seen; });
}

}
