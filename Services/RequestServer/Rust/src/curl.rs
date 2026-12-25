/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! libcurl's easy handle, and its multi handle driven by the thread's runtime, which watches the sockets and runs the
//! timer that libcurl asks for.

use core::ffi::{c_int, c_long, c_void};
use std::any::Any;
use std::cell::{Cell, RefCell};
use std::collections::HashMap;
use std::ffi::CString;
use std::path::Path;
use std::ptr::NonNull;
use std::rc::{Rc, Weak};
use std::sync::Once;
use std::time::Duration;

use tokio::io::Interest;
use tokio::sync::Notify;
use tokio::task::JoinHandle;
use tokio::time::Instant;

use crate::curl_sys::*;
use crate::socket::{self, Socket, WatchedSocket};
use crate::wire_log::EventLoopWatch;

/// How the connections of a multi handle are made and kept, besides what its easy handles say.
#[derive(Clone, Default)]
pub struct ConnectionPolicy {
    /// The UNIX socket of the proxy that every connection goes to, whatever address libcurl believes it connects to.
    pub proxy_socket: Option<Rc<Path>>,
    /// Closes the connections that nothing uses once no transfer has started or ended for this long. By itself, libcurl
    /// only does that when another transfer comes along.
    pub idle_timeout: Option<Duration>,
}

/// What libcurl's callbacks work with, and what libcurl told them. The multi handle acts on the latter once libcurl has
/// returned.
#[derive(Default)]
struct CallbackState {
    /// Where every connection goes, if set, see `ConnectionPolicy`.
    proxy_socket: Option<Rc<Path>>,
    /// The sockets to watch from now on, and what to watch each of them for.
    socket_updates: RefCell<Vec<(curl_socket_t, c_int)>>,
    /// When libcurl's timer is due, if it wants one.
    deadline: Cell<Option<Instant>>,
    /// Wakes the timer task, which shares this so that it need not hold the multi handle while it waits.
    deadline_changed: Rc<Notify>,
    /// Where the events that the multi handle handles are reported, for the stall logging.
    event_loop_watch: Option<Rc<EventLoopWatch>>,
    /// The sockets of the HTTP/2 connections that are open in the pool of the multi handle, and the origin, as host
    /// and port, that each of them is to.
    http2_connections: RefCell<HashMap<curl_socket_t, (String, u16)>>,
}

type OnDone = Rc<dyn Fn(&[(*mut CURL, c_int)])>;
type OnTunnelClosed = Rc<dyn Fn(curl_socket_t) -> bool>;

/// How many more connections a host may get for transfers that do not count towards its limit.
const MAXIMUM_ADDITIONAL_CONNECTIONS_PER_HOST: c_long = 64;

/// How often libcurl may try a socket that the proxy has closed while it still waits for something on it.
const CLOSED_SOCKET_INTERVAL: Duration = Duration::from_millis(50);

pub struct Multi {
    handle: *mut CURLM,
    callback_state: Box<CallbackState>,
    watches: RefCell<HashMap<curl_socket_t, JoinHandle<()>>>,
    timer: RefCell<Option<JoinHandle<()>>>,
    /// Called with every transfer that libcurl reports as done in one pass, and their results.
    on_done: RefCell<Option<OnDone>>,
    /// Called with the socket of a tunnel that the proxy closed, to end what libcurl would not. Returns whether there
    /// was any of that.
    on_tunnel_closed: RefCell<Option<OnTunnelClosed>>,
    /// See `ConnectionPolicy`.
    idle_timeout: Option<Duration>,
    /// When the connections that nothing uses are to be closed, unless another transfer starts or ends before that.
    idle_deadline: Cell<Option<Instant>>,
    /// Wakes the task that closes them when there is a deadline after there was none.
    idle_deadline_set: Rc<Notify>,
    idle_task: Option<JoinHandle<()>>,
    maximum_connections_per_host: c_long,
    /// How many transfers in this multi handle do not count towards that.
    exempt_transfers: Cell<c_long>,
    this: Weak<Multi>,
}

unsafe extern "C" fn on_socket(
    _: *mut CURL,
    socket: curl_socket_t,
    what: c_int,
    user_data: *mut c_void,
    _: *mut c_void,
) -> c_int {
    // SAFETY: The multi handle passes the callback state that it keeps alive.
    let state = unsafe { &*user_data.cast::<CallbackState>() };
    state.socket_updates.borrow_mut().push((socket, what));
    0
}

