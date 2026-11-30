/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Array.h>
#include <LibGfx/Palette.h>
#include <LibWeb/CSS/SystemThemeColors.h>
#include <LibWeb/StyleValueRustFFI.h>
#include <LibWebCommon/CSS/SystemColor.h>

namespace Web::CSS {

void use_system_theme_colors(Gfx::Palette const& palette)
{
    SystemColor::use_system_theme(palette);

    static constexpr size_t count = to_underlying(Gfx::CSSSystemColor::__Count);
    Array<u32, count> light {};
    Array<u32, count> dark {};
    Array<bool, count> given {};
    for (size_t index = 0; index < count; ++index) {
        auto color = static_cast<Gfx::CSSSystemColor>(index);
        auto light_color = palette.css_system_color(color, false);
        given[index] = light_color.has_value();
        light[index] = light_color.value_or(Color::Transparent).value();
        dark[index] = palette.css_system_color(color, true).value_or(Color::Transparent).value();
    }
    StyleValueFFI::rust_css_set_system_colors(light.data(), dark.data(), given.data(), count);
}

}
