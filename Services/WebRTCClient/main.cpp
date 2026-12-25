/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/ByteBuffer.h>
#include <LibCore/ArgsParser.h>
#include <LibCore/CrashHandler.h>
#include <LibCore/File.h>
#include <LibCore/InheritedHandles.h>
#include <LibCore/Process.h>
#include <LibCore/System.h>
#include <LibMain/Main.h>
#include <LibSandbox/ConnectBroker.h>
#include <WebRTCClient/Sandbox.h>

// The proxy's socket and credentials, which are "NAME:PASSWORD", are only for a helper that reaches the network through
// them. A helper that cannot use them ends.
extern "C" int webrtc_client_run(ReadonlyBytes mach_server_name, int startup_socket, WebRTCClient::NetworkAccess, ReadonlyBytes proxy_socket, ReadonlyBytes proxy_credentials);

ErrorOr<int> ladybird_main(Main::Arguments arguments)
{
#if !defined(AK_OS_WINDOWS)
    MUST(Core::System::signal(SIGPIPE, SIG_IGN));
#endif

    int crash_report_fd = -1;
    StringView mach_server_name;
    bool wait_for_debugger = false;
    bool disable_sandbox = false;
    bool disable_network = false;
    // NB: This tells an empty path from none. A helper that was meant to use the proxy must not do without it.
    Optional<StringView> proxy_socket;
    int connect_broker_fd = -1;

    Core::ArgsParser args_parser;
    args_parser.add_option(crash_report_fd, "Descriptor for anonymous crash diagnostics", "crash-report-fd", 0, "fd");
    args_parser.add_option(mach_server_name, "Mach server name", "mach-server-name", 0, "mach_server_name");
    args_parser.add_option(wait_for_debugger, "Wait for debugger", "wait-for-debugger");
    args_parser.add_option(disable_sandbox, "Disable process sandboxing", "disable-sandbox");
    args_parser.add_option(disable_network, "Disable network access, as when a proxy is configured", "disable-network");
    args_parser.add_option(proxy_socket, "Path to the UNIX socket of the proxy that every datagram goes through", "proxy-socket", 0, "path");
    args_parser.add_option(connect_broker_fd, "Descriptor for the sandbox connection broker", "connect-broker-fd", 0, "fd");
    args_parser.parse(arguments);

#if defined(AK_OS_WINDOWS)
    if (auto crash_report = Core::take_inherited_handle("crash-report"sv); !crash_report.is_error()) {
        if (auto result = Core::CrashHandler::initialize(crash_report.value()); result.is_error())
            warnln("Could not install crash report handler: {}", result.error());
        (void)crash_report.release_value().release();
    }
#else
    if (crash_report_fd >= 0) {
        if (auto result = Core::CrashHandler::initialize(crash_report_fd); result.is_error())
            warnln("Could not install crash report handler: {}", result.error());
    }
#endif

    if (wait_for_debugger)
        Core::Process::wait_for_debugger_and_break();

    int startup_socket = -1;
#if !defined(AK_OS_MACOS) && !defined(AK_OS_WINDOWS)
    startup_socket = TRY(Core::take_inherited_socket("ipc"sv)).release();
#endif

    auto network_access = WebRTCClient::NetworkAccess::Allowed;
    ByteBuffer proxy_credentials;
    if (disable_network) {
        network_access = WebRTCClient::NetworkAccess::Denied;
    } else if (proxy_socket.has_value()) {
        network_access = WebRTCClient::NetworkAccess::ThroughProxySocket;
        // The Browser has closed its end, so the credentials end where the pipe does.
        auto credentials_file = TRY(Core::File::adopt_handle(TRY(Core::take_inherited_handle("proxy-credentials"sv)), Core::File::OpenMode::Read));
        proxy_credentials = TRY(credentials_file->read_until_eof());
    }

#if defined(AK_OS_LINUX)
    // Without the sandbox there is no redirect to the broker, so the socket has to be one that something listens on.
    if (connect_broker_fd != -1 && !disable_sandbox)
        Sandbox::set_connect_broker_fd(connect_broker_fd);
#endif

    // NB: The sandbox goes in before the Rust side starts its runtime, since Landlock only confines threads that start
    //     after it is applied.
    if (!disable_sandbox)
        TRY(WebRTCClient::apply_sandbox(mach_server_name, network_access));

    return webrtc_client_run(mach_server_name.bytes(), startup_socket, network_access, proxy_socket.value_or({}).bytes(), proxy_credentials);
}