/// Gives libcurl a socket that is connected to the proxy, in place of one for the address that it has.
// NB: libcurl calls this in the middle of whatever the multi handle has it do, so this must not call into libcurl, or
//     use any state that its callers may have borrowed.
unsafe extern "C" fn on_open_socket(user_data: *mut c_void, _: c_int, _: *mut c_void) -> curl_socket_t {
    // SAFETY: Every easy handle that has this callback passes the callback state of the multi handle that it is in,
    //         which keeps the state alive. An easy handle only connects while it is in its multi handle.
    let state = unsafe { &*user_data.cast::<CallbackState>() };
    let proxy_socket = state
        .proxy_socket
        .as_deref()
        .expect("this is only called back with a proxy socket");
    match socket::connect_unix(proxy_socket) {
        Ok(socket) => socket::into_raw(socket),
        Err(error) => {
            ak::warnln!("RequestServer: Could not connect to the proxy socket: {error}");
            CURL_SOCKET_BAD
        }
    }
}

/// Keeps libcurl from connecting the socket that `on_open_socket` gave it.
unsafe extern "C" fn on_socket_opened(_: *mut c_void, _: curl_socket_t, _: c_int) -> c_int {
    CURL_SOCKOPT_ALREADY_CONNECTED
}

unsafe extern "C" fn on_close_socket(user_data: *mut c_void, socket: curl_socket_t) -> c_int {
    // SAFETY: Every easy handle in the multi handle passes the callback state that the multi handle keeps alive. Its
    //         connections keep the pointer, and they are all closed by the time the multi handle is cleaned up.
    let state = unsafe { &*user_data.cast::<CallbackState>() };
    state.http2_connections.borrow_mut().remove(&socket);
    // SAFETY: libcurl asks for a socket of its own to be closed, and does not use it after this.
    unsafe { socket::close_raw(socket) };
    0
}

unsafe extern "C" fn on_timeout(_: *mut CURLM, timeout_in_milliseconds: c_long, user_data: *mut c_void) -> c_int {
    // SAFETY: The multi handle passes the callback state that it keeps alive.
    let state = unsafe { &*user_data.cast::<CallbackState>() };
    // NB: A negative timeout means that libcurl wants no timer.
    let deadline = u64::try_from(timeout_in_milliseconds)
        .ok()
        .map(|timeout| Instant::now() + Duration::from_millis(timeout));
    state.deadline.set(deadline);
    if let Some(event_loop_watch) = &state.event_loop_watch {
        event_loop_watch.set_curl_timer_due_at(deadline.map(Instant::into_std));
    }
    state.deadline_changed.notify_one();
    0
}

pub fn error_string(result: c_int) -> String {
    // SAFETY: libcurl returns a string that lives as long as the process for any result.
    unsafe { std::ffi::CStr::from_ptr(curl_easy_strerror(result)) }
        .to_string_lossy()
        .into_owned()
}

/// A list of strings for an option of an easy handle, which is freed when this goes away.
pub struct StringList(*mut curl_slist);

impl StringList {
    pub fn new() -> Self {
        Self(std::ptr::null_mut())
    }

    pub fn is_empty(&self) -> bool {
        self.0.is_null()
    }

    /// Appends a string, unless it has a NUL byte or libcurl is out of memory.
    pub fn append(&mut self, string: impl Into<Vec<u8>>) {
        let Ok(string) = CString::new(string) else {
            return;
        };
        // SAFETY: The list is null or one that libcurl made. libcurl copies the string, and returns the list with it
        //         appended, or null if it is out of memory, which leaves the list as it was.
        let appended_list = unsafe { curl_slist_append(self.0, string.as_ptr()) };
        if !appended_list.is_null() {
            self.0 = appended_list;
        }
    }
}

impl Drop for StringList {
    fn drop(&mut self) {
        // SAFETY: The list is null or one that libcurl made, and nothing uses it after this.
        unsafe { curl_slist_free_all(self.0) };
    }
}

/// An easy handle, which is cleaned up when this goes away.
pub struct Easy {
    handle: NonNull<CURL>,
    /// The lists that options of the handle were given, which libcurl reads for as long as the handle has them.
    lists: RefCell<Vec<StringList>>,
    /// What libcurl hands the handle's SSL context callback, see `set_ssl_context_callback`.
    ssl_context_data: RefCell<Option<Rc<dyn Any>>>,
    /// The request bodies that the handle was given to send, which libcurl reads where they are. A transfer that has
    /// started keeps reading the body that it started with, so none is let go of before the handle.
    request_bodies: RefCell<Vec<Rc<Vec<u8>>>>,
}

impl Easy {
    /// Makes an easy handle, unless libcurl is out of memory.
    pub fn new() -> Option<Self> {
        // SAFETY: libcurl was initialized before the service started.
        let handle = NonNull::new(unsafe { curl_easy_init() })?;
        Some(Self {
            handle,
            lists: RefCell::default(),
            ssl_context_data: RefCell::default(),
            request_bodies: RefCell::default(),
        })
    }

    /// The handle itself, which is what libcurl names a finished transfer by.
    pub fn as_ptr(&self) -> *mut CURL {
        self.handle.as_ptr()
    }

    /// Returns a `CURLcode`, as every setter here does.
    pub fn set_long(&self, option: LongOption, value: c_long) -> c_int {
        // SAFETY: The handle is alive, and the option takes a long.
        unsafe { curl_easy_setopt(self.as_ptr(), option.number(), value) }
    }

