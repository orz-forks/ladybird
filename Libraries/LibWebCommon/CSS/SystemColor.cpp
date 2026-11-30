/*
 * Copyright (c) 2023, Sam Atkins <atkinssj@serenityos.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Atomic.h>
#include <LibGfx/Palette.h>
#include <LibWebCommon/CSS/SystemColor.h>

namespace Web::CSS::SystemColor {

static constexpr size_t css_system_color_count = to_underlying(Gfx::CSSSystemColor::__Count);
static constexpr u64 given_by_theme = 1ull << 32;

// NB: Painting reads these on other threads than the one a new theme arrives on. Each entry is one atomic, the color
//     in its low 32 bits and given_by_theme above them, so that no reader sees a color without its flag.
static Atomic<u64> s_theme_colors[2][css_system_color_count];
static Atomic<bool> s_theme_is_dark { false };

void use_system_theme(Gfx::Palette const& palette)
{
    for (size_t index = 0; index < css_system_color_count; ++index) {
        for (size_t dark = 0; dark < 2; ++dark) {
            auto color = palette.css_system_color(static_cast<Gfx::CSSSystemColor>(index), dark == 1);
            s_theme_colors[dark][index].store(color.has_value() ? given_by_theme | color->value() : 0);
        }
    }
    s_theme_is_dark.store(palette.is_dark());
}

static Optional<Color> from_theme(Gfx::CSSSystemColor color, PreferredColorScheme scheme)
{
    auto dark = scheme == PreferredColorScheme::Dark || (scheme == PreferredColorScheme::Auto && s_theme_is_dark.load());
    auto entry = s_theme_colors[dark ? 1 : 0][to_underlying(color)].load();
    if (!(entry & given_by_theme))
        return {};
    return Color::from_bgra(static_cast<u32>(entry));
}

Color accent_color(PreferredColorScheme scheme)
{
    if (auto color = from_theme(Gfx::CSSSystemColor::AccentColor, scheme); color.has_value())
        return *color;
    return Color(61, 174, 233);
}

Color accent_color_text(PreferredColorScheme scheme)
{
    if (auto color = from_theme(Gfx::CSSSystemColor::AccentColorText, scheme); color.has_value())
        return *color;
    return Color(0, 0, 0);
}

Color active_text(PreferredColorScheme scheme)
{
    if (auto color = from_theme(Gfx::CSSSystemColor::ActiveText, scheme); color.has_value())
        return *color;
    if (scheme == PreferredColorScheme::Dark) {
        return Color(213, 97, 82);
    }
    return Color(255, 0, 0);
}

Color button_border(PreferredColorScheme scheme)
{
    if (auto color = from_theme(Gfx::CSSSystemColor::ButtonBorder, scheme); color.has_value())
        return *color;
    if (scheme == PreferredColorScheme::Dark) {
        return Color(255, 255, 255);
    }
    return Color(0, 0, 0);
}

Color button_face(PreferredColorScheme scheme)
{
    if (auto color = from_theme(Gfx::CSSSystemColor::ButtonFace, scheme); color.has_value())
        return *color;
    if (scheme == PreferredColorScheme::Dark) {
        return Color(107, 107, 107);
    }
    return Color(239, 239, 239);
}

Color button_text(PreferredColorScheme scheme)
{
    if (auto color = from_theme(Gfx::CSSSystemColor::ButtonText, scheme); color.has_value())
        return *color;
    if (scheme == PreferredColorScheme::Dark) {
        return Color(255, 255, 255);
    }
    return Color(0, 0, 0);
}

// NB: The dark canvas is the page color of Ladybird's own pages, --page in ladybird.css.
Color canvas(PreferredColorScheme scheme)
{
    if (auto color = from_theme(Gfx::CSSSystemColor::Canvas, scheme); color.has_value())
        return *color;
    if (scheme == PreferredColorScheme::Dark) {
        return Color(28, 28, 30);
    }
    return Color(255, 255, 255);
}

Color canvas_text(PreferredColorScheme scheme)
{
    if (auto color = from_theme(Gfx::CSSSystemColor::CanvasText, scheme); color.has_value())
        return *color;
    if (scheme == PreferredColorScheme::Dark) {
        return Color(255, 255, 255);
    }
    return Color(0, 0, 0);
}

Color field(PreferredColorScheme scheme)
{
    if (auto color = from_theme(Gfx::CSSSystemColor::Field, scheme); color.has_value())
        return *color;
    if (scheme == PreferredColorScheme::Dark) {
        return Color(59, 59, 59);
    }
    return Color(255, 255, 255);
}

Color field_text(PreferredColorScheme scheme)
{
    if (auto color = from_theme(Gfx::CSSSystemColor::FieldText, scheme); color.has_value())
        return *color;
    if (scheme == PreferredColorScheme::Dark) {
        return Color(255, 255, 255);
    }
    return Color(0, 0, 0);
}

Color gray_text(PreferredColorScheme scheme)
{
    if (auto color = from_theme(Gfx::CSSSystemColor::GrayText, scheme); color.has_value())
        return *color;
    return Color(128, 128, 128);
}

Color transform_selection_background_color(Color color, PreferredColorScheme scheme)
{
    if (color.alpha() < 255)
        return color;

    // NB: The translucent color below looks like `color` only over white. Over a dark page it comes out much darker, so
    //     a dark color scheme keeps the color as it is, at 80% opacity.
    if (scheme == PreferredColorScheme::Dark)
        return color.with_alpha(204);

    constexpr int start_alpha = 153; // 60%
    constexpr int end_alpha = 204;   // 80%
    constexpr int alpha_increment = 17;

    auto blend_component = [](u8 component, int alpha) {
        auto white_blend = 255 - alpha;
        return (static_cast<int>(component) - white_blend) * 255 / alpha;
    };

    Color result;
    for (int alpha = start_alpha; alpha <= end_alpha; alpha += alpha_increment) {
        auto red = blend_component(color.red(), alpha);
        auto green = blend_component(color.green(), alpha);
        auto blue = blend_component(color.blue(), alpha);

        result = Color(
            static_cast<u8>(clamp(red, 0, 255)),
            static_cast<u8>(clamp(green, 0, 255)),
            static_cast<u8>(clamp(blue, 0, 255)),
            static_cast<u8>(alpha));

        if (red >= 0 && green >= 0 && blue >= 0)
            break;
    }

    return result;
}

Color highlight(PreferredColorScheme scheme)
{
    if (auto color = from_theme(Gfx::CSSSystemColor::Highlight, scheme); color.has_value())
        return *color;
    return Color(61, 174, 233, 128);
}

Color inactive_highlight(PreferredColorScheme scheme)
{
    if (auto color = from_theme(Gfx::CSSSystemColor::InactiveHighlight, scheme); color.has_value())
        return *color;
    if (scheme == PreferredColorScheme::Dark)
        return Color(0x60, 0x60, 0x60);
    return Color(0xd4, 0xd4, 0xd4);
}

Color highlight_text(PreferredColorScheme scheme)
{
    if (auto color = from_theme(Gfx::CSSSystemColor::HighlightText, scheme); color.has_value())
        return *color;
    if (scheme == PreferredColorScheme::Dark) {
        return Color(20, 20, 20);
    }
    return Color(255, 255, 255);
}

Color link_text(PreferredColorScheme scheme)
{
    if (auto color = from_theme(Gfx::CSSSystemColor::LinkText, scheme); color.has_value())
        return *color;
    if (scheme == PreferredColorScheme::Dark) {
        return Color(100, 149, 237);
    }
    return Color(0, 0, 238);
}

Color mark(PreferredColorScheme scheme)
{
    if (auto color = from_theme(Gfx::CSSSystemColor::Mark, scheme); color.has_value())
        return *color;
    return Color(255, 255, 0);
}

Color mark_text(PreferredColorScheme scheme)
{
    if (auto color = from_theme(Gfx::CSSSystemColor::MarkText, scheme); color.has_value())
        return *color;
    return Color(0, 0, 0);
}

Color selected_item(PreferredColorScheme scheme)
{
    if (auto color = from_theme(Gfx::CSSSystemColor::SelectedItem, scheme); color.has_value())
        return *color;
    return Color(61, 174, 233);
}

Color selected_item_text(PreferredColorScheme scheme)
{
    if (auto color = from_theme(Gfx::CSSSystemColor::SelectedItemText, scheme); color.has_value())
        return *color;
    if (scheme == PreferredColorScheme::Dark) {
        return Color(20, 20, 20);
    }
    return Color(255, 255, 255);
}

Color visited_text(PreferredColorScheme scheme)
{
    if (auto color = from_theme(Gfx::CSSSystemColor::VisitedText, scheme); color.has_value())
        return *color;
    if (scheme == PreferredColorScheme::Dark) {
        return Color(156, 113, 212);
    }
    return Color(85, 26, 139);
}

Color ui_page(PreferredColorScheme scheme)
{
    if (auto color = from_theme(Gfx::CSSSystemColor::UIPage, scheme); color.has_value())
        return *color;
    return canvas(scheme);
}

}
