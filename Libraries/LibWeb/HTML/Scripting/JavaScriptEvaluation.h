/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/JsonValue.h>
#include <AK/Optional.h>
#include <AK/String.h>
#include <AK/Utf16String.h>
#include <LibGC/Function.h>
#include <LibWeb/Export.h>
#include <LibWeb/Forward.h>

namespace Web::HTML {

// The steps that take what an evaluation came to: a value, or an error as a person would read it, or neither if the
// document went away.
using OnJavaScriptEvaluated = GC::Function<void(Optional<JsonValue> value, Optional<String> error)>;

// Runs the source as a classic script of the document for the embedder of its view, and then the steps once with the
// completion value as JSON, or with what a promise that it is settles to. The steps never run for a promise that never
// settles.
// NB: The Rust bindings evaluate it, in Bindings/Rust/src/html/javascript_evaluation.rs.
WEB_API void evaluate_javascript(DOM::Document&, Utf16String source, GC::Ref<OnJavaScriptEvaluated>);

}