    pub fn set_offset(&self, option: OffsetOption, value: curl_off_t) -> c_int {
        // SAFETY: The handle is alive, and the option takes a curl_off_t.
        unsafe { curl_easy_setopt(self.as_ptr(), option.number(), value) }
    }

    pub fn set_string(&self, option: StringOption, string: &[u8]) -> c_int {
        let Ok(string) = CString::new(string) else {
            return CURLE_BAD_FUNCTION_ARGUMENT;
        };
        // SAFETY: The handle is alive, and the option takes a string, which libcurl copies.
        unsafe { curl_easy_setopt(self.as_ptr(), option.number(), string.as_ptr()) }
    }

    /// Sets an option to a string that is a secret, and zeroes the copy that it makes for libcurl.
    pub fn set_secret_string(&self, option: StringOption, string: &[u8]) -> c_int {
        if string.contains(&0) {
            return CURLE_BAD_FUNCTION_ARGUMENT;
        }
        let mut terminated = Vec::with_capacity(string.len() + 1);
        terminated.extend_from_slice(string);
        terminated.push(0);
        // SAFETY: The handle is alive, and the option takes a string, which libcurl copies.
        let result = unsafe { curl_easy_setopt(self.as_ptr(), option.number(), terminated.as_ptr()) };
        for byte in &mut terminated {
            // SAFETY: The byte is valid to write.
            unsafe { std::ptr::write_volatile(byte, 0) };
        }
        result
    }

    /// Sets an option to a list, which the handle keeps for as long as it lives. An empty list sets nothing.
    pub fn set_list(&self, option: ListOption, list: StringList) -> c_int {
        if list.is_empty() {
            return CURLE_OK;
        }
        // SAFETY: The handle is alive, and the option takes a list, which is kept until the handle is cleaned up.
        let result = unsafe { curl_easy_setopt(self.as_ptr(), option.number(), list.0) };
        self.lists.borrow_mut().push(list);
        result
    }

    /// Has libcurl call `callback` with every header line of a response.
    ///
    /// # Safety
    /// `data` must be what `callback` expects, for as long as the handle lives.
    pub unsafe fn set_header_callback(&self, callback: curl_write_callback, data: *const c_void) {
        // SAFETY: The handle is alive, and the options take a callback and a pointer for it.
        unsafe {
            curl_easy_setopt(self.as_ptr(), CURLOPT_HEADERFUNCTION, callback);
            curl_easy_setopt(self.as_ptr(), CURLOPT_HEADERDATA, data);
        }
    }

    /// Has libcurl call `callback` with what arrives of a response body.
    ///
    /// # Safety
    /// `data` must be what `callback` expects, for as long as the handle lives.
    pub unsafe fn set_body_callback(&self, callback: curl_write_callback, data: *const c_void) {
        // SAFETY: The handle is alive, and the options take a callback and a pointer for it.
        unsafe {
            curl_easy_setopt(self.as_ptr(), CURLOPT_WRITEFUNCTION, callback);
            curl_easy_setopt(self.as_ptr(), CURLOPT_WRITEDATA, data);
        }
    }

    /// Has libcurl call `callback` with the progress of the transfer.
    ///
    /// # Safety
    /// `data` must be what `callback` expects, for as long as the handle lives.
    pub unsafe fn set_progress_callback(&self, callback: curl_xferinfo_callback, data: *const c_void) {
        // SAFETY: The handle is alive, and the options take a callback and a pointer for it.
        unsafe {
            curl_easy_setopt(self.as_ptr(), CURLOPT_XFERINFOFUNCTION, callback);
            curl_easy_setopt(self.as_ptr(), CURLOPT_XFERINFODATA, data);
        }
    }

    /// Has libcurl call `callback` each time that it is about to send the request, which it may do more than once.
    ///
    /// # Safety
    /// `data` must be what `callback` expects, for as long as the handle lives.
    pub unsafe fn set_sending_callback(&self, callback: curl_prereq_callback, data: *const c_void) {
        // SAFETY: The handle is alive, and the options take a callback and a pointer for it.
        unsafe {
            curl_easy_setopt(self.as_ptr(), CURLOPT_PREREQFUNCTION, callback);
            curl_easy_setopt(self.as_ptr(), CURLOPT_PREREQDATA, data);
        }
    }

