/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <LibWeb/DOM/Document.h>
#include <LibWeb/HTML/Window.h>
#include <LibWeb/Internals/Parasol.h>
#include <LibWeb/Page/Page.h>
#include <LibWeb/WebDriver/JSON.h>

namespace Web::Internals {

// NB: Bindings/Rust/src/internals/parasol.rs names the outcomes too.
enum class PostMessageOutcome : u8 {
    Posted,
    NotSerializable,
    TooLarge,
};

// The most a message may take as JSON.
static constexpr size_t MESSAGE_LIMIT = 1 * MiB;

extern "C" {
// Implemented in Bindings/Rust/src/internals/parasol.rs.
void web_internals_install_parasol(HTML::Window&);
void web_internals_uninstall_parasol(HTML::Window&);

// Called by Bindings/Rust/src/internals/parasol.rs.
PostMessageOutcome web_internals_post_parasol_message(HTML::Window&, void* context, WebDriver::JSONCloneSteps);
}

void install_parasol(DOM::Document& document)
{
    web_internals_install_parasol(*document.window());
}

void uninstall_parasol(DOM::Document& document)
{
    web_internals_uninstall_parasol(*document.window());
}

PostMessageOutcome web_internals_post_parasol_message(HTML::Window& window, void* context, WebDriver::JSONCloneSteps steps)
{
    auto& document = window.associated_document();
    auto json = WebDriver::json_clone(context, steps);
    if (json.is_error())
        return PostMessageOutcome::NotSerializable;
    if (json.value().serialized().byte_count() > MESSAGE_LIMIT)
        return PostMessageOutcome::TooLarge;

    document.page().client().page_did_post_parasol_message(document, json.release_value());
    return PostMessageOutcome::Posted;
}

}
