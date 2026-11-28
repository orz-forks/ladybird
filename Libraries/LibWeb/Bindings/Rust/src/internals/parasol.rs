/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! Parasol, the interface through which the top-level documents of some origins post messages to the embedder of their
//! view.

use core::ffi::c_void;

use libjs_rust::api::{DEFAULT_ATTRIBUTES, PropertyKey, Root, Trace, Value};

use crate::bindings::cpp_cell::{LentCppCell, cpp_class};
use crate::bindings::global_object::CppWindow;
use crate::bindings::interface::{Wrappable, allocate, wrap};
use crate::bindings::world::{self, BrandedCallContext, with_call_context};
use crate::bindings::{Exception, WebIdlResult};
use crate::webdriver::json::{ErrorSlot, JsonBuilder, JsonCloneSteps, Session, json_clone_steps};

/// What came of posting a message, Internals::PostMessageOutcome in Libraries/LibWeb/Internals/Parasol.cpp.
#[allow(dead_code, reason = "C++ constructs the outcomes")]
#[repr(u8)]
enum PostMessageOutcome {
    Posted,
    NotSerializable,
    TooLarge,
}

unsafe extern "C" {
    /// Posts the message of the associated Document of the Window to the embedder of its view, as the JSON that LibWeb
    /// makes by running the JSON clone steps given the context.
    fn web_internals_post_parasol_message(
        window: *mut c_void,
        context: *mut c_void,
        steps: JsonCloneSteps,
    ) -> PostMessageOutcome;
}

#[derive(Trace)]
pub(crate) struct Parasol {
    window: CppWindow,
}

impl Wrappable for Parasol {}

impl Parasol {
    pub(crate) fn post_message<'w>(&self, cx: &BrandedCallContext<'w>, data: world::Value<'w>) -> WebIdlResult<()> {
        let Some(browsing_context) = self.window.browsing_context() else {
            return Ok(());
        };

        let vm = cx.vm();
        let data = Root::new(vm, data.raw());
        let mut steps = |builder: &JsonBuilder, error: &ErrorSlot| {
            // SAFETY: The browsing context is live, and outlives the session.
            let mut session = unsafe { Session::new(vm, browsing_context.as_ptr(), error) };
            session.json_clone(builder, data.value()).is_ok()
        };
        let (context, steps) = json_clone_steps(&mut steps);
        // SAFETY: The Window is live, and the context outlives the call.
        match unsafe { web_internals_post_parasol_message(self.window.as_ptr(), context, steps) } {
            PostMessageOutcome::Posted => Ok(()),
            PostMessageOutcome::NotSerializable => {
                Err(Exception::type_error("The message cannot be serialized as JSON"))
            }
            PostMessageOutcome::TooLarge => Err(Exception::range_error("The message is larger than 1 MiB as JSON")),
        }
    }
}

/// The property of the window through which its page reaches its Parasol.
fn parasol_property() -> PropertyKey {
    PropertyKey::from_utf8("parasol")
}

#[unsafe(no_mangle)]
pub extern "C" fn web_internals_install_parasol(window: &LentCppCell<cpp_class::Window>) {
    let vm = window.vm();
    let window = CppWindow::from_lent(window);
    let realm = window.realm();
    let parasol = allocate(vm, |_| Parasol { window });
    let wrapper = with_call_context(vm, realm, |cx| wrap(cx, parasol));
    realm.global_object().define_direct_property(
        vm,
        &parasol_property(),
        Value::from_object(wrapper),
        DEFAULT_ATTRIBUTES,
    );
}

#[unsafe(no_mangle)]
pub extern "C" fn web_internals_uninstall_parasol(window: &LentCppCell<cpp_class::Window>) {
    let vm = window.vm();
    let realm = CppWindow::from_lent(window).realm();
    let _ = realm.global_object().internal_delete(vm, &parasol_property());
}