    /// Has libcurl call `callback` with each SSL context that it makes for the handle, and with a pointer to `data`,
    /// or with null if there is none. The handle keeps the data alive.
    ///
    /// # Safety
    /// `callback` must expect a pointer to a `T`, or null.
    pub unsafe fn set_ssl_context_callback<T: 'static>(
        &self,
        callback: curl_ssl_ctx_callback,
        data: Option<Rc<T>>,
    ) -> c_int {
        let pointer = data.as_ref().map_or(std::ptr::null(), Rc::as_ptr);
        // SAFETY: The handle is alive, and the options take a callback and a pointer for it.
        let result = unsafe {
            let result = curl_easy_setopt(self.as_ptr(), CURLOPT_SSL_CTX_FUNCTION, callback);
            if result != CURLE_OK {
                return result;
            }
            curl_easy_setopt(self.as_ptr(), CURLOPT_SSL_CTX_DATA, pointer)
        };
        // NB: A handle that did not take the pointer still has the one before it, so it keeps the data before it too.
        if result == CURLE_OK {
            *self.ssl_context_data.borrow_mut() = data.map(|data| data as Rc<dyn Any>);
        }
        result
    }

    /// Has the handle send a request body, which the handle keeps, as libcurl does not copy it.
    pub fn set_request_body(&self, body: Rc<Vec<u8>>) {
        // SAFETY: The handle is alive. The options take a curl_off_t and a pointer to that many bytes, which are kept
        //         until the handle is cleaned up.
        unsafe {
            curl_easy_setopt(self.as_ptr(), CURLOPT_POSTFIELDSIZE_LARGE, body.len() as curl_off_t);
            curl_easy_setopt(self.as_ptr(), CURLOPT_POSTFIELDS, body.as_ptr());
        }
        self.request_bodies.borrow_mut().push(body);
    }

    pub fn long_info(&self, info: LongInfo) -> Option<c_long> {
        let mut value: c_long = 0;
        // SAFETY: The handle is alive, and the info is written as a long.
        let result = unsafe { curl_easy_getinfo(self.as_ptr(), info.number(), &raw mut value) };
        (result == CURLE_OK).then_some(value)
    }

    pub fn offset_info(&self, info: OffsetInfo) -> Option<curl_off_t> {
        let mut value: curl_off_t = 0;
        // SAFETY: The handle is alive, and the info is written as a curl_off_t.
        let result = unsafe { curl_easy_getinfo(self.as_ptr(), info.number(), &raw mut value) };
        (result == CURLE_OK).then_some(value)
    }

    pub fn string_info(&self, info: StringInfo) -> Option<Vec<u8>> {
        let mut value: *mut core::ffi::c_char = std::ptr::null_mut();
        // SAFETY: The handle is alive, and the info is written as a pointer to a string that libcurl owns.
        let result = unsafe { curl_easy_getinfo(self.as_ptr(), info.number(), &raw mut value) };
        if result != CURLE_OK || value.is_null() {
            return None;
        }
        // SAFETY: The string is NUL-terminated and copied before the handle is used again.
        Some(unsafe { std::ffi::CStr::from_ptr(value) }.to_bytes().to_vec())
    }

    /// Makes another socket for what the handle is connected to, which stays open however long libcurl keeps its own
    /// open.
    pub fn duplicate_active_socket(&self) -> Option<Socket> {
        let socket = self.active_socket()?;
        // SAFETY: libcurl has the socket open for as long as the handle is connected.
        unsafe { socket::duplicate_raw(socket) }.ok()
    }

    /// The socket of the connection that the handle used last, while that connection is open.
    pub fn active_socket(&self) -> Option<curl_socket_t> {
        let mut socket: curl_socket_t = CURL_SOCKET_BAD;
        // SAFETY: The handle is alive, and the info is written as a socket.
        let result = unsafe { curl_easy_getinfo(self.as_ptr(), CURLINFO_ACTIVESOCKET, &raw mut socket) };
        (result == CURLE_OK && socket != CURL_SOCKET_BAD).then_some(socket)
    }

    /// Lets a paused transfer carry on.
    pub fn unpause(&self) {
        // SAFETY: The handle is alive.
        unsafe { curl_easy_pause(self.as_ptr(), CURLPAUSE_CONT) };
    }

    /// Sends bytes over the handle's connection. Returns a `CURLcode` and how many bytes libcurl took.
    pub fn send(&self, bytes: &[u8]) -> (c_int, usize) {
        let mut sent = 0;
        // SAFETY: The handle is alive, and the bytes are as many as is said.
        let result = unsafe { curl_easy_send(self.as_ptr(), bytes.as_ptr().cast(), bytes.len(), &raw mut sent) };
        (result, sent)
    }

    /// Receives bytes from the handle's connection. Returns a `CURLcode` and how many bytes libcurl wrote.
    pub fn receive(&self, buffer: &mut [u8]) -> (c_int, usize) {
        let mut received = 0;
        // SAFETY: The handle is alive, and the buffer is as long as is said.
        let result = unsafe {
            curl_easy_recv(
                self.as_ptr(),
                buffer.as_mut_ptr().cast(),
                buffer.len(),
                &raw mut received,
            )
        };
        (result, received)
    }
}

impl Drop for Easy {
    fn drop(&mut self) {
        // NB: libcurl takes the handle out of its multi handle if it is still in one. The lists, the request bodies and
        //     the data for the SSL context callback go away after the handle, which is the only user of them.
        // SAFETY: The handle is alive, and nothing uses it after this.
        unsafe { curl_easy_cleanup(self.as_ptr()) };
    }
}

