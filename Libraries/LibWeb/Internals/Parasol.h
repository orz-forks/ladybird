/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <LibWeb/Export.h>
#include <LibWeb/Forward.h>

namespace Web::Internals {

// NB: Exposes a Parasol as the parasol property of the window of the document, in its main world, or removes it. The
//     page of a top-level document that has one may post messages to the embedder of its view.
WEB_API void install_parasol(DOM::Document&);
WEB_API void uninstall_parasol(DOM::Document&);

}
