/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <LibWeb/DOM/Document.h>
#include <LibWeb/HTML/Scripting/ClassicScript.h>
#include <LibWeb/HTML/Scripting/Environments.h>
#include <LibWeb/HTML/Scripting/JavaScriptEvaluation.h>
#include <LibWeb/HTML/Window.h>
#include <LibWeb/WebDriver/JSON.h>

namespace Web::HTML {

extern "C" {
// Defined in Bindings/Rust/src/html/javascript_evaluation.rs.
void web_html_evaluate_javascript(Window&, ClassicScript&, OnJavaScriptEvaluated&);

// Called by Bindings/Rust/src/html/javascript_evaluation.rs.
void web_html_javascript_evaluation_gave_a_value(OnJavaScriptEvaluated&, void* context, WebDriver::JSONCloneSteps);
void web_html_javascript_evaluation_threw(OnJavaScriptEvaluated&, FlatPtr description);
void web_html_javascript_evaluation_lost_its_document(OnJavaScriptEvaluated&);
}

void web_html_javascript_evaluation_gave_a_value(OnJavaScriptEvaluated& on_evaluated, void* context, WebDriver::JSONCloneSteps steps)
{
    auto json = WebDriver::json_clone(context, steps);
    if (json.is_error()) {
        on_evaluated.function()({}, MUST(String::formatted("The result cannot be serialized as JSON: {}", json.error().message)));
        return;
    }
    on_evaluated.function()(json.release_value(), {});
}

void web_html_javascript_evaluation_threw(OnJavaScriptEvaluated& on_evaluated, FlatPtr description)
{
    on_evaluated.function()({}, Utf16String::adopt_raw(description).to_utf8());
}

void web_html_javascript_evaluation_lost_its_document(OnJavaScriptEvaluated& on_evaluated)
{
    on_evaluated.function()({}, {});
}

void evaluate_javascript(DOM::Document& document, Utf16String source, GC::Ref<OnJavaScriptEvaluated> on_evaluated)
{
    auto& settings = document.relevant_settings_object();
    auto script = ClassicScript::create("(parasol evaluate)", move(source), settings, settings.api_base_url());
    web_html_evaluate_javascript(*document.window(), *script, *on_evaluated);
}

}