/// What libcurl says about itself.
pub fn version_info() -> &'static curl_version_info_data {
    // SAFETY: libcurl returns a description of itself that lives as long as the process.
    unsafe { &*curl_version_info(CURLVERSION_NOW) }
}

impl Multi {
    /// Makes a multi handle, which must be made and used inside a `tokio::task::LocalSet`.
    pub fn new(
        maximum_connections_per_host: c_long,
        event_loop_watch: Option<Rc<EventLoopWatch>>,
        policy: ConnectionPolicy,
    ) -> Option<Rc<Self>> {
        // SAFETY: libcurl was initialized before the service started.
        let handle = unsafe { curl_multi_init() };
        // NB: A multi handle opens a socket pair to wake itself, which fails when the process is out of descriptors.
        if handle.is_null() {
            return None;
        }
        let idle_deadline_set = Rc::<Notify>::default();
        let multi = Rc::new_cyclic(|this| Self {
            handle,
            callback_state: Box::new(CallbackState {
                proxy_socket: policy.proxy_socket,
                event_loop_watch,
                ..CallbackState::default()
            }),
            watches: RefCell::default(),
            timer: RefCell::default(),
            on_done: RefCell::default(),
            on_tunnel_closed: RefCell::default(),
            idle_timeout: policy.idle_timeout,
            idle_deadline: Cell::default(),
            idle_task: policy.idle_timeout.map(|_| {
                let task = Self::close_connections_once_idle(this.clone(), idle_deadline_set.clone());
                tokio::task::spawn_local(task)
            }),
            idle_deadline_set,
            maximum_connections_per_host,
            exempt_transfers: Cell::new(0),
            this: this.clone(),
        });

        let callback_state = (&raw const *multi.callback_state).cast_mut().cast::<c_void>();
        // SAFETY: The options take a callback and a pointer for it, and the callback state outlives the handle.
        unsafe {
            curl_multi_setopt(multi.handle, CURLMOPT_SOCKETFUNCTION, on_socket as curl_socket_callback);
            curl_multi_setopt(multi.handle, CURLMOPT_SOCKETDATA, callback_state);
            curl_multi_setopt(
                multi.handle,
                CURLMOPT_TIMERFUNCTION,
                on_timeout as curl_multi_timer_callback,
            );
            curl_multi_setopt(multi.handle, CURLMOPT_TIMERDATA, callback_state);
            curl_multi_setopt(
                multi.handle,
                CURLMOPT_MAX_HOST_CONNECTIONS,
                maximum_connections_per_host,
            );
        }

        let weak_multi = Rc::downgrade(&multi);
        let deadline_changed = multi.callback_state.deadline_changed.clone();
        *multi.timer.borrow_mut() = Some(tokio::task::spawn_local(async move {
            loop {
                // NB: The task must not keep the multi handle alive while it waits, or the handle and its connections
                //     would never be dropped.
                let Some(deadline) = weak_multi.upgrade().map(|multi| multi.callback_state.deadline.get()) else {
                    return;
                };
                match deadline {
                    None => deadline_changed.notified().await,
                    Some(deadline) => {
                        // OPTIMIZATION: libcurl asks for a timer that is due immediately whenever a transfer is added.
                        //               The runtime keeps time in whole milliseconds and rounds waits up, so sleeping
                        //               would delay every transfer by up to a millisecond. Yield once instead.
                        let is_due = if deadline <= Instant::now() {
                            tokio::task::yield_now().await;
                            weak_multi
                                .upgrade()
                                .is_some_and(|multi| multi.callback_state.deadline.get() == Some(deadline))
                        } else {
                            tokio::time::timeout_at(deadline, deadline_changed.notified())
                                .await
                                .is_err()
                        };
                        if is_due {
                            let Some(multi) = weak_multi.upgrade() else {
                                return;
                            };
                            let state = &multi.callback_state;
                            state.deadline.set(None);
                            if let Some(event_loop_watch) = &state.event_loop_watch {
                                event_loop_watch.curl_timer_fired();
                            }
                            multi.socket_action("multi_socket_action(timeout)", CURL_SOCKET_TIMEOUT, 0);
                        }
                    }
                }
            }
        }));

        Some(multi)
    }

    pub fn set_on_done(&self, on_done: impl Fn(&[(*mut CURL, c_int)]) + 'static) {
        *self.on_done.borrow_mut() = Some(Rc::new(on_done));
    }

    /// Only a multi handle with a proxy socket calls this back.
    pub fn set_on_tunnel_closed(&self, on_tunnel_closed: impl Fn(curl_socket_t) -> bool + 'static) {
        *self.on_tunnel_closed.borrow_mut() = Some(Rc::new(on_tunnel_closed));
    }

