/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Array.h>
#include <AK/ByteString.h>
#include <AK/Function.h>
#include <AK/Time.h>
#include <LibSandbox/ConnectBroker.h>
#include <LibTest/TestCase.h>
#include <RequestServer/BrokeredProxySocket.h>
#include <WebRTCClient/Sandbox.h>
#include <errno.h>
#include <linux/netlink.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

// These tests apply the real sandbox of the WebRTCClient in a child process. With a proxy socket, every datagram goes
// through that socket, as one that didn't could show the user's address to a peer that they hide it from.

static void expect_success_in_webrtc_client_sandbox(WebRTCClient::NetworkAccess network_access, int connect_broker_fd, Function<void()> const& body)
{
    auto child = fork();
    VERIFY(child >= 0);
    if (child == 0) {
        rlimit limit { 0, 0 };
        setrlimit(RLIMIT_CORE, &limit);
        Sandbox::set_connect_broker_fd(connect_broker_fd);
        if (WebRTCClient::apply_sandbox({}, network_access).is_error())
            _exit(2);
        body();
        _exit(0);
    }

    int status = 0;
    VERIFY(waitpid(child, &status, 0) == child);
    EXPECT(WIFEXITED(status));
    if (WIFEXITED(status))
        EXPECT_EQ(WEXITSTATUS(status), 0);
}

static void expect_no_socket(int domain, int type, int protocol, int expected_errno)
{
    VERIFY(socket(domain, type, protocol) == -1);
    VERIFY(errno == expected_errno);
}

static sockaddr_un unix_address(StringView path)
{
    sockaddr_un address {};
    address.sun_family = AF_UNIX;
    VERIFY(path.length() < sizeof(address.sun_path));
    memcpy(address.sun_path, path.characters_without_null_termination(), path.length());
    return address;
}

TEST_CASE(webrtc_client_behind_the_proxy_makes_no_ip_sockets)
{
    expect_success_in_webrtc_client_sandbox(WebRTCClient::NetworkAccess::ThroughProxySocket, -1, [] {
        for (auto domain : { AF_INET, AF_INET6 }) {
            for (auto type : { SOCK_STREAM, SOCK_DGRAM })
                expect_no_socket(domain, type, 0, EAFNOSUPPORT);
        }
        // The addresses of the machine are as much of a secret.
        for (auto type : { SOCK_RAW, SOCK_DGRAM })
            expect_no_socket(AF_NETLINK, type, NETLINK_ROUTE, EAFNOSUPPORT);

        // The sandbox would ask the broker for this one, and this process has none.
        expect_no_socket(AF_UNIX, SOCK_STREAM, 0, EACCES);
        // One of these can send to any address without connecting to it.
        expect_no_socket(AF_UNIX, SOCK_DGRAM, 0, ESOCKTNOSUPPORT);
    });
}

TEST_CASE(webrtc_client_without_a_proxy_keeps_its_datagrams)
{
    // A kernel without IPv6 refuses it outside the sandbox as well.
    auto ipv6_socket = socket(AF_INET6, SOCK_DGRAM, 0);
    auto has_ipv6 = ipv6_socket >= 0;
    if (has_ipv6)
        VERIFY(close(ipv6_socket) == 0);

    expect_success_in_webrtc_client_sandbox(WebRTCClient::NetworkAccess::Allowed, -1, [has_ipv6] {
        for (auto domain : { AF_INET, AF_INET6 }) {
            if (domain == AF_INET6 && !has_ipv6)
                continue;
            auto fd = socket(domain, SOCK_DGRAM, 0);
            VERIFY(fd >= 0);
            VERIFY(close(fd) == 0);
        }
        // It lists the interfaces with this.
        auto fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
        VERIFY(fd >= 0);
        VERIFY(close(fd) == 0);
        expect_no_socket(AF_UNIX, SOCK_STREAM, 0, EAFNOSUPPORT);
    });
}

