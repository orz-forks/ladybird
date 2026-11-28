/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <LibGC/Heap.h>
#include <LibWeb/DOM/Document.h>
#include <LibWeb/HTML/BrowsingContext.h>
#include <LibWeb/HTML/Window.h>
#include <LibWeb/Internals/Parasol.h>
#include <LibWeb/Page/Page.h>
#include <LibWeb/WebDriver/JSON.h>

namespace Web::Internals {

GC_DEFINE_ALLOCATOR(Parasol);

GC::Ref<Parasol> Parasol::create(HTML::Window& window)
{
    return GC::Heap::the().allocate<Parasol>(window);
}

Parasol::Parasol(HTML::Window& window)
    : InternalsBase(window)
{
}

Parasol::~Parasol() = default;

WebIDL::ExceptionOr<void> Parasol::post_message(JS::Value data)
{
    auto& document = window().associated_document();
    auto browsing_context = document.browsing_context();
    if (!browsing_context)
        return {};

    auto json = WebDriver::json_clone(*browsing_context, data);
    if (json.is_error())
        return WebIDL::SimpleException { WebIDL::SimpleExceptionType::TypeError, "The message cannot be serialized as JSON"_utf16 };
    if (json.value().serialized().byte_count() > MESSAGE_LIMIT)
        return WebIDL::SimpleException { WebIDL::SimpleExceptionType::RangeError, "The message is larger than 1 MiB as JSON"_utf16 };

    page().client().page_did_post_parasol_message(document, json.release_value());
    return {};
}

}