    /// Has an easy handle make every connection to the proxy socket, and have the proxy tunnel each to where it goes.
    fn connect_through_proxy_socket(&self, easy: &Easy) {
        let callback_state = (&raw const *self.callback_state).cast_mut().cast::<c_void>();
        // SAFETY: The handle is alive, and the options take callbacks and a pointer for the first of them. That one is
        //         only called while the easy handle is in the multi handle, which the callback state outlives.
        let socket_results = unsafe {
            [
                curl_easy_setopt(
                    easy.as_ptr(),
                    CURLOPT_OPENSOCKETFUNCTION,
                    on_open_socket as curl_opensocket_callback,
                ),
                curl_easy_setopt(easy.as_ptr(), CURLOPT_OPENSOCKETDATA, callback_state),
                curl_easy_setopt(
                    easy.as_ptr(),
                    CURLOPT_SOCKOPTFUNCTION,
                    on_socket_opened as curl_sockopt_callback,
                ),
            ]
        };
        let proxy_results = [
            // NB: The proxy only takes tunnels, while libcurl would send it a plain HTTP request as it is.
            easy.set_long(CURLOPT_HTTPPROXYTUNNEL, 1),
            easy.set_long(CURLOPT_PROXYAUTH, CURLAUTH_BASIC),
            // NB: Unless this is set, libcurl goes by the environment for the hosts that it uses no proxy for.
            easy.set_string(CURLOPT_NOPROXY, b""),
            easy.set_long(CURLOPT_SUPPRESS_CONNECT_HEADERS, 1),
        ];
        assert!(
            socket_results
                .iter()
                .chain(&proxy_results)
                .all(|&result| result == CURLE_OK),
            "libcurl takes what keeps connections on the proxy socket"
        );
    }

    /// Starts the transfer of an easy handle.
    pub fn add(&self, easy: &Easy) {
        if self.callback_state.proxy_socket.is_some() {
            self.connect_through_proxy_socket(easy);
        }

        let callback_state = (&raw const *self.callback_state).cast_mut().cast::<c_void>();
        // SAFETY: Both handles are alive. A connection that the transfer opens keeps the callback and its pointer, and
        //         the callback state outlives every connection of the multi handle.
        let result = unsafe {
            curl_easy_setopt(
                easy.as_ptr(),
                CURLOPT_CLOSESOCKETFUNCTION,
                on_close_socket as curl_closesocket_callback,
            );
            curl_easy_setopt(easy.as_ptr(), CURLOPT_CLOSESOCKETDATA, callback_state);
            curl_multi_add_handle(self.handle, easy.as_ptr())
        };
        assert_eq!(result, CURLM_OK, "libcurl adds an easy handle");
        self.note_transfer_started_or_ended();
        self.update_watches();
    }

    /// Removes an easy handle, whether its transfer is done or not.
    // NB: Neither this nor `add` reports finished transfers, as the caller may be in the middle of handling one. They
    //     are reported the next time libcurl runs.
    pub fn remove(&self, easy: &Easy) {
        // SAFETY: Both handles are alive.
        let result = unsafe { curl_multi_remove_handle(self.handle, easy.as_ptr()) };
        assert_eq!(result, CURLM_OK, "libcurl removes an easy handle");
        self.note_transfer_started_or_ended();
        self.update_watches();
    }

    /// Has more transfers in this multi handle, or fewer, not count towards the connections that a host gets.
    // NB: libcurl counts every connection to a host, so the host gets as many more. That is up to a limit, as a site
    //     decides how many of its requests are left behind.
    pub fn change_exempt_transfers(&self, change: c_long) {
        self.exempt_transfers.set(self.exempt_transfers.get() + change);
        let additional_connections = self.exempt_transfers.get().min(MAXIMUM_ADDITIONAL_CONNECTIONS_PER_HOST);
        // SAFETY: The handle is alive, and the option takes a long.
        unsafe {
            curl_multi_setopt(
                self.handle,
                CURLMOPT_MAX_HOST_CONNECTIONS,
                self.maximum_connections_per_host + additional_connections,
            );
        }
        // NB: libcurl has the transfers that wait for a connection try again when another one leaves the multi handle,
        //     and not when the limit changes.
        if change > 0
            && let Some(easy) = Easy::new()
        {
            self.add(&easy);
            self.remove(&easy);
        }
    }

    /// Notes that the transfer of an easy handle in this multi handle is over an HTTP/2 connection to an origin.
    pub fn note_http2_connection(&self, easy: &Easy, host: &str, port: u16) {
        let Some(socket) = easy.active_socket() else {
            return;
        };
        self.callback_state
            .http2_connections
            .borrow_mut()
            .insert(socket, (host.to_owned(), port));
    }

    /// Whether the pool of this multi handle has an HTTP/2 connection open to an origin.
    ///
    /// NB: libcurl does not tell when a connection can no longer take requests, such as after a GOAWAY. Such a
    ///     connection counts until its socket closes, so a request in the meantime connects to the origin anew rather
    ///     than going to the alternative.
    pub fn has_http2_connection(&self, host: &str, port: u16) -> bool {
        self.callback_state
            .http2_connections
            .borrow()
            .values()
            .any(|(connection_host, connection_port)| connection_host == host && *connection_port == port)
    }