// tokio connects on whichever thread a task happens to run.
TEST_CASE(webrtc_client_connects_from_every_thread)
{
    static constexpr int thread_count = 8;
    static constexpr int connections_per_thread = 20;
    static constexpr int connection_count = thread_count * connections_per_thread;

    char directory_template[] = "/tmp/ladybird-webrtc-socket-XXXXXX";
    auto* directory = mkdtemp(directory_template);
    VERIFY(directory);
    auto proxy_path = ByteString::formatted("{}/proxy.sock", directory);

    auto listener = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    VERIFY(listener >= 0);
    auto proxy_address = unix_address(proxy_path);
    VERIFY(bind(listener, reinterpret_cast<sockaddr const*>(&proxy_address), sizeof(proxy_address)) == 0);
    // Nothing takes the connections while they are made, so the backlog has to hold them all.
    VERIFY(listen(listener, connection_count) == 0);

    auto broker = MUST(Sandbox::ConnectBroker::create(ByteString { RequestServer::brokered_proxy_socket_path }, [proxy_path]() -> ErrorOr<ByteString> { return proxy_path; }));

    expect_success_in_webrtc_client_sandbox(WebRTCClient::NetworkAccess::ThroughProxySocket, broker->helper_fd(), [&] {
        // The proxy's own path is no way around the name, and neither is any other.
        for (auto path : { proxy_path.view(), "/tmp/other.sock"sv }) {
            auto fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            VERIFY(fd >= 0);
            auto address = unix_address(path);
            VERIFY(connect(fd, reinterpret_cast<sockaddr const*>(&address), sizeof(address)) == -1);
            VERIFY(errno == EACCES);
            VERIFY(close(fd) == 0);
        }

        auto connect_and_send = [](void* thread_number) -> void* {
            auto address = unix_address(RequestServer::brokered_proxy_socket_path);
            for (int i = 0; i < connections_per_thread; ++i) {
                auto fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
                VERIFY(fd >= 0);
                VERIFY(connect(fd, reinterpret_cast<sockaddr const*>(&address), sizeof(address)) == 0);
                auto byte = static_cast<u8>(reinterpret_cast<uintptr_t>(thread_number));
                VERIFY(send(fd, &byte, sizeof(byte), MSG_NOSIGNAL) == sizeof(byte));
                VERIFY(close(fd) == 0);
            }
            return nullptr;
        };

        auto start = MonotonicTime::now();
        Array<pthread_t, thread_count> threads;
        for (size_t i = 0; i < threads.size(); ++i)
            VERIFY(pthread_create(&threads[i], nullptr, connect_and_send, reinterpret_cast<void*>(static_cast<uintptr_t>(i))) == 0);
        for (auto thread : threads)
            VERIFY(pthread_join(thread, nullptr) == 0);
        // NB: Standard output is buffered, and leaving with _exit() drops what is in the buffer.
        warnln("{} threads made {} connections through the broker in {} microseconds", thread_count, connection_count, (MonotonicTime::now() - start).to_microseconds());
    });

    // Whatever order the broker took them in, each connection is the one that its thread sent on.
    Array<int, thread_count> connections_of_threads {};
    for (int i = 0; i < connection_count; ++i) {
        auto accepted = accept4(listener, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        EXPECT(accepted >= 0);
        if (accepted < 0)
            break;
        u8 thread_number = thread_count;
        EXPECT_EQ(recv(accepted, &thread_number, sizeof(thread_number), 0), 1);
        VERIFY(close(accepted) == 0);
        if (thread_number < thread_count)
            ++connections_of_threads[thread_number];
    }
    for (auto count : connections_of_threads)
        EXPECT_EQ(count, connections_per_thread);
    // The refused connections never got here.
    EXPECT(accept4(listener, nullptr, nullptr, SOCK_CLOEXEC) == -1);

    VERIFY(close(listener) == 0);
    VERIFY(unlink(proxy_path.characters()) == 0);
    VERIFY(rmdir(directory) == 0);
}
