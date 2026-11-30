/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "HeadlessTest.h"
#include <AK/LexicalPath.h>
#include <AK/StringBuilder.h>
#include <LibCore/EventLoop.h>
#include <LibCore/System.h>
#include <LibCore/Timer.h>
#include <LibGfx/SystemTheme.h>
#include <LibTest/TestCase.h>
#include <LibURL/Parser.h>
#include <LibWebView/HeadlessWebView.h>
#include <LibWebView/Utilities.h>
#include <netinet/in.h>
#include <sys/socket.h>

namespace {

template<typename Condition>
void wait_for(StringView what, Condition condition)
{
    auto deadline = Core::Timer::create_single_shot(AK::Duration::from_seconds(30), [] { });
    deadline->start();
    Core::EventLoop::current().spin_until([&] { return condition() || !deadline->is_active(); });
    if (!condition()) {
        warnln("FAIL: {} within 30 seconds", what);
        VERIFY_NOT_REACHED();
    }
}

void load(WebView::ViewImplementation& view, URL::URL const& url)
{
    bool loaded = false;
    view.on_load_finish = [&](URL::URL const& finished) { loaded |= finished == url; };
    view.load_from_browser_ui(url);
    wait_for(ByteString::formatted("{} to load", url), [&] { return loaded; });
    view.on_load_finish = nullptr;
    wait_for("the view to stop loading"sv, [&] { return !view.is_loading(); });
}

Optional<JsonValue> evaluate(WebView::ViewImplementation& view, StringView source)
{
    static u64 next_request_id = 1;
    auto request_id = next_request_id++;
    bool answered = false;
    Optional<JsonValue> result;
    view.on_evaluate_javascript_result = [&](u64 id, Optional<JsonValue> const& value, Optional<String> const& error, u8) {
        if (id != request_id)
            return;
        answered = true;
        result = value;
        if (error.has_value())
            warnln("{} threw {}", source, error);
    };
    view.evaluate_javascript(request_id, MUST(String::from_utf8(source)));
    wait_for(ByteString::formatted("{} to be evaluated", source), [&] { return answered; });
    view.on_evaluate_javascript_result = nullptr;
    return result;
}

// Waits until source gives json, as a new theme reaches the page after a while.
void expect_value(WebView::ViewImplementation& view, StringView source, StringView json)
{
    Optional<ByteString> last;
    auto deadline = Core::Timer::create_single_shot(AK::Duration::from_seconds(30), [] { });
    deadline->start();
    Core::EventLoop::current().spin_until([&] {
        auto value = evaluate(view, source);
        last = value.has_value() ? value->serialized().to_byte_string() : ByteString { "nothing"sv };
        return *last == json || !deadline->is_active();
    });
    if (*last != json) {
        warnln("FAIL: {} gave {}, not {}", source, *last, json);
        VERIFY_NOT_REACHED();
    }
}

ByteString css(Color color)
{
    return ByteString::formatted("\"rgb({}, {}, {})\"", color.red(), color.green(), color.blue());
}

// Each color of a theme differs from every other, in both darknesses and between variants.
Color light_color(Gfx::CSSSystemColor color, u8 variant) { return Color(10 + to_underlying(color), variant, 50); }
Color dark_color(Gfx::CSSSystemColor color, u8 variant) { return Color(10 + to_underlying(color), variant, 150); }

Core::AnonymousBuffer theme_giving(ReadonlySpan<Gfx::CSSSystemColor> colors, u8 variant)
{
    auto theme_path = LexicalPath::join(WebView::s_ladybird_resource_root, "themes"sv, "Default.ini"sv);
    auto buffer = MUST(Gfx::load_system_theme(theme_path.string()));
    auto& theme = *buffer.data<Gfx::SystemTheme>();
    for (auto color : colors) {
        auto index = to_underlying(color);
        theme.has_css_system_color[index] = true;
        theme.css_system_color[0][index] = light_color(color, variant).value();
        theme.css_system_color[1][index] = dark_color(color, variant).value();
    }
    return buffer;
}

Vector<Gfx::CSSSystemColor> every_color()
{
    Vector<Gfx::CSSSystemColor> colors;
    for (size_t index = 0; index < to_underlying(Gfx::CSSSystemColor::__Count); ++index)
        colors.append(static_cast<Gfx::CSSSystemColor>(index));
    return colors;
}

struct Block {
    StringView id;
    StringView background;
    Gfx::CSSSystemColor color;
    bool dark;
};

constexpr Block blocks[] = {
    { "canvas"sv, "Canvas"sv, Gfx::CSSSystemColor::Canvas, false },
    { "button-face"sv, "ButtonFace"sv, Gfx::CSSSystemColor::ButtonFace, false },
    { "field"sv, "Field"sv, Gfx::CSSSystemColor::Field, false },
    { "accent"sv, "AccentColor"sv, Gfx::CSSSystemColor::AccentColor, false },
    { "link"sv, "LinkText"sv, Gfx::CSSSystemColor::LinkText, false },
    { "ui-page"sv, "-libweb-ui-page"sv, Gfx::CSSSystemColor::UIPage, false },
    { "ui-primary"sv, "-libweb-ui-primary"sv, Gfx::CSSSystemColor::UIPrimary, false },
    { "dark-canvas"sv, "Canvas"sv, Gfx::CSSSystemColor::Canvas, true },
};

URL::URL blocks_page()
{
    StringBuilder html;
    html.append("data:text/html,<!DOCTYPE html><title>Blocks</title>"sv);
    for (auto const& block : blocks) {
        html.appendff("<div id='{}' style='width:10px;height:10px;background-color:{}{}'></div>", block.id, block.background,
            block.dark ? ";color-scheme:dark"sv : ""sv);
    }
    return URL::Parser::basic_parse(html.string_view()).release_value();
}

ByteString background_of(StringView id)
{
    return ByteString::formatted("getComputedStyle(document.getElementById('{}')).backgroundColor", id);
}

// The colors Ladybird gives pages of its own.
Color ladybirds(Block const& block)
{
    switch (block.color) {
    case Gfx::CSSSystemColor::Canvas:
    case Gfx::CSSSystemColor::UIPage:
        return block.dark ? Color(28, 28, 30) : Color(255, 255, 255);
    case Gfx::CSSSystemColor::ButtonFace:
        return Color(239, 239, 239);
    case Gfx::CSSSystemColor::Field:
        return Color(255, 255, 255);
    case Gfx::CSSSystemColor::AccentColor:
    case Gfx::CSSSystemColor::UIPrimary:
        return Color(61, 174, 233);
    case Gfx::CSSSystemColor::LinkText:
        return Color(0, 0, 238);
    default:
        VERIFY_NOT_REACHED();
    }
}

void pages_get_the_themes_colors(WebView::HeadlessWebView& view)
{
    load(view, blocks_page());
    for (auto const& block : blocks) {
        auto expected = block.dark ? dark_color(block.color, 1) : light_color(block.color, 1);
        expect_value(view, background_of(block.id), css(expected));
    }

    // A new theme reaches the page as it is.
    view.update_system_theme(theme_giving(every_color(), 2));
    for (auto const& block : blocks) {
        auto expected = block.dark ? dark_color(block.color, 2) : light_color(block.color, 2);
        expect_value(view, background_of(block.id), css(expected));
    }
}

// Continues on the page pages_get_the_themes_colors loaded.
void colors_the_theme_withholds_are_ladybirds(WebView::HeadlessWebView& view)
{
    Vector<Gfx::CSSSystemColor> controls;
    for (auto color : every_color()) {
        if (!first_is_one_of(color, Gfx::CSSSystemColor::Canvas, Gfx::CSSSystemColor::LinkText))
            controls.append(color);
    }
    view.update_system_theme(theme_giving(controls, 3));
    for (auto const& block : blocks) {
        Color expected;
        if (!controls.contains_slow(block.color))
            expected = ladybirds(block);
        else
            expected = block.dark ? dark_color(block.color, 3) : light_color(block.color, 3);
        expect_value(view, background_of(block.id), css(expected));
    }

    view.update_system_theme(theme_giving({}, 0));
    for (auto const& block : blocks)
        expect_value(view, background_of(block.id), css(ladybirds(block)));
}

// A family that is there sets text in other widths than the generic family it falls back to.
void the_bundled_fonts_are_there(WebView::HeadlessWebView& view)
{
    load(view, URL::Parser::basic_parse("data:text/html,<!DOCTYPE html><title>Fonts</title>"sv).release_value());
    auto differs = [&](StringView family, StringView generic) {
        return ByteString::formatted(
            "(() => {{ const context = document.createElement('canvas').getContext('2d'); "
            "const width = font => {{ context.font = font; return context.measureText('Wanted 0123 illumination').width; }}; "
            "return width('20px \"{}\", {}') !== width('20px {}'); }})()",
            family, generic, generic);
    };
    expect_value(view, differs("Albert Sans"sv, "monospace"sv), "true"sv);
    expect_value(view, differs("JetBrains Mono"sv, "serif"sv), "true"sv);
}

void the_new_tab_page_is_the_page_color(WebView::HeadlessWebView& view)
{
    load(view, URL::URL::about("newtab"sv));
    expect_value(view, "getComputedStyle(document.documentElement).backgroundColor"sv, css(light_color(Gfx::CSSSystemColor::UIPage, 4)));
    expect_value(view, "document.body.children.length"sv, "0"sv);
}

u16 a_port_nobody_listens_on()
{
    auto socket = MUST(Core::System::socket(AF_INET, SOCK_STREAM, 0));
    sockaddr_in address {};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    MUST(Core::System::bind(socket, reinterpret_cast<sockaddr*>(&address), sizeof(address)));
    socklen_t address_size = sizeof(address);
    VERIFY(::getsockname(socket, reinterpret_cast<sockaddr*>(&address), &address_size) == 0);
    MUST(Core::System::close(socket));
    return ntohs(address.sin_port);
}

void the_error_page_is_drawn_in_the_theme(WebView::HeadlessWebView& view)
{
    auto url = URL::Parser::basic_parse(ByteString::formatted("http://127.0.0.1:{}/", a_port_nobody_listens_on())).release_value();
    view.load_from_browser_ui(url);
    expect_value(view, "document.title.startsWith('Can\u2019t reach')"sv, "true"sv);
    expect_value(view, "getComputedStyle(document.documentElement).backgroundColor"sv, css(light_color(Gfx::CSSSystemColor::UIPage, 4)));
    expect_value(view, "getComputedStyle(document.querySelector('button')).backgroundColor"sv, css(light_color(Gfx::CSSSystemColor::UIPrimary, 4)));
    expect_value(view, "getComputedStyle(document.querySelector('button')).color"sv, css(light_color(Gfx::CSSSystemColor::UIPrimaryText, 4)));
    expect_value(view, "getComputedStyle(document.querySelector('.dot')).backgroundColor"sv, css(light_color(Gfx::CSSSystemColor::UIAlert, 4)));
    expect_value(view, "getComputedStyle(document.querySelector('h1')).fontFamily.split(',')[0].replaceAll('\"', '').trim()"sv, "\"Albert Sans\""sv);
}

}

TEST_CASE(system_color_theme_reaches_pages)
{
    Test::HeadlessTestEnvironment environment { "TestSystemColorTheme"sv, 180 };
    auto app = TRY_OR_FAIL(environment.create_application());

    auto view = WebView::HeadlessWebView::create(theme_giving(every_color(), 1), { 800, 600 });
    wait_for("the initial about:blank to load"sv, [&] { return !view->is_loading(); });

    pages_get_the_themes_colors(*view);
    colors_the_theme_withholds_are_ladybirds(*view);
    the_bundled_fonts_are_there(*view);

    // A page in a process of its own gets the theme the view was made with.
    auto pages_view = WebView::HeadlessWebView::create(theme_giving(every_color(), 4), { 800, 600 });
    wait_for("the initial about:blank to load"sv, [&] { return !pages_view->is_loading(); });
    the_new_tab_page_is_the_page_color(*pages_view);
    the_error_page_is_drawn_in_the_theme(*pages_view);
}