    /// Puts off closing the connections that nothing uses.
    // NB: The callers may be in the middle of anything, so this leaves all of the work to the task.
    fn note_transfer_started_or_ended(&self) {
        let Some(idle_timeout) = self.idle_timeout else {
            return;
        };
        let previous_deadline = self.idle_deadline.replace(Some(Instant::now() + idle_timeout));
        // OPTIMIZATION: The task looks at the deadline again when the previous one is over, so it need not wake up for
        //               every transfer.
        if previous_deadline.is_none() {
            self.idle_deadline_set.notify_one();
        }
    }

    async fn close_connections_once_idle(multi: Weak<Multi>, deadline_set: Rc<Notify>) {
        loop {
            // NB: As the timer task, this must not keep the multi handle alive while it waits.
            let Some(deadline) = multi.upgrade().map(|multi| multi.idle_deadline.get()) else {
                return;
            };
            match deadline {
                None => deadline_set.notified().await,
                Some(deadline) if deadline > Instant::now() => tokio::time::sleep_until(deadline).await,
                Some(_) => {
                    let Some(multi) = multi.upgrade() else {
                        return;
                    };
                    // NB: Closing the connections may end transfers, which sets the next deadline.
                    multi.idle_deadline.set(None);
                    multi.close_idle_connections();
                }
            }
        }
    }

    /// Closes the connections that no transfer uses. The others take no more transfers, but stay open after their last
    /// one until this is called again.
    // NB: This may finish transfers, so the caller must not have borrowed anything that handling those needs, such as a
    //     request.
    pub fn close_idle_connections(&self) {
        // SAFETY: The handle is alive, and the option takes a long.
        let result = unsafe { curl_multi_setopt(self.handle, CURLMOPT_NETWORK_CHANGED, CURLMNWC_CLEAR_CONNS) };
        if result != CURLM_OK {
            static WARN: Once = Once::new();
            WARN.call_once(|| ak::warnln!("RequestServer: This libcurl cannot be told to close idle connections"));
            return;
        }

        // NB: Without this, libcurl would wait forever for the goodbye of a TLS server that no longer answers. With it,
        //     libcurl gives up on that after two seconds. So it would with curl_multi_perform(), but that names no sockets
        //     to watch, while it does start transfers that are ready to connect.
        self.socket_action("multi_socket_action(close idle)", CURL_SOCKET_TIMEOUT, 0);
    }

    /// Acts on what libcurl told its callbacks during a call that did not go through the multi handle, such as
    /// unpausing a transfer.
    pub fn after_libcurl_ran(&self) {
        self.update_watches();
        self.report_done_transfers();
    }

    fn note_event_tick(&self, label: &'static str) {
        if let Some(event_loop_watch) = &self.callback_state.event_loop_watch {
            event_loop_watch.note_event_tick(label);
        }
    }

    fn socket_action(&self, label: &str, socket: curl_socket_t, event_bitmask: c_int) {
        let mut running_handles = 0;
        let running_handles = &raw mut running_handles;
        // SAFETY: The multi handle is alive, and `running_handles` is a place to write to.
        let call = || unsafe { curl_multi_socket_action(self.handle, socket, event_bitmask, running_handles) };
        let result = match &self.callback_state.event_loop_watch {
            Some(event_loop_watch) => event_loop_watch.time_curl_call(label, call),
            None => call(),
        };
        assert_eq!(result, CURLM_OK, "libcurl acts on a socket");
        self.after_libcurl_ran();
    }

    fn update_watches(&self) {
        // NB: libcurl may close a socket and open another with the same number before it returns, so only its last
        //     update for a given number applies, and it describes the socket that has that number now.
        let updates = std::mem::take(&mut *self.callback_state.socket_updates.borrow_mut());
        for (index, &(socket, what)) in updates.iter().enumerate() {
            if updates[index + 1..]
                .iter()
                .any(|&(later_socket, _)| later_socket == socket)
            {
                continue;
            }
            if let Some(watch) = self.watches.borrow_mut().remove(&socket) {
                watch.abort();
            }
            let interest = match what {
                CURL_POLL_IN => Interest::READABLE,
                CURL_POLL_OUT => Interest::WRITABLE,
                CURL_POLL_INOUT => Interest::READABLE | Interest::WRITABLE,
                _ => continue,
            };
            // NB: The watch gets a duplicate of the socket, so that what it has registered with the runtime stays open
            //     until the watch itself is done, whenever libcurl closes its own.
            // SAFETY: libcurl asks for a socket to be watched while it has the socket open.
            let Ok(socket_to_watch) = (unsafe { socket::duplicate_raw(socket) }) else {
                continue;
            };
            let watch = tokio::task::spawn_local(Self::watch(self.this.clone(), socket, socket_to_watch, interest));
            self.watches.borrow_mut().insert(socket, watch);
        }
    }

