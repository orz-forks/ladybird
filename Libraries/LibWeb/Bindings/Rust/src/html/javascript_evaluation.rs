/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! The JavaScript that the embedder of a view evaluates in a document, which HTML/Scripting/JavaScriptEvaluation.h
//! describes for C++.

use core::ffi::c_void;
use core::ptr::NonNull;

use ak::Utf16String;
use libjs_rust::api::NAMES;
use libjs_rust::api::{EmbedderClass, EmbedderValue, Promise, Root, Trace, Value, Vm, utf16_formatted};

use crate::bindings::cpp_cell::{CppCell, LentCppCell, cpp_class};
use crate::bindings::global_object::CppWindow;
use crate::bindings::interface::{with_temporary_execution_context, with_temporary_execution_context_and_callbacks};
use crate::bindings::world::{self, StoredPromise};
use crate::html::running_scripts::run_a_classic_script;
use crate::webdriver::json::{ErrorSlot, JsonBuilder, JsonCloneSteps, Session, json_clone_steps};
use crate::webidl::dom_exception::AnyDOMException;

unsafe extern "C" {
    /// Runs the steps that take what an evaluation came to with the JSON clone of its value, which LibWeb makes by
    /// running the JSON clone steps given the context.
    fn web_html_javascript_evaluation_gave_a_value(
        on_evaluated: *mut c_void,
        context: *mut c_void,
        steps: JsonCloneSteps,
    );

    /// Runs the steps that take what an evaluation came to with the description of what it threw, a raw
    /// AK::Utf16String that the callee takes over.
    fn web_html_javascript_evaluation_threw(on_evaluated: *mut c_void, description: usize);

    /// Runs the steps that take what an evaluation came to without anything, as its document went away.
    fn web_html_javascript_evaluation_lost_its_document(on_evaluated: *mut c_void);
}

/// An evaluation in the document of a Window, which the reactions to a promise that it gave share.
#[derive(Trace)]
struct JavaScriptEvaluation {
    window: CppWindow,
    on_evaluated: CppCell,
}

static JAVASCRIPT_EVALUATION_CLASS: EmbedderClass<JavaScriptEvaluation> = EmbedderClass::new("JavaScriptEvaluation");

impl EmbedderValue for JavaScriptEvaluation {
    const CLASS: &'static EmbedderClass<Self> = &JAVASCRIPT_EVALUATION_CLASS;
}

impl JavaScriptEvaluation {
    fn gave(&self, vm: &Vm, value: Value) {
        let Some(browsing_context) = self.window.browsing_context() else {
            // SAFETY: The evaluation keeps the steps alive.
            unsafe { web_html_javascript_evaluation_lost_its_document(self.on_evaluated.as_ptr()) };
            return;
        };
        let value = Root::new(vm, value);
        let mut steps = |builder: &JsonBuilder, error: &ErrorSlot| {
            // SAFETY: The browsing context is live, and outlives the session.
            let mut session = unsafe { Session::new(vm, browsing_context.as_ptr(), error) };
            session.json_clone(builder, value.value()).is_ok()
        };
        let (context, steps) = json_clone_steps(&mut steps);
        // SAFETY: The evaluation keeps the steps alive, and the context outlives the call.
        unsafe { web_html_javascript_evaluation_gave_a_value(self.on_evaluated.as_ptr(), context, steps) };
    }

    fn threw(&self, vm: &Vm, exception: Value) {
        let description = describe_exception(vm, exception);
        // SAFETY: The evaluation keeps the steps alive, and LibWeb takes over the description.
        unsafe { web_html_javascript_evaluation_threw(self.on_evaluated.as_ptr(), description.into_raw()) };
    }
}

/// What a script threw, or a promise was rejected with, as a person would read it. The JSON clone of an Error is an
/// empty object.
/// NB: Whatever the script threw must not get to run here, so this reads no accessor.
fn describe_exception(vm: &Vm, exception: Value) -> Utf16String {
    if let Some(dom_exception) = AnyDOMException::of_value(exception) {
        return utf16_formatted("{}: {}", &[dom_exception.name_string(), dom_exception.message_string()]);
    }
    if exception.is_object() && exception.as_object().error_data().is_some() {
        let error = exception.as_object();
        let name = error.get_without_side_effects(vm, &NAMES.name);
        let message = error.get_without_side_effects(vm, &NAMES.message);
        if !name.is_accessor() && !message.is_accessor() {
            return utf16_formatted(
                "{}: {}",
                &[
                    &name.to_utf16_string_without_side_effects(),
                    &message.to_utf16_string_without_side_effects(),
                ],
            );
        }
    }
    exception.to_utf16_string_without_side_effects()
}

/// Runs the HTML::ClassicScript of the document of the Window, and then the steps that take what it came to once: with
/// its completion value, or with what a promise that it is settles to.
#[unsafe(no_mangle)]
pub extern "C" fn web_html_evaluate_javascript(
    window: &LentCppCell<cpp_class::Window>,
    script: NonNull<c_void>,
    on_evaluated: &LentCppCell<cpp_class::Cell>,
) {
    let vm = window.vm();
    let window = CppWindow::from_lent(window);
    let realm = window.realm();
    let evaluation = JAVASCRIPT_EVALUATION_CLASS.allocate(vm, |_| JavaScriptEvaluation {
        window,
        on_evaluated: CppCell::from_lent(on_evaluated),
    });

    let value = match run_a_classic_script(vm, script, true, None) {
        Ok(value) => Root::new(vm, value),
        Err(throw) => return evaluation.threw(vm, throw.value()),
    };

    if !value.value().is_object() || value.value().as_object().downcast::<Promise>().is_none() {
        with_temporary_execution_context(realm, || evaluation.gave(vm, value.value()));
        return;
    }

    // AD-HOC: An execution context is required for Promise creation hooks.
    with_temporary_execution_context_and_callbacks(realm, || {
        StoredPromise::create_resolved(vm, realm, value.value()).react(
            vm,
            evaluation,
            Some(|cx, evaluation, value| {
                evaluation.gave(cx.vm(), value.raw());
                Ok(world::Value::UNDEFINED)
            }),
            Some(|cx, evaluation, reason| {
                evaluation.threw(cx.vm(), reason.raw());
                Ok(world::Value::UNDEFINED)
            }),
        );
    });
}
