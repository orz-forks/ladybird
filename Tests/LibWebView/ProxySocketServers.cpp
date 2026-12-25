/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "ProxySocketServers.h"
#include <AK/Array.h>
#include <AK/ByteBuffer.h>
#include <AK/Function.h>
#include <AK/MemoryStream.h>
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
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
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
        , m_wake_event(eventfd(0, EFD_CLOEXEC))
        , m_make_connection(move(make_connection))
        , m_thread(Threading::Thread::construct(thread_name, [this] -> intptr_t {
            run();
            return 0;
        }))
    {
        VERIFY(m_wake_event >= 0);
        m_thread->start();
    }

    ~SocketServer()
    {
        m_is_stopping.store(true);
        wake();
        (void)m_thread->join();
        close(m_wake_event);
        close(m_listener);
    }

    // Has every connection proceed, whether or not anything that it waits for has happened.
    void wake()
    {
        u64 const event = 1;
        VERIFY(write(m_wake_event, &event, sizeof(event)) == sizeof(event));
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
            descriptors.append(pollfd { .fd = m_wake_event, .events = POLLIN, .revents = 0 });
            descriptors.append(pollfd { .fd = m_listener, .events = POLLIN, .revents = 0 });
            for (auto const& connection : connections)
                connection->append_descriptors(descriptors);

            if (poll(descriptors.data(), descriptors.size(), -1) < 0) {
                VERIFY(errno == EINTR);
                continue;
            }
            u64 wake_count = 0;
            if (descriptors[0].revents != 0)
                VERIFY(read(m_wake_event, &wake_count, sizeof(wake_count)) == sizeof(wake_count));
            if (m_is_stopping.load())
                return;

            // There are only ever a few, and one with nothing to do says so at once.
            connections.remove_all_matching([](auto& connection) { return !connection->proceed(); });

            if (auto accepted = accept4(m_listener, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC); accepted >= 0)
                connections.append(m_make_connection(accepted));
        }
    }

    int m_listener { -1 };
    int m_wake_event { -1 };
    Atomic<bool> m_is_stopping { false };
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

// https://www.rfc-editor.org/rfc/rfc9298#section-3.2
// Whether the target is what a request for a UDP tunnel has: a path that names a host and a port, or a URL with one.
static bool names_udp_target(StringView request_target)
{
    static constexpr auto prefix = "/.well-known/masque/udp/"sv;
    auto prefix_start = request_target.find(prefix);
    if (!prefix_start.has_value())
        return false;
    auto segments = request_target.substring_view(*prefix_start + prefix.length()).split_view('/', SplitBehavior::KeepEmpty);
    return segments.size() == 3 && !segments[0].is_empty() && segments[1].to_number<u16>().has_value() && segments[2].is_empty();
}

// https://www.rfc-editor.org/rfc/rfc9000#section-16
// Takes the integer off the front of the bytes, unless it is still arriving.
static Optional<u64> take_variable_length_integer(ReadonlyBytes& bytes)
{
    if (bytes.is_empty())
        return {};
    size_t const size = 1 << (bytes[0] >> 6);
    if (bytes.size() < size)
        return {};
    u64 value = bytes[0] & 0x3f;
    for (auto byte : bytes.slice(1, size - 1))
        value = value << 8 | byte;
    bytes = bytes.slice(size);
    return value;
}

static void append_variable_length_integer(ByteBuffer& buffer, size_t value)
{
    VERIFY(value < 0x40000000);
    size_t const size_exponent = value < 0x40 ? 0 : (value < 0x4000 ? 1 : 2);
    size_t const size = 1 << size_exponent;
    value |= size_exponent << (8 * size - 2);
    for (size_t i = size; i > 0; --i)
        buffer.append(static_cast<u8>(value >> (8 * (i - 1))));
}

