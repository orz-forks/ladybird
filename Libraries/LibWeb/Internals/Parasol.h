/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <LibJS/Runtime/Value.h>
#include <LibWeb/Export.h>
#include <LibWeb/Internals/InternalsBase.h>
#include <LibWeb/WebIDL/ExceptionOr.h>

namespace Web::Internals {

// The `parasol` object of a top-level document whose page may post messages to the embedder of its view.
class WEB_API Parasol final : public InternalsBase {
    WEB_WRAPPABLE(Parasol, InternalsBase);
    GC_DECLARE_ALLOCATOR(Parasol);

public:
    // The most a message may take as JSON.
    static constexpr size_t MESSAGE_LIMIT = 1 * MiB;

    static GC::Ref<Parasol> create(HTML::Window&);

    virtual ~Parasol() override;

    WebIDL::ExceptionOr<void> post_message(JS::Value data);

private:
    explicit Parasol(HTML::Window&);
};

}
