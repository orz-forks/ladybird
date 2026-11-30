/*
 * Copyright (c) 2018-2023, Andreas Kling <andreas@ladybird.org>
 * Copyright (c) 2021, Sam Atkins <atkinssj@serenityos.org>
 * Copyright (c) 2022, Filiph Sandström <filiph.sandstrom@filfatstudios.com>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Forward.h>
#include <AK/Noncopyable.h>
#include <AK/Optional.h>
#include <AK/RefCounted.h>
#include <AK/RefPtr.h>
#include <LibGfx/SystemTheme.h>

namespace Gfx {

class PaletteImpl : public RefCounted<PaletteImpl> {
    AK_MAKE_NONCOPYABLE(PaletteImpl);
    AK_MAKE_NONMOVABLE(PaletteImpl);

public:
    ~PaletteImpl() = default;
    static NonnullRefPtr<PaletteImpl> create_with_anonymous_buffer(Core::AnonymousBuffer);
    NonnullRefPtr<PaletteImpl> clone() const;

    Color color(ColorRole role) const
    {
        VERIFY((int)role < (int)ColorRole::__Count);
        return Color::from_bgra(theme().color[(int)role]);
    }

    bool flag(FlagRole role) const
    {
        VERIFY((int)role < (int)FlagRole::__Count);
        return theme().flag[(int)role];
    }

    Optional<Color> css_system_color(CSSSystemColor color, bool dark) const
    {
        VERIFY((int)color < (int)CSSSystemColor::__Count);
        if (!theme().has_css_system_color[(int)color])
            return {};
        return Color::from_bgra(theme().css_system_color[dark ? 1 : 0][(int)color]);
    }

    SystemTheme const& theme() const { return *m_theme_buffer.data<SystemTheme>(); }

private:
    explicit PaletteImpl(Core::AnonymousBuffer);

    Core::AnonymousBuffer m_theme_buffer;
};

class Palette {

public:
    explicit Palette(NonnullRefPtr<PaletteImpl>);
    ~Palette() = default;

    Color selection() const { return color(ColorRole::Selection); }
    Color inactive_selection() const { return color(ColorRole::InactiveSelection); }
    Color light_selection() const { return color(ColorRole::LightSelection); }
    Color dark_selection() const { return color(ColorRole::DarkSelection); }
    Color base_text() const { return color(ColorRole::BaseText); }
    Color threed_shadow1() const { return color(ColorRole::ThreedShadow1); }

    Color syntax_comment() const { return color(ColorRole::SyntaxComment); }
    Color syntax_number() const { return color(ColorRole::SyntaxNumber); }
    Color syntax_string() const { return color(ColorRole::SyntaxString); }
    Color syntax_identifier() const { return color(ColorRole::SyntaxIdentifier); }
    Color syntax_punctuation() const { return color(ColorRole::SyntaxPunctuation); }
    Color syntax_operator() const { return color(ColorRole::SyntaxOperator); }
    Color syntax_keyword() const { return color(ColorRole::SyntaxKeyword); }
    Color syntax_control_keyword() const { return color(ColorRole::SyntaxControlKeyword); }
    Color syntax_preprocessor_statement() const { return color(ColorRole::SyntaxPreprocessorStatement); }

    bool is_dark() const { return flag(FlagRole::IsDark); }

    Color color(ColorRole role) const { return m_impl->color(role); }
    bool flag(FlagRole role) const { return m_impl->flag(role); }
    // Empty when the theme does not give this one.
    Optional<Color> css_system_color(CSSSystemColor color, bool dark) const { return m_impl->css_system_color(color, dark); }

    void set_color(ColorRole, Color);
    void set_flag(FlagRole, bool);
    // Empty light and dark colors make the theme give none.
    void set_css_system_color(CSSSystemColor, Optional<Color> light, Optional<Color> dark);

    SystemTheme const& theme() const { return m_impl->theme(); }

    PaletteImpl& impl() { return *m_impl; }
    PaletteImpl const& impl() const { return *m_impl; }

private:
    NonnullRefPtr<PaletteImpl> m_impl;
};

}

using Gfx::Palette;
