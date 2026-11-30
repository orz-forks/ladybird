/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/ScopeGuard.h>
#include <LibCore/AnonymousBuffer.h>
#include <LibGfx/Palette.h>
#include <LibTest/TestCase.h>
#include <LibWebCommon/CSS/SystemColor.h>

namespace {

using Web::CSS::PreferredColorScheme;
namespace SystemColor = Web::CSS::SystemColor;

Gfx::Palette empty_palette()
{
    auto buffer = MUST(Core::AnonymousBuffer::create_with_size(sizeof(Gfx::SystemTheme)));
    return Gfx::Palette(Gfx::PaletteImpl::create_with_anonymous_buffer(move(buffer)));
}

// Each color is its index in red, with blue 100 in a dark scheme.
Color light_color(Gfx::CSSSystemColor color) { return Color(to_underlying(color), 7, 0); }
Color dark_color(Gfx::CSSSystemColor color) { return Color(to_underlying(color), 7, 100); }

Gfx::Palette palette_giving(ReadonlySpan<Gfx::CSSSystemColor> colors, bool is_dark = false)
{
    auto palette = empty_palette();
    for (auto color : colors)
        palette.set_css_system_color(color, light_color(color), dark_color(color));
    palette.set_flag(Gfx::FlagRole::IsDark, is_dark);
    return palette;
}

Vector<Gfx::CSSSystemColor> every_color()
{
    Vector<Gfx::CSSSystemColor> colors;
    for (size_t index = 0; index < to_underlying(Gfx::CSSSystemColor::__Count); ++index)
        colors.append(static_cast<Gfx::CSSSystemColor>(index));
    return colors;
}

// The test cases share the process's table.
auto clear_after_test()
{
    return ScopeGuard([] { SystemColor::use_system_theme(empty_palette()); });
}

struct Function {
    Gfx::CSSSystemColor color;
    Color (*get)(PreferredColorScheme);
};

Function const functions[] = {
    { Gfx::CSSSystemColor::AccentColor, SystemColor::accent_color },
    { Gfx::CSSSystemColor::AccentColorText, SystemColor::accent_color_text },
    { Gfx::CSSSystemColor::ActiveText, SystemColor::active_text },
    { Gfx::CSSSystemColor::ButtonBorder, SystemColor::button_border },
    { Gfx::CSSSystemColor::ButtonFace, SystemColor::button_face },
    { Gfx::CSSSystemColor::ButtonText, SystemColor::button_text },
    { Gfx::CSSSystemColor::Canvas, SystemColor::canvas },
    { Gfx::CSSSystemColor::CanvasText, SystemColor::canvas_text },
    { Gfx::CSSSystemColor::Field, SystemColor::field },
    { Gfx::CSSSystemColor::FieldText, SystemColor::field_text },
    { Gfx::CSSSystemColor::GrayText, SystemColor::gray_text },
    { Gfx::CSSSystemColor::Highlight, SystemColor::highlight },
    { Gfx::CSSSystemColor::InactiveHighlight, SystemColor::inactive_highlight },
    { Gfx::CSSSystemColor::HighlightText, SystemColor::highlight_text },
    { Gfx::CSSSystemColor::LinkText, SystemColor::link_text },
    { Gfx::CSSSystemColor::Mark, SystemColor::mark },
    { Gfx::CSSSystemColor::MarkText, SystemColor::mark_text },
    { Gfx::CSSSystemColor::SelectedItem, SystemColor::selected_item },
    { Gfx::CSSSystemColor::SelectedItemText, SystemColor::selected_item_text },
    { Gfx::CSSSystemColor::VisitedText, SystemColor::visited_text },
    { Gfx::CSSSystemColor::UIPage, SystemColor::ui_page },
};

}

TEST_CASE(system_color_without_a_theme_is_ladybirds)
{
    auto clear = clear_after_test();
    EXPECT_EQ(SystemColor::canvas(PreferredColorScheme::Light), Color(255, 255, 255));
    EXPECT_EQ(SystemColor::canvas(PreferredColorScheme::Dark), Color(28, 28, 30));
    EXPECT_EQ(SystemColor::canvas(PreferredColorScheme::Auto), Color(255, 255, 255));
    EXPECT_EQ(SystemColor::ui_page(PreferredColorScheme::Light), Color(255, 255, 255));
    EXPECT_EQ(SystemColor::ui_page(PreferredColorScheme::Dark), Color(28, 28, 30));
    EXPECT_EQ(SystemColor::link_text(PreferredColorScheme::Light), Color(0, 0, 238));
}

TEST_CASE(system_color_comes_from_the_theme)
{
    auto clear = clear_after_test();
    SystemColor::use_system_theme(palette_giving(every_color()));
    for (auto const& function : functions) {
        EXPECT_EQ(function.get(PreferredColorScheme::Light), light_color(function.color));
        EXPECT_EQ(function.get(PreferredColorScheme::Dark), dark_color(function.color));
    }
}

TEST_CASE(system_color_auto_is_the_themes_own_darkness)
{
    auto clear = clear_after_test();
    SystemColor::use_system_theme(palette_giving(every_color(), true));
    for (auto const& function : functions)
        EXPECT_EQ(function.get(PreferredColorScheme::Auto), dark_color(function.color));

    SystemColor::use_system_theme(palette_giving(every_color(), false));
    for (auto const& function : functions)
        EXPECT_EQ(function.get(PreferredColorScheme::Auto), light_color(function.color));
}

TEST_CASE(system_color_the_theme_withholds_is_ladybirds)
{
    auto clear = clear_after_test();
    Array given { Gfx::CSSSystemColor::ButtonFace, Gfx::CSSSystemColor::Field, Gfx::CSSSystemColor::UIPage };
    SystemColor::use_system_theme(palette_giving(given));
    EXPECT_EQ(SystemColor::button_face(PreferredColorScheme::Dark), dark_color(Gfx::CSSSystemColor::ButtonFace));
    EXPECT_EQ(SystemColor::field(PreferredColorScheme::Light), light_color(Gfx::CSSSystemColor::Field));
    EXPECT_EQ(SystemColor::canvas(PreferredColorScheme::Light), Color(255, 255, 255));
    EXPECT_EQ(SystemColor::canvas(PreferredColorScheme::Dark), Color(28, 28, 30));
    EXPECT_EQ(SystemColor::ui_page(PreferredColorScheme::Dark), dark_color(Gfx::CSSSystemColor::UIPage));

    // Without a page color of its own, the browser's pages take the theme's canvas.
    Array canvas_only { Gfx::CSSSystemColor::Canvas };
    SystemColor::use_system_theme(palette_giving(canvas_only));
    EXPECT_EQ(SystemColor::ui_page(PreferredColorScheme::Dark), dark_color(Gfx::CSSSystemColor::Canvas));
}

TEST_CASE(system_color_a_theme_giving_none_clears_the_last)
{
    auto clear = clear_after_test();
    SystemColor::use_system_theme(palette_giving(every_color()));
    EXPECT_EQ(SystemColor::canvas(PreferredColorScheme::Light), light_color(Gfx::CSSSystemColor::Canvas));

    SystemColor::use_system_theme(empty_palette());
    EXPECT_EQ(SystemColor::canvas(PreferredColorScheme::Light), Color(255, 255, 255));
    EXPECT_EQ(SystemColor::accent_color(PreferredColorScheme::Light), Color(61, 174, 233));
    EXPECT_EQ(SystemColor::ui_page(PreferredColorScheme::Dark), Color(28, 28, 30));
}