namespace {

class TLSConnection final : public SocketServer::Connection {
public:
    // The extra headers go into every response. Each of them ends its line.
    TLSConnection(SSL_CTX* context, int socket, ByteString extra_headers, MutexProtected<Vector<ByteString>>& requests)
        : m_socket(socket)
        , m_ssl(SSL_new(context))
        , m_extra_headers(move(extra_headers))
        , m_requests(requests)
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
        ByteString method = received.substring_view(0, received.find(' ').value());
        m_requests.with_locked([&](auto& requests) { requests.append(move(method)); });
        m_received = MUST(m_received.slice(request_length, m_received.size() - request_length));

        static constexpr auto body = "h1"sv;
        m_response = ByteString::formatted("HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: {}\r\nCache-Control: no-store\r\n{}{}\r\n{}",
            body.length(), m_extra_headers, closes ? "Connection: close\r\n"sv : ""sv, body);
        m_closes_after_response = closes;
        return true;
    }

    int m_socket { -1 };
    SSL* m_ssl { nullptr };
    ByteString m_extra_headers;
    MutexProtected<Vector<ByteString>>& m_requests;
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

static int note_offer_of_http2(SSL*, unsigned char const**, unsigned char*, unsigned char const* offered, unsigned int offered_length, void* offers_of_http2)
{
    // https://www.rfc-editor.org/rfc/rfc7301#section-3.1
    // The names of the protocols, each after its length.
    auto offers_http2 = StringView { offered, offered_length }.contains("\x02h2"sv);
    static_cast<MutexProtected<Vector<bool>>*>(offers_of_http2)->with_locked([&](auto& offers) { offers.append(offers_http2); });
    return SSL_TLSEXT_ERR_NOACK;
}

static int make_closed_port_socket()
{
    auto closed_port_socket = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    VERIFY(closed_port_socket >= 0);
    auto address = loopback_address(0);
    VERIFY(bind(closed_port_socket, reinterpret_cast<sockaddr const*>(&address), sizeof(address)) == 0);
    refuse_datagrams(closed_port_socket);
    return closed_port_socket;
}

TestOrigin::TestOrigin(ServesHttp3 serves_http3)
    : m_tls_context(create_origin_tls_context())
{
    SSL_CTX_set_alpn_select_cb(m_tls_context, note_offer_of_http2, &m_offers_of_http2);

    if (serves_http3 == ServesHttp3::Yes) {
        m_http3_server = make<Http3Server>(origin_certificate_pem, origin_key_pem);
        m_udp_port = m_http3_server->port();
    } else if (serves_http3 == ServesHttp3::OnClosedPort) {
        m_closed_port_socket = make_closed_port_socket();
        m_udp_port = port_of(m_closed_port_socket);
    }
    ByteString extra_headers;
    if (m_udp_port != 0)
        extra_headers = ByteString::formatted("Alt-Svc: h3=\":{}\"\r\n", m_udp_port);

    auto address = loopback_address(0);
    auto listener = listen_on(reinterpret_cast<sockaddr const*>(&address), sizeof(address));
    m_tcp_port = port_of(listener);

    m_tcp_server = make<SocketServer>("TestOrigin"sv, listener, [this, extra_headers = move(extra_headers)](int socket) -> NonnullOwnPtr<SocketServer::Connection> {
        return make<TLSConnection>(m_tls_context, socket, extra_headers, m_tcp_requests);
    });
}

TestOrigin::~TestOrigin()
{
    m_tcp_server = nullptr;
    if (m_closed_port_socket >= 0)
        close(m_closed_port_socket);
    SSL_CTX_free(m_tls_context);
}

Vector<ByteString> TestOrigin::tcp_requests()
{
    return m_tcp_requests.with_locked([](auto const& requests) { return requests; });
}

Vector<bool> TestOrigin::offers_of_http2()
{
    return m_offers_of_http2.with_locked([](auto const& offers) { return offers; });
}

StringView TestOrigin::ca_certificate()
{
    return ca_certificate_pem;
}

// https://www.rfc-editor.org/rfc/rfc1928#section-3
// The first byte of a client that speaks SOCKS5. No HTTP request starts with it.
static constexpr u8 socks_version = 0x05;

class TestProxy::Connection final : public SocketServer::Connection {
public:
    Connection(TestProxy& proxy, int client, u16 origin_tcp_port, u16 origin_udp_port)
        : m_proxy(proxy)
        , m_client { .fd = client }
        , m_origin_tcp_port(origin_tcp_port)
        , m_origin_udp_port(origin_udp_port)
    {
    }