    async fn watch(multi: Weak<Multi>, socket: curl_socket_t, socket_to_watch: Socket, interest: Interest) {
        let Ok(watched_socket) = WatchedSocket::new(socket_to_watch, interest) else {
            return;
        };

        // How many calls in a row did nothing about a socket that the proxy has closed.
        let mut idle_calls = 0;
        loop {
            let Ok(readiness) = watched_socket.ready(interest).await else {
                return;
            };
            let ready = readiness.ready();

            let Some(multi) = multi.upgrade() else {
                return;
            };
            // NB: libcurl does not notice when a tunnel for HTTP/3 is at its end, and tries the socket over and over
            //     until it runs into a timeout. If the tunnel broke off, one of the requests in it gets the error, and
            //     the others are left with an end like that. So once libcurl had two calls to take what arrived last,
            //     whatever is still in the tunnel ends here.
            // NB: libcurl may have closed the socket in the last call, and opened another one with the same number. This
            //     task was aborted then, and ended where it yields or sleeps below. The await above would not have
            //     stopped it, as it returns at once for a socket that is closed.
            let is_closed =
                multi.callback_state.proxy_socket.is_some() && (ready.is_read_closed() || ready.is_write_closed());
            if is_closed && idle_calls >= 2 && multi.tunnel_closed(socket) {
                drop(multi);
                tokio::task::yield_now().await;
                continue;
            }

            let mut event_bitmask = 0;
            if ready.is_readable() || ready.is_read_closed() {
                event_bitmask |= CURL_CSELECT_IN;
            }
            if ready.is_writable() || ready.is_write_closed() {
                event_bitmask |= CURL_CSELECT_OUT;
            }
            if ready.is_error() {
                event_bitmask |= CURL_CSELECT_ERR;
            }
            let unread_byte_count = is_closed.then(|| socket::unread_byte_count(&watched_socket.socket()));
            // NB: If libcurl stops watching the socket during this call, the task is aborted at its next await.
            multi.note_event_tick("curl-socket-ready");
            multi.socket_action("multi_socket_action(socket)", socket, event_bitmask);
            drop(multi);

            let is_idle_call =
                unread_byte_count.is_some_and(|count| count == socket::unread_byte_count(&watched_socket.socket()));
            idle_calls = if is_idle_call { idle_calls + 1 } else { 0 };

            // NB: The runtime reports readiness once per change, but libcurl expects to be called for as long as the
            //     socket is ready, so the readiness is only cleared once the socket really is not ready anymore.
            if idle_calls > 2 {
                // NB: Nothing more happens on the socket, but libcurl waits for two seconds to be able to say goodbye on
                //     it before it closes a connection for HTTP/3.
                tokio::time::sleep(CLOSED_SOCKET_INTERVAL).await;
            } else if socket::is_ready(&watched_socket.socket(), interest) {
                tokio::task::yield_now().await;
            } else {
                readiness.clear();
            }
        }
    }

    /// Tells whoever has transfers over a tunnel that the proxy closed it. Returns whether that ended any of them.
    fn tunnel_closed(&self, socket: curl_socket_t) -> bool {
        let on_tunnel_closed = self.on_tunnel_closed.borrow().clone();
        on_tunnel_closed.is_some_and(|on_tunnel_closed| on_tunnel_closed(socket))
    }

    fn report_done_transfers(&self) {
        self.note_event_tick("check-active-requests");
        let mut done = Vec::new();
        loop {
            let mut messages_in_queue = 0;
            // SAFETY: The multi handle is alive, and `messages_in_queue` is a place to write to.
            let message = unsafe { curl_multi_info_read(self.handle, &raw mut messages_in_queue) };
            if message.is_null() {
                break;
            }
            // SAFETY: libcurl returned a message, which stays valid until the next call into the multi handle. A
            //         message that says a transfer is done holds its result.
            unsafe {
                if (*message).msg == CURLMSG_DONE {
                    done.push(((*message).easy_handle, (*message).data.result));
                }
            }
        }

        if done.is_empty() {
            return;
        }
        // NB: The easy handles can stay in the multi handle for long, but their connections are free from now on.
        self.note_transfer_started_or_ended();
        let Some(on_done) = self.on_done.borrow().clone() else {
            return;
        };
        on_done(&done);
    }
}

impl Drop for Multi {
    fn drop(&mut self) {
        if let Some(timer) = self.timer.borrow_mut().take() {
            timer.abort();
        }
        if let Some(idle_task) = &self.idle_task {
            idle_task.abort();
        }
        for (_, watch) in self.watches.borrow_mut().drain() {
            watch.abort();
        }
        // SAFETY: The handle is alive, and nothing uses it after this.
        unsafe { curl_multi_cleanup(self.handle) };
    }
}
