/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! The WebRTCClient service, which owns the entire WebRTC stack via `ladybird_webrtc`.
//!
//! The C++ entry point in main.cpp sandboxes the process and then calls `webrtc_client_run`. The Browser hands the
//! other end of the transport to the WebContent process it serves: on Apple platforms through the Browser's Mach
//! bootstrap server, elsewhere as an inherited socket or Windows pipe that the process takes under the name `ipc`.

#[cfg(feature = "allocator")]
extern crate ladybird_allocator;

#[path = "../../../Libraries/RustDemangle.rs"]
mod rust_demangle;

#[path = "../../../Libraries/RustPanic.rs"]
mod rust_panic;

use anyhow::{Result, anyhow};
use ladybird_webrtc::ipc::Transport;
use ladybird_webrtc::service::{self, NetworkAccess};
use std::time::Duration;

// The values of WebRTCClient::NetworkAccess, which the C++ side passes.
const NETWORK_ACCESS_DENIED: u8 = 0;
const NETWORK_ACCESS_ALLOWED: u8 = 1;
const NETWORK_ACCESS_THROUGH_PROXY_SOCKET: u8 = 2;

#[cfg(all(unix, not(target_vendor = "apple")))]
fn take_over_transport(_: &str, startup_socket: i32) -> Result<Transport> {
    use std::os::fd::FromRawFd;
    use std::os::unix::net::UnixStream;

    if startup_socket < 0 {
        return Err(anyhow!("the Browser handed this process no transport"));
    }
    // NB: The Browser gave this process its end of a connected socket, which nothing else here owns.
    let socket = unsafe { UnixStream::from_raw_fd(startup_socket) };
    Ok(Transport::new(socket.into())?)
}

#[cfg(windows)]
fn take_over_transport(_: &str, _: i32) -> Result<Transport> {
    use libipc_rust::transport_windows::OwnedDescriptor;
    use std::os::windows::io::{FromRawHandle, OwnedHandle, RawHandle};

    unsafe extern "C" {
        fn ipc_windows_take_over_startup_descriptor(handle: *mut RawHandle) -> bool;
    }

    let mut handle: RawHandle = std::ptr::null_mut();
    if !unsafe { ipc_windows_take_over_startup_descriptor(&raw mut handle) } {
        return Err(anyhow!("the Browser handed this process no transport"));
    }
    Ok(Transport::new(OwnedDescriptor::from_overlapped_handle(unsafe {
        OwnedHandle::from_raw_handle(handle)
    }))?)
}

#[cfg(target_vendor = "apple")]
fn take_over_transport(server_name: &str, _: i32) -> Result<Transport> {
    use anyhow::Context;
    use libipc_rust::mach;

    if server_name.is_empty() {
        return Err(anyhow!("no --mach-server-name was given"));
    }
    let server_port = mach::look_up_from_bootstrap_server(server_name)
        .with_context(|| format!("looking up Mach server '{server_name}'"))?;
    let (receive_right, send_right) =
        mach::bootstrap_transport_from_server_port(&server_port, mach::DEFAULT_BOOTSTRAP_REPLY_TIMEOUT_IN_MILLISECONDS)
            .context("bootstrapping the transport")?;
    Ok(Transport::new(receive_right, send_right)?)
}

#[cfg(unix)]
fn network_access_through_proxy(socket: &[u8], credentials: &[u8]) -> Result<NetworkAccess> {
    use ladybird_webrtc::proxy::ProxyClient;
    use std::ffi::OsStr;
    use std::os::unix::ffi::OsStrExt;

    if socket.is_empty() {
        return Err(anyhow!("the path of the proxy's socket is empty"));
    }
    // NB: None of these errors may show the credentials, as they end up in a log.
    let credentials = std::str::from_utf8(credentials).map_err(|_| anyhow!("the proxy's credentials are not UTF-8"))?;
    let client = ProxyClient::new(OsStr::from_bytes(socket).into(), credentials)?;
    Ok(NetworkAccess::ThroughProxy(client))
}

#[cfg(not(unix))]
fn network_access_through_proxy(_: &[u8], _: &[u8]) -> Result<NetworkAccess> {
    Err(anyhow!("this system has no UNIX sockets to reach a proxy through"))
}

/// Any doubt is an error. Another way onto the network could show the address that a proxy is there to hide.
fn network_access_from_ffi(value: u8, proxy_socket: &[u8], proxy_credentials: &[u8]) -> Result<NetworkAccess> {
    match value {
        NETWORK_ACCESS_DENIED => Ok(NetworkAccess::Denied),
        NETWORK_ACCESS_ALLOWED => Ok(NetworkAccess::Allowed),
        NETWORK_ACCESS_THROUGH_PROXY_SOCKET => network_access_through_proxy(proxy_socket, proxy_credentials),
        _ => Err(anyhow!("there is no network access of kind {value}")),
    }
}

fn run(mach_server_name: &str, startup_socket: i32, network_access: NetworkAccess) -> Result<()> {
    // webrtc-rs warns about plenty of ordinary connection setup and teardown, so only its errors are shown by default.
    env_logger::Builder::from_env(
        env_logger::Env::default().default_filter_or("error,ladybird_webrtc=warn,webrtcclient_service=warn"),
    )
    .target(env_logger::Target::Stderr)
    .init();

    let transport = take_over_transport(mach_server_name, startup_socket)?;
    let runtime = tokio::runtime::Builder::new_multi_thread().enable_all().build()?;
    log::info!("WebRTCClient running");
    let result = runtime.block_on(service::run(transport, network_access));
    // Dropping the runtime would wait for every blocking task, however long one takes.
    runtime.shutdown_timeout(Duration::from_secs(1));
    result
}

/// Runs the service until its client goes away, returning the process exit code.
///
/// # Safety
/// `startup_socket` must be a socket that nothing else in this process owns, or -1.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn webrtc_client_run(
    mach_server_name: ak::Span<'_, u8>,
    startup_socket: i32,
    network_access: u8,
    proxy_socket: ak::Span<'_, u8>,
    proxy_credentials: ak::Span<'_, u8>,
) -> i32 {
    // The name comes from the command line, so it is UTF-8 in practice; anything else is no server name.
    let mach_server_name = std::str::from_utf8(mach_server_name.as_slice()).unwrap_or("");

    let result = network_access_from_ffi(network_access, proxy_socket.as_slice(), proxy_credentials.as_slice())
        .and_then(|network_access| run(mach_server_name, startup_socket, network_access));
    match result {
        Ok(()) => 0,
        Err(error) => {
            ak::warnln!("WebRTCClient: {error:#}");
            1
        }
    }
}