    virtual ~Connection() override
    {
        close(m_client.fd);
        if (m_origin.fd >= 0)
            close(m_origin.fd);
        if (m_carries_udp) {
            close(m_client_events);
            m_proxy.m_open_udp_tunnels.fetch_sub(1);
        }
    }

    virtual void append_descriptors(Vector<pollfd>& descriptors) const override
    {
        if (m_carries_udp) {
            descriptors.append(pollfd { .fd = m_client_events, .events = POLLIN, .revents = 0 });
            descriptors.append(pollfd { .fd = m_client.unsent.is_empty() ? -1 : m_client.fd, .events = POLLOUT, .revents = 0 });
        } else {
            append_descriptor(descriptors, m_client, m_origin);
        }
        append_descriptor(descriptors, m_origin, m_client);
    }

    virtual bool proceed() override
    {
        if (m_carries_call)
            return drop_everything_unread();
        if (m_origin.fd < 0 && !read_request())
            return false;
        if (m_origin.fd < 0)
            return true;

        if (m_carries_udp) {
            auto stays_open = carry_datagrams() && m_udp_tunnel_generation == m_proxy.m_udp_tunnel_generation.load();
            if (!stays_open && m_proxy.udp_tunnel_end.load() == TunnelEnd::Clean)
                drop_everything_unread();
            return stays_open;
        }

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

    // Unwraps what the client sends, and wraps what the origin does. Returns whether the tunnel stays open.
    bool carry_datagrams()
    {
        if (!receive_capsules() || !forward_datagrams_of_client())
            return false;

        for (;;) {
            if (!send_to(m_client))
                return false;
            if (!m_client.unsent.is_empty())
                return true;

            Array<u8, 64 * KiB> datagram;
            auto received = recv(m_origin.fd, datagram.data(), datagram.size(), 0);
            if (received < 0)
                return errno == EAGAIN;
            // https://www.rfc-editor.org/rfc/rfc9298#section-5
            // A DATAGRAM capsule, whose value starts with the context ID of UDP payloads.
            append_variable_length_integer(m_client.unsent, 0);
            append_variable_length_integer(m_client.unsent, received + 1);
            append_variable_length_integer(m_client.unsent, 0);
            m_client.unsent.append(datagram.span().trim(received));
        }
    }

    // Takes in all that the client sent by now. Returns whether the client is still there.
    //
    // A program cannot ask for a reset of a UNIX socket. But Linux gives one to the other end of a socket that is
    // closed with something unread in it. So the last byte is only looked at, and stays there.
    bool receive_capsules()
    {
        epoll_event event {};
        if (epoll_wait(m_client_events, &event, 1, 0) == 1 && (event.events & EPOLLHUP) != 0)
            return false;

        int unread = 0;
        VERIFY(ioctl(m_client.fd, FIONREAD, &unread) == 0);
        int const known = m_has_seen_last_byte ? 1 : 0;
        if (unread == known)
            return true;

        auto bytes = MUST(ByteBuffer::create_uninitialized(unread));
        if (unread > 1)
            VERIFY(recv(m_client.fd, bytes.data(), unread - 1, 0) == unread - 1);
        VERIFY(recv(m_client.fd, bytes.data() + unread - 1, 1, MSG_PEEK) == 1);
        m_has_seen_last_byte = true;
        m_capsules.append(bytes.bytes().slice(known));
        return true;
    }

    // Returns whether the client is still there.
    bool drop_everything_unread()
    {
        for (;;) {
            Array<u8, 4 * KiB> buffer;
            auto received = recv(m_client.fd, buffer.data(), buffer.size(), 0);
            if (received <= 0)
                return received < 0 && errno == EAGAIN;
        }
    }

    // Returns whether the origin still takes what it is sent.
    bool forward_datagrams_of_client()
    {
        ReadonlyBytes unparsed = m_capsules.bytes();
        for (;;) {
            auto rest = unparsed;
            auto type = take_variable_length_integer(rest);
            auto length = take_variable_length_integer(rest);
            if (!type.has_value() || !length.has_value() || rest.size() < *length)
                break;
            auto payload = rest.slice(0, *length);
            unparsed = rest.slice(*length);

            // Capsules and contexts of other kinds are to be skipped.
            auto context_id = take_variable_length_integer(payload);
            if (*type != 0 || !context_id.has_value() || *context_id != 0)
                continue;
            // NB: One that the socket does not take is lost, as on any network. QUIC sends again what was in it.
            if (send(m_origin.fd, payload.data(), payload.size(), MSG_NOSIGNAL) < 0 && errno == ECONNREFUSED)
                return false;
        }
        m_capsules = MUST(ByteBuffer::copy(unparsed));
        return true;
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

            if (m_request[0] == socks_version) {
                // NB: An error says that the rest of the request is still on its way.
                if (auto stays_open = answer_call(); !stays_open.is_error())
                    return stays_open.value();
                continue;
            }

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
        auto is_connect_udp = false;

        TestProxy::Seen seen;
        for (auto line : lines) {
            if (auto value = header_value(line, "Proxy-Authorization"sv); value.has_value())
                seen.authorization = *value;
            if (auto value = header_value(line, "Upgrade"sv); value.has_value() && value->equals_ignoring_ascii_case("connect-udp"sv))
                is_connect_udp = request_line.size() == 3 && request_line[0] == "GET"sv && names_udp_target(request_line[1]);
        }
        seen.is_udp = is_connect_udp;
        seen.target = (is_connect || is_connect_udp) ? request_line[1] : head;
        m_proxy.m_seen.with_locked([&](auto& all_seen) { all_seen.append(move(seen)); });

        if (is_connect_udp) {
            if (m_proxy.refuses_udp.load())
                return refuse("HTTP/1.1 503 Service Unavailable\r\nConnection: close\r\n\r\n"sv);
            connect_to_origin(SOCK_DGRAM, m_origin_udp_port);
            // NB: The byte that stays in the socket would have poll() return at once, for ever.
            m_client_events = epoll_create1(EPOLL_CLOEXEC);
            VERIFY(m_client_events >= 0);
            epoll_event event { .events = EPOLLIN | EPOLLET, .data = {} };
            VERIFY(epoll_ctl(m_client_events, EPOLL_CTL_ADD, m_client.fd, &event) == 0);
            m_carries_udp = true;
            m_udp_tunnel_generation = m_proxy.m_udp_tunnel_generation.load();
            m_proxy.m_open_udp_tunnels.fetch_add(1);
            m_client.unsent.append("HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: connect-udp\r\nCapsule-Protocol: ?1\r\n\r\n"sv.bytes());
            m_capsules.append(first_data.bytes());
            return true;
        }
        if (!is_connect)
            return refuse("HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n"sv);

        connect_to_origin(SOCK_STREAM, m_origin_tcp_port);
        m_client.unsent.append("HTTP/1.1 200 Connection established\r\n\r\n"sv.bytes());
        m_origin.unsent.append(first_data.bytes());
        return true;
    }

    // Fails for as long as the request has not arrived whole. Returns whether the connection stays open.
    ErrorOr<bool> answer_call()
    {
        FixedMemoryStream request { m_request.bytes() };
        auto read_string = [&] -> ErrorOr<ByteString> {
            auto buffer = TRY(ByteBuffer::create_uninitialized(TRY(request.read_value<u8>())));
            TRY(request.read_until_filled(buffer));
            return ByteString { buffer.bytes() };
        };

        // https://www.rfc-editor.org/rfc/rfc1928#section-3
        // The one way that the client can authenticate itself.
        TRY(request.discard(3));
        // https://www.rfc-editor.org/rfc/rfc1929#section-2
        TRY(request.discard(1));
        TestProxy::Call call;
        call.username = TRY(read_string());
        call.password = TRY(read_string());
        // https://www.rfc-editor.org/rfc/rfc1928#section-4
        TRY(request.discard(1));
        call.command = static_cast<TestProxy::Command>(TRY(request.read_value<u8>()));
        TRY(request.discard(2));
        Array<u8, 4> address;
        TRY(request.read_until_filled(address));
        TRY(request.discard(2));

        auto command = call.command;
        m_proxy.m_calls.with_locked([&](auto& calls) { calls.append(move(call)); });

        // It takes the login, whatever it is.
        m_client.unsent.append("\x05\x02\x01\x00"sv.bytes());
        switch (command) {
        case TestProxy::Command::ListInterfaces:
            // Datagrams go to another proxy, and 198.18.0.1/32 is the only address.
            return refuse("\x05\x00\x00\x01\x00\x00\x00\x00\x00\x00\x01\x01\x01\xC6\x12\x00\x01\x20"sv);
        case TestProxy::Command::Udp:
            m_client.unsent.append("\x05\x00\x00\x01"sv.bytes());
            m_client.unsent.append(address);
            m_client.unsent.append("\xC0\x01"sv.bytes());
            m_carries_call = true;
            return send_to(m_client);
        case TestProxy::Command::MulticastDNS:
            break;
        }
        return refuse("\x05\x02\x00\x01\x00\x00\x00\x00\x00\x00"sv);
    }

    // Returns that the connection does not stay open.
    bool refuse(StringView response)
    {
        m_client.unsent.append(response.bytes());
        (void)send_to(m_client);
        return false;
    }

    void connect_to_origin(int socket_type, u16 port)
    {
        auto address = loopback_address(port);
        m_origin.fd = socket(AF_INET, socket_type | SOCK_CLOEXEC, 0);
        VERIFY(m_origin.fd >= 0);
        VERIFY(connect(m_origin.fd, reinterpret_cast<sockaddr const*>(&address), sizeof(address)) == 0);
        VERIFY(fcntl(m_origin.fd, F_SETFL, O_NONBLOCK) == 0);
    }

    TestProxy& m_proxy;
    End m_client;
    End m_origin;
    ByteBuffer m_request;
    bool m_carries_udp { false };
    // Whether datagrams come over the connection as they do in a call, framed with where they are to go.
    bool m_carries_call { false };
    u32 m_udp_tunnel_generation { 0 };
    // Tells of each arrival on a UDP tunnel once.
    int m_client_events { -1 };
    // Whether the first byte in the client's socket is one that was dealt with already.
    bool m_has_seen_last_byte { false };
    // What the client sent over a UDP tunnel that is not a whole capsule yet.
    ByteBuffer m_capsules;
    u16 m_origin_tcp_port { 0 };
    u16 m_origin_udp_port { 0 };
};

TestProxy::TestProxy(StringView directory, u16 origin_tcp_port, u16 origin_udp_port)
    : m_path(ByteString::formatted("{}/proxy.sock", directory))
{
    sockaddr_un address {};
    address.sun_family = AF_UNIX;
    VERIFY(m_path.length() < sizeof(address.sun_path));
    memcpy(address.sun_path, m_path.characters(), m_path.length());

    auto listener = listen_on(reinterpret_cast<sockaddr const*>(&address), sizeof(address));
    m_server = make<SocketServer>("TestProxy"sv, listener, [this, origin_tcp_port, origin_udp_port](int socket) -> NonnullOwnPtr<SocketServer::Connection> {
        return make<Connection>(*this, socket, origin_tcp_port, origin_udp_port);
    });
}

TestProxy::~TestProxy() = default;

void TestProxy::close_udp_tunnels()
{
    m_udp_tunnel_generation.fetch_add(1);
    m_server->wake();
}

Vector<TestProxy::Seen> TestProxy::seen()
{
    return m_seen.with_locked([](auto const& seen) { return seen; });
}

Vector<TestProxy::Call> TestProxy::calls()
{
    return m_calls.with_locked([](auto const& calls) { return calls; });
}

}
