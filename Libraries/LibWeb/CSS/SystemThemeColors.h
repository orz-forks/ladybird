/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <LibGfx/Forward.h>
#include <LibWeb/Export.h>

namespace Web::CSS {

// SystemColor::use_system_theme, and the same colors for the style engine. Style computed before keeps its colors until
// it is computed again.
WEB_API void use_system_theme_colors(Gfx::Palette const&);

}
