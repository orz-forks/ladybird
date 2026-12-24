/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/ByteString.h>
#include <AK/Function.h>
#include <AK/Time.h>
#include <LibSandbox/ConnectBroker.h>
#include <LibTest/TestCase.h>
#include <RequestServer/BrokeredProxySocket.h>
#include <RequestServer/Sandbox.h>
#include <errno.h>
#include <linux/netlink.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

// These tests apply the real sandbox of the RequestServer in a child process. With a proxy socket, every connection
// goes through that socket, so the RequestServer must have no other way out, whatever libcurl or a page makes it try.

static void expect_success_in_request_server_sandbox(Sandbox::NetworkAccess network_access, int connect_broker_fd, Function<void()> const& body)
{
    auto child = fork();
    VERIFY(child >= 0);
    if (child == 0) {
        rlimit limit { 0, 0 };
        setrlimit(RLIMIT_CORE, &limit);
        Sandbox::set_connect_broker_fd(connect_broker_fd);
        if (RequestServer::apply_sandbox({}, {}, {}, {}, network_access).is_error())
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

static sockaddr_un unix_address(StringView path)
{
    sockaddr_un address {};
    address.sun_family = AF_UNIX;
    VERIFY(path.length() < sizeof(address.sun_path));
    memcpy(address.sun_path, path.characters_without_null_termination(), path.length());
    return address;
}

TEST_CASE(request_server_with_a_proxy_socket_makes_no_ip_sockets)
{
    expect_success_in_request_server_sandbox(Sandbox::NetworkAccess::Denied, -1, [] {
        for (auto domain : { AF_INET, AF_INET6 }) {
            for (auto type : { SOCK_STREAM, SOCK_DGRAM }) {
                VERIFY(socket(domain, type, 0) == -1);
                VERIFY(errno == EAFNOSUPPORT);
            }
        }
        for (auto type : { SOCK_RAW, SOCK_DGRAM }) {
            VERIFY(socket(AF_NETLINK, type, NETLINK_ROUTE) == -1);
            VERIFY(errno == EAFNOSUPPORT);
        }

        // The sandbox would ask the broker for this one, and this process has none.
        VERIFY(socket(AF_UNIX, SOCK_STREAM, 0) == -1);
        VERIFY(errno == EACCES);
    });
}

TEST_CASE(request_server_without_one_keeps_its_network)
{
    // A kernel without IPv6 refuses it outside the sandbox as well.
    auto ipv6_socket = socket(AF_INET6, SOCK_STREAM, 0);
    auto has_ipv6 = ipv6_socket >= 0;
    if (has_ipv6)
        VERIFY(close(ipv6_socket) == 0);

    expect_success_in_request_server_sandbox(Sandbox::NetworkAccess::Allowed, -1, [has_ipv6] {
        for (auto domain : { AF_INET, AF_INET6 }) {
            if (domain == AF_INET6 && !has_ipv6)
                continue;
            for (auto type : { SOCK_STREAM, SOCK_DGRAM }) {
                auto fd = socket(domain, type, 0);
                VERIFY(fd >= 0);
                VERIFY(close(fd) == 0);
            }
        }
        VERIFY(socket(AF_UNIX, SOCK_STREAM, 0) == -1);
        VERIFY(errno == EAFNOSUPPORT);
    });
}

TEST_CASE(request_server_connects_through_its_broker)
{
    static constexpr int connection_count = 1000;

    char directory_template[] = "/tmp/ladybird-proxy-socket-XXXXXX";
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

    expect_success_in_request_server_sandbox(Sandbox::NetworkAccess::Denied, broker->helper_fd(), [&] {
        // The proxy's own path is no way around the name, and neither is any other.
        for (auto path : { proxy_path.view(), "/ladybird/other"sv }) {
            auto fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            VERIFY(fd >= 0);
            auto address = unix_address(path);
            VERIFY(connect(fd, reinterpret_cast<sockaddr const*>(&address), sizeof(address)) == -1);
            VERIFY(errno == EACCES);
            VERIFY(close(fd) == 0);
        }

        auto address = unix_address(RequestServer::brokered_proxy_socket_path);
        AK::Duration connecting;
        for (int i = 0; i < connection_count; ++i) {
            auto start = MonotonicTime::now();
            auto fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            VERIFY(fd >= 0);
            VERIFY(connect(fd, reinterpret_cast<sockaddr const*>(&address), sizeof(address)) == 0);
            connecting += MonotonicTime::now() - start;
            VERIFY(close(fd) == 0);
        }
        // NB: Standard output is buffered, and leaving with _exit() drops what is in the buffer.
        warnln("Making and connecting a socket through the broker took {} microseconds on average, over {} connections", connecting.to_microseconds() / connection_count, connection_count);
    });

    for (int i = 0; i < connection_count; ++i) {
        auto accepted = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
        EXPECT(accepted >= 0);
        if (accepted < 0)
            break;
        VERIFY(close(accepted) == 0);
    }
    // The refused connections never got here.
    EXPECT(accept4(listener, nullptr, nullptr, SOCK_CLOEXEC) == -1);

    VERIFY(close(listener) == 0);
    VERIFY(unlink(proxy_path.characters()) == 0);
    VERIFY(rmdir(directory) == 0);
}
