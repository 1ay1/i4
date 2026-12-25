// src/head/shell.cpp — where the desktop's own things are, and how they look
// (desktop.hpp).
#include <algorithm>
#include <cctype>
#include <cmath>

#include "desktop.hpp"

namespace i4::head {

using namespace mayag;
using namespace mayag::dsl;

namespace {

using Area = Desktop::Area;
using At = Desktop::At;
using Model = Desktop::Model;
using On = Desktop::Hit::On;
using manager::Fill;
namespace edge = manager::edge;

// Catppuccin Mocha, mauve accent, as the rest of i4 (scene.cpp).
constexpr auto crust = rgb<0x11111b>;
constexpr auto mantle = rgb<0x181825>;
constexpr auto base = rgb<0x1e1e2e>;
constexpr auto surface0 = rgb<0x313244>;
constexpr auto surface1 = rgb<0x45475a>;
constexpr auto overlay0 = rgb<0x6c7086>;
constexpr auto subtext = rgb<0xa6adc8>;
constexpr auto text_c = rgb<0xcdd6f4>;
constexpr auto mauve = rgb<0xcba6f7>;
constexpr auto peach = rgb<0xfab387>;
constexpr auto red = rgb<0xf38ba8>;

constexpr std::int32_t kButton = 40;         // a title button's width
constexpr std::int32_t kEdge = 7;            // how far outside a window it can be sized from
constexpr std::int32_t kCorner = 18;         // how near a corner sizes both ways
constexpr std::int32_t kStart = 56, kClock = 112, kPeek = 12;
constexpr std::int32_t kTask = 208, kGap = 4;
constexpr std::int32_t kMenu = 420, kMenuHead = 60, kMenuRow = 46, kMenuFoot = 52;
constexpr std::int32_t kContext = 220, kContextRow = 34, kPad = 6;
constexpr std::int32_t kSwitcher = 520, kSwitchRow = 48;
constexpr float kRound = 10.0f;

/// The window on top has the whole screen: no panel.
bool covered(const Model& m) {
    const auto& all = m.stack.frames();
    const auto top = std::find_if(all.rbegin(), all.rend(), [](const auto& f) { return f.placed && !f.minimized; });
    return top != all.rend() && top->fullscreen;
}

Area panel(const Model& m) {
    return {0, m.screen.height - Desktop::panel_height, m.screen.width, Desktop::panel_height};
}

std::vector<std::string> split(std::string_view s, char by) {
    std::vector<std::string> out{""};
    for (const char c : s)
        if (c == by) out.emplace_back();
        else out.back() += c;
    return out;
}

/// "org.gnome.Nautilus" is Nautilus.
std::string short_name(const std::string& app_id) {
    auto name = split(app_id, '.').back();
    if (!name.empty()) name[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(name[0])));
    return name;
}

/// What people call the application: its menu entry's name.
std::string app_name(const Model& m, const std::string& app_id) {
    for (const auto& a : m.apps)
        if (a.id == app_id) return a.name;
    return short_name(app_id);
}

std::string title_of(const Model& m, const manager::Window& w) { return w.title.empty() ? app_name(m, w.app_id) : w.title; }

/// An application's letter, on a colour that is always its own.
Node badge(std::string_view name, float side) {
    constexpr std::array colours{rgb<0xf5c2e7>, rgb<0xcba6f7>, rgb<0xf38ba8>, rgb<0xfab387>, rgb<0xf9e2af>,
                                 rgb<0xa6e3a1>, rgb<0x94e2d5>, rgb<0x89dceb>, rgb<0x89b4fa>, rgb<0xb4befe>};
    std::size_t h = 5381;
    for (const char c : name) h = h * 33 + static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(c)));
    std::string letter = "?";
    // A whole character, if it is not a Latin one.
    if (!name.empty()) {
        std::size_t n = 1;
        while (n < name.size() && (static_cast<unsigned char>(name[n]) & 0xC0) == 0x80) ++n;
        letter = std::string(name.substr(0, n));
        if (n == 1) letter[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(letter[0])));
    }
    return (h_list({(text_owned(letter) | font(side * 0.56f) | bold | fg(crust)).build()}, 0.0f) | size(side, side)
            | radius(side * 0.28f) | bg(colours[h % colours.size()]) | align(Align::center) | justify(Justify::center))
        .build();
}


// -- a window ----------------------------------------------------------------------------

Node title_button(int which, float x, bool over, bool active) {
    const auto ink = over && which == 0 ? crust : active ? text_c : overlay0;
    auto b = (box() | absolute(x, 0) | size(static_cast<float>(kButton), static_cast<float>(Desktop::title_height))).build();
    if (over) b.add_child((box() | absolute(6, 4) | size(28, 26) | radius(7) | bg(which == 0 ? red : surface1)).build());
    if (which == 0) b.add_child((text<"×"> | font(20) | fg(ink) | absolute(14, 4)).build());
    if (which == 1) b.add_child((box() | absolute(15, 12) | size(11, 11) | radius(2) | border(1.5f, ink)).build());
    if (which == 2) b.add_child((box() | absolute(15, 17) | size(11, 2) | bg(ink)).build());
    return b;
}

Node window(const Model& m, const manager::Stack::Frame& f, const manager::Window& w) {
    const auto outer = m.stack.outer(f), content = m.stack.content(f);
    const auto go = m.moving.find(f.window);
    const auto now = go == m.moving.end()
                         ? Vec4{static_cast<float>(outer.left()), static_cast<float>(outer.top()),
                                static_cast<float>(outer.size.width), static_cast<float>(outer.size.height)}
                         : go->second.value();
    const auto s = m.seen.find(f.window);
    const float seen = s == m.seen.end() ? 1.0f : std::clamp(s->second.value(), 0.0f, 1.0f);
    // Opening and going, a window is a picture of itself, whole and smaller.
    // Moving and growing, its pixels stay as they are.
    const bool picture = s != m.seen.end() && s->second.animating();
    const float sx = picture ? now.z / static_cast<float>(std::max(1, outer.size.width)) : 1.0f;
    const float sy = picture ? now.w / static_cast<float>(std::max(1, outer.size.height)) : 1.0f;

    const bool active = m.stack.active() == f.window;
    const bool square = f.fullscreen || f.fill != Fill::none;
    const float round = square ? 0.0f : kRound;
    const float across = std::max(0.0f, now.z), down = std::max(0.0f, now.w);
    auto around = (box() | absolute(now.x - 1, now.y - 1) | size(across + 2, down + 2) | radius(square ? 0.0f : kRound + 1)
                   | bg(active ? surface1 : surface0)
                   | shadow(active ? 34.0f : 16.0f, crust.fade((active ? 0.75f : 0.5f) * seen), {0.0f, active ? 10.0f : 4.0f}) | opacity(seen))
                      .build();
    auto in = (box() | absolute(1, 1) | size(across, down) | radius(round) | clip | bg(base)).build();

    const float bar = m.stack.titled(f) ? static_cast<float>(Desktop::title_height) * sy : 0.0f;
    const auto tex = m.textures.find(wm::WindowId{f.window});
    if (tex != m.textures.end()) {
        const auto drew = w.drew.empty() ? content.size : w.drew;
        in.add_child((image(tex->second) | absolute(0, bar) | size(static_cast<float>(drew.width) * sx, static_cast<float>(drew.height) * sy)
                      | radius(bar > 0.0f ? 0.0f : round, bar > 0.0f ? 0.0f : round, round, round))
                         .build());
    }
    if (bar > 0.0f) {
        const auto name = app_name(m, w.app_id);
        auto strip = (box() | absolute(0, 0) | size(across, bar) | radius(round, round, 0, 0)
                      | bg(active ? surface0 : mantle) | clip).build();
        // The title is in the middle of the window, as long as it fits there.
        const float side = static_cast<float>(3 * kButton + 8);
        strip.add_child((h_list({(text_owned(title_of(m, w)) | font(13) | semibold | fg(active ? text_c : overlay0) | ellipsis).build()}, 0.0f)
                         | absolute(side, 0) | size(std::max(0.0f, across - 2 * side), bar) | align(Align::center) | justify(Justify::center))
                            .build());
        strip.add_child((h_list({badge(name, 18)}, 0.0f) | absolute(10, 0) | height(bar) | align(Align::center)).build());
        for (int i = 0; i < 3; ++i) {
            const auto on = i == 0 ? On::close : i == 1 ? On::maximize : On::minimize;
            const bool over = m.over.window == f.window && m.over.on == on && !m.stack.dragging();
            strip.add_child(title_button(i, across - static_cast<float>(kButton * (i + 1)) - 2, over, active));
        }
        in.add_child(std::move(strip));
    }
    around.add_child(std::move(in));
    return around;
}

// -- the panel ------------------------------------------------------------------------------

Node panel_view(const Model& m) {
    const auto p = panel(m);
    const float height_px = static_cast<float>(p.size.height), width_px = static_cast<float>(p.size.width);
    auto bar = (box() | absolute(0, static_cast<float>(p.top())) | size(width_px, height_px) | bg(mantle)).build();
    bar.add_child((box() | absolute(0, 0) | size(width_px, 1) | bg(surface0)).build());
    if (!m.stack.mine()) {
        bar.add_child((h(text_owned(m.stack.attached() ? std::string("Another window manager arranges this session. Click here to take over.")
                                                       : std::string("Connecting…"))
                         | font(13) | fg(peach))
                       | absolute(0, 0) | size(width_px, height_px) | align(Align::center) | justify(Justify::center))
                          .build());
        return bar;
    }

    const bool start_on = m.launcher.open, start_over = m.over.on == On::start;
    auto start = (box() | absolute(6, 5) | size(44, height_px - 10) | radius(9)
                  | bg(start_on ? mauve.fade(0.30f) : start_over ? surface0 : mantle))
                     .build();
    for (int i = 0; i < 4; ++i)  // four windows
        start.add_child((box() | absolute(i % 2 == 0 ? 13.0f : 23.0f, i < 2 ? 10.0f : 20.0f) | size(8, 8) | radius(2.5f) | bg(mauve)).build());
    bar.add_child(std::move(start));

    const auto tasks = Desktop::tasks(m);
    for (std::size_t i = 0; i < tasks.size(); ++i) {
        const auto& w = *m.stack.window(tasks[i]);
        const auto& f = *m.stack.frame(tasks[i]);
        const auto r = Desktop::task(m, i);
        const bool active = m.stack.active() == w.id, over = m.over.on == On::task && m.over.window == w.id;
        const float tw = static_cast<float>(r.size.width);
        auto t = (box() | absolute(static_cast<float>(r.left()), 5) | size(tw, height_px - 10) | radius(9) | clip
                  | bg(active ? surface0 : over ? surface0.fade(0.6f) : f.attention ? peach.fade(0.25f) : mantle))
                     .build();
        t.add_child((h_list({badge(app_name(m, w.app_id), 22),
                             (text_owned(title_of(m, w)) | font(13) | fg(f.minimized ? overlay0 : active ? text_c : subtext) | ellipsis | grow())
                                 .build()},
                            9.0f)
                     | absolute(10, 0) | size(std::max(0.0f, tw - 18), height_px - 10) | align(Align::center))
                        .build());
        // Open, and which is used now.
        if (!f.minimized) {
            const float line = active ? 26.0f : 8.0f;
            t.add_child((box() | absolute((tw - line) / 2, height_px - 13) | size(line, 3) | radius(1.5f)
                         | bg(active ? mauve : f.attention ? peach : overlay0))
                            .build());
        }
        bar.add_child(std::move(t));
    }

    bar.add_child((v(text_owned(m.time) | font(14) | semibold | fg(text_c), text_owned(m.date) | font(11) | fg(subtext)) | gap(1)
                   | absolute(width_px - static_cast<float>(kClock + kPeek), 0) | size(static_cast<float>(kClock), height_px)
                   | align(Align::center) | justify(Justify::center))
                      .build());
    bar.add_child((box() | absolute(width_px - static_cast<float>(kPeek), 0) | size(static_cast<float>(kPeek), height_px)
                   | bg(m.over.on == On::peek ? mauve.fade(0.5f) : surface0.fade(0.5f)))
                      .build());
    return bar;
}

// -- menus --------------------------------------------------------------------------------------

Node sheet(Area r, float round = 14.0f) {
    return (box() | absolute(static_cast<float>(r.left()), static_cast<float>(r.top()))
            | size(static_cast<float>(r.size.width), static_cast<float>(r.size.height)) | radius(round) | bg(base) | border(1, surface1)
            | shadow(40, crust.fade(0.8f), {0.0f, 12.0f}))
        .build();
}

/// `r`, on the screen, as seen from the corner of `in`.
Area inside(Area r, Area in) { return r.translated(-in.origin); }

Node menu_view(const Model& m) {
    const auto r = Desktop::menu(m);
    const auto& l = m.launcher;
    auto out = sheet(r);
    out.add_child((h(text_owned(l.query.empty() ? std::string("Type to search…") : l.query + "▏") | font(15)
                     | fg(l.query.empty() ? overlay0 : text_c) | ellipsis | grow())
                   | absolute(12, 12) | size(static_cast<float>(r.size.width - 24), 38) | pad(0, 14) | align(Align::center) | radius(9)
                   | bg(mantle) | border(1, mauve.fade(0.6f)))
                      .build());
    const auto rows = Desktop::menu_rows(m);
    for (std::size_t i = 0; i < rows && m.menu_top + i < l.shown.size(); ++i) {
        const auto n = m.menu_top + i;
        const auto& app = m.apps[l.shown[n]];
        const auto at_row = inside(Desktop::menu_row(m, i), r);
        const bool on = n == l.selected;
        std::vector<Node> words;
        words.push_back((text_owned(app.name) | font(14) | semibold | fg(text_c) | ellipsis).build());
        if (!app.comment.empty()) words.push_back((text_owned(app.comment) | font(11) | fg(subtext) | ellipsis).build());
        out.add_child((h_list({badge(app.name, 30), (v_list(std::move(words), 1.0f) | grow()).build()}, 12.0f)
                       | absolute(static_cast<float>(at_row.left()), static_cast<float>(at_row.top()))
                       | size(static_cast<float>(at_row.size.width), static_cast<float>(at_row.size.height - 2)) | pad(0, 10)
                       | align(Align::center) | radius(9) | bg(on ? mauve.fade(0.22f) : base) | clip)
                          .build());
    }
    if (l.shown.empty())
        out.add_child((text_owned(m.apps.empty() ? std::string("No applications found") : std::string("Nothing matches")) | font(13)
                       | fg(overlay0) | absolute(26, static_cast<float>(kMenuHead + 12)))
                          .build());
    if (l.shown.size() > rows) {
        // Where in the list this is.
        const float track = static_cast<float>(kMenuRow) * static_cast<float>(rows);
        const float n = static_cast<float>(l.shown.size());
        const float thumb = std::max(24.0f, track * static_cast<float>(rows) / n);
        const float top = (track - thumb) * static_cast<float>(m.menu_top) / (n - static_cast<float>(rows));
        out.add_child((box() | absolute(static_cast<float>(r.size.width - 7), static_cast<float>(kMenuHead) + top) | size(3, thumb)
                       | radius(1.5f) | bg(surface1))
                          .build());
    }
    const auto foot = inside(Desktop::leave_button(m), r);
    out.add_child((box() | absolute(12, static_cast<float>(foot.top() - 8)) | size(static_cast<float>(r.size.width - 24), 1) | bg(surface0))
                      .build());
    out.add_child((h(text<"Leave (windows stay open)"> | font(13) | fg(m.over.on == On::leave ? text_c : subtext))
                   | absolute(static_cast<float>(foot.left()), static_cast<float>(foot.top()))
                   | size(static_cast<float>(foot.size.width), static_cast<float>(foot.size.height)) | align(Align::center) | pad(0, 12)
                   | radius(8) | bg(m.over.on == On::leave ? surface0 : base))
                      .build());
    return out;
}

Node context_view(const Model& m) {
    const auto r = Desktop::context(m);
    const auto& f = *m.stack.frame(m.context->window);
    const std::string super = m.mod == wm::Mod::super ? "Super+" : "Alt+";
    auto out = sheet(r, 10.0f);
    for (std::size_t i = 0; i < Desktop::choices.size(); ++i) {
        using enum Desktop::Choice;
        const auto row = inside(Desktop::context_row(m, i), r);
        std::string what, key;
        switch (Desktop::choices[i]) {
            case minimize: what = "Minimize", key = f.fill == Fill::none ? super + "↓" : ""; break;
            case maximize:
                what = f.fill == Fill::maximized ? "Restore" : "Maximize", key = super + (f.fill == Fill::maximized ? "↓" : "↑");
                break;
            case left: what = "Left half", key = super + "←"; break;
            case right: what = "Right half", key = super + "→"; break;
            case fullscreen: what = f.fullscreen ? "Leave full screen" : "Full screen"; break;
            case close: what = "Close", key = "Alt+F4"; break;
        }
        const bool over = m.over.on == On::choice && m.over.row == i;
        const bool bad = Desktop::choices[i] == close;
        out.add_child((h(text_owned(what) | font(13) | fg(over && bad ? crust : text_c) | grow(),
                         text_owned(key) | font(11) | fg(over && bad ? crust : overlay0))
                       | absolute(static_cast<float>(row.left()), static_cast<float>(row.top()))
                       | size(static_cast<float>(row.size.width), static_cast<float>(row.size.height)) | pad(0, 12) | align(Align::center)
                       | radius(7) | bg(over ? (bad ? red : surface0) : base))
                          .build());
    }
    return out;
}

Node switcher_view(const Model& m) {
    const auto r = Desktop::switcher(m);
    auto out = sheet(r);
    for (std::size_t i = 0; i < m.switcher->windows.size(); ++i) {
        const auto row = inside(Desktop::switcher_row(m, i), r);
        if (row.bottom() > r.size.height) break;
        const auto& w = *m.stack.window(m.switcher->windows[i]);
        const bool on = i == m.switcher->at;
        const auto name = app_name(m, w.app_id);
        out.add_child((h_list({badge(name, 30), (text_owned(title_of(m, w)) | font(14) | semibold | fg(text_c) | ellipsis | grow()).build(),
                               (text_owned(name) | font(12) | fg(subtext)).build()},
                              12.0f)
                       | absolute(static_cast<float>(row.left()), static_cast<float>(row.top()))
                       | size(static_cast<float>(row.size.width), static_cast<float>(row.size.height)) | pad(0, 12) | align(Align::center)
                       | radius(9) | bg(on ? mauve.fade(0.25f) : base))
                          .build());
    }
    return out;
}

}  // namespace

// -- where things are ---------------------------------------------------------------------------------

std::vector<std::uint32_t> Desktop::tasks(const Model& m) {
    std::vector<std::uint32_t> out;
    for (const auto& w : m.stack.windows())
        if (const auto* f = m.stack.frame(w.id); f && f->placed && w.parent == 0) out.push_back(w.id);
    return out;
}

Desktop::Area Desktop::title_button(Area outer, int button) {
    return {outer.right() - 2 - kButton * (button + 1), outer.top(), kButton, title_height};
}

Desktop::Area Desktop::start_button(Size<space::Desktop> screen) {
    return {0, screen.height - panel_height, kStart, panel_height};
}

Desktop::Area Desktop::task(const Model& m, std::size_t i) {
    const auto n = static_cast<std::int32_t>(std::max<std::size_t>(1, tasks(m).size()));
    const auto room = std::max(0, m.screen.width - kStart - kClock - kPeek - 8);
    const auto each = std::clamp(room / n - kGap, 24, kTask);
    return {kStart + static_cast<std::int32_t>(i) * (each + kGap), m.screen.height - panel_height, each, panel_height};
}

std::size_t Desktop::menu_rows(const Model& m) {
    const auto room = m.screen.height - panel_height - 24 - kMenuHead - kMenuFoot;
    return static_cast<std::size_t>(std::clamp(room / kMenuRow, 1, 10));
}

Desktop::Area Desktop::menu(const Model& m) {
    const auto height = kMenuHead + static_cast<std::int32_t>(menu_rows(m)) * kMenuRow + kMenuFoot;
    return {8, m.screen.height - panel_height - 8 - height, std::min(kMenu, m.screen.width - 16), height};
}

Desktop::Area Desktop::menu_row(const Model& m, std::size_t on_screen) {
    const auto r = menu(m);
    return {r.left() + 10, r.top() + kMenuHead + static_cast<std::int32_t>(on_screen) * kMenuRow, r.size.width - 22, kMenuRow};
}

Desktop::Area Desktop::leave_button(const Model& m) {
    const auto r = menu(m);
    return {r.left() + 10, r.bottom() - 40, r.size.width - 20, 32};
}

Desktop::Area Desktop::context(const Model& m) {
    const auto height = static_cast<std::int32_t>(choices.size()) * kContextRow + 2 * kPad;
    auto p = m.context->at;
    // Up from the panel, down from a title bar; all of it on the screen.
    if (p.y + height > m.screen.height) p.y = std::max(0, std::min(p.y, m.screen.height - panel_height) - height);
    p.x = std::max(0, std::min(p.x, m.screen.width - kContext));
    return {p, {kContext, height}};
}

Desktop::Area Desktop::context_row(const Model& m, std::size_t i) {
    const auto r = context(m);
    return {r.left() + kPad, r.top() + kPad + static_cast<std::int32_t>(i) * kContextRow, r.size.width - 2 * kPad, kContextRow};
}

Desktop::Area Desktop::switcher(const Model& m) {
    const auto width = std::min(kSwitcher, m.screen.width - 16);
    const auto height = std::min(static_cast<std::int32_t>(m.switcher->windows.size()) * kSwitchRow + 2 * kPad, m.screen.height - 16);
    return {(m.screen.width - width) / 2, (m.screen.height - height) / 2, width, height};
}

Desktop::Area Desktop::switcher_row(const Model& m, std::size_t i) {
    const auto r = switcher(m);
    return {r.left() + kPad, r.top() + kPad + static_cast<std::int32_t>(i) * kSwitchRow, r.size.width - 2 * kPad, kSwitchRow};
}

Desktop::Hit Desktop::hit(const Model& m, At p) {
    if (!m.stack.mine()) {
        if (panel(m).contains(p)) return {.on = On::panel};
        for (auto n = m.scene.nodes.rbegin(); n != m.scene.nodes.rend(); ++n)
            if (n->shown && n->rect.contains(p)) return {.on = On::other, .window = n->window.value};
        return {};
    }
    if (m.switcher && switcher(m).contains(p)) {
        for (std::size_t i = 0; i < m.switcher->windows.size(); ++i)
            if (switcher_row(m, i).contains(p)) return {.on = On::window, .window = m.switcher->windows[i], .row = i};
        return {.on = On::switcher};
    }
    if (m.context && context(m).contains(p)) {
        for (std::size_t i = 0; i < choices.size(); ++i)
            if (context_row(m, i).contains(p)) return {.on = On::choice, .window = m.context->window, .row = i};
        return {.on = On::context};
    }
    if (m.launcher.open && menu(m).contains(p)) {
        for (std::size_t i = 0; i < menu_rows(m) && m.menu_top + i < m.launcher.shown.size(); ++i)
            if (menu_row(m, i).contains(p)) return {.on = On::app, .row = m.menu_top + i};
        return {.on = leave_button(m).contains(p) ? On::leave : On::menu};
    }
    if (const auto* n = m.scene.popup_at(p)) return {.on = On::popup, .window = n->window.value};
    if (panel(m).contains(p) && !covered(m)) {
        // To the very corners: they are the easiest to hit.
        if (start_button(m.screen).contains(p)) return {.on = On::start};
        if (p.x >= m.screen.width - kPeek) return {.on = On::peek};
        const auto all = tasks(m);
        for (std::size_t i = 0; i < all.size(); ++i)
            if (task(m, i).contains(p)) return {.on = On::task, .window = all[i]};
        return {.on = On::panel};
    }
    const auto& frames = m.stack.frames();
    for (auto f = frames.rbegin(); f != frames.rend(); ++f) {
        if (!f->placed || f->minimized) continue;
        const auto r = m.stack.outer(*f);
        const bool sizes = f->fill == Fill::none && !f->fullscreen;
        const bool in = r.contains(p);
        if (!in && !(sizes && r.inset(-kEdge).contains(p))) continue;
        // Outside it, and along the top of its title bar.
        const bool lip = in && sizes && m.stack.titled(*f) && p.y < r.top() + 4;
        if (!in || lip) {
            std::uint32_t edges = 0;
            const bool across = p.x < r.left() || p.x >= r.right(), along = lip || p.y < r.top() || p.y >= r.bottom();
            if (p.x < r.left() + (along ? kCorner : 0)) edges |= edge::left;
            else if (p.x >= r.right() - (along ? kCorner : 0)) edges |= edge::right;
            if (p.y < r.top() + (across ? kCorner : lip ? 4 : 0)) edges |= edge::top;
            else if (p.y >= r.bottom() - (across ? kCorner : 0)) edges |= edge::bottom;
            return {.on = On::edge, .window = f->window, .edges = edges};
        }
        if (m.stack.titled(*f) && p.y < r.top() + title_height) {
            constexpr std::array buttons{On::close, On::maximize, On::minimize};
            for (int i = 0; i < 3; ++i)
                if (title_button(r, i).contains(p)) return {.on = buttons[static_cast<std::size_t>(i)], .window = f->window};
            return {.on = On::title, .window = f->window};
        }
        return {.on = On::client, .window = f->window};
    }
    return {};
}

// -- how it looks ------------------------------------------------------------------------------------------

Node Desktop::view(const Model& m) {
    auto desk = (box() | width(pct(100)) | height(pct(100))
                 | gradient<GradientStop{0.0f, rgb<0x1e1e2e>}, GradientStop{0.55f, rgb<0x3a2f55>}, GradientStop{1.0f, rgb<0x74506f>}>({0, 0}, {1, 1}))
                    .build();
    const auto sheet_of = [&](Vec4 r) {
        return (box() | absolute(r.x + 8, r.y + 8) | size(std::max(0.0f, r.z - 16), std::max(0.0f, r.w - 16)) | radius(12)
                | bg(mauve.fade(0.25f)) | border(2, mauve.fade(0.8f)))
            .build();
    };

    if (!m.stack.mine()) {
        for (const auto& n : m.scene.nodes)
            if (const auto t = m.textures.find(n.window); n.shown && t != m.textures.end())
                desk.add_child((image(t->second) | absolute(static_cast<float>(n.rect.left()), static_cast<float>(n.rect.top()))
                                | size(static_cast<float>(n.rect.size.width), static_cast<float>(n.rect.size.height)))
                                   .build());
        desk.add_child(panel_view(m));
        return desk;
    }

    const auto& frames = m.stack.frames();
    const auto held = m.stack.dragging();
    bool any = false;
    for (const auto& f : frames) {
        const auto* w = m.stack.window(f.window);
        const auto s = m.seen.find(f.window);
        if (!w || !f.placed) continue;
        any = true;
        if (f.minimized && (s == m.seen.end() || !s->second.animating())) continue;
        if (m.preview && held == f.window) desk.add_child(sheet_of(m.preview->value()));
        desk.add_child(window(m, f, *w));
    }
    if (!any && !m.launcher.open)
        desk.add_child((v(text<"Nothing open yet"> | font(22) | semibold | fg(text_c.fade(0.85f)),
                          text<"Press Super, or the button at the bottom left, to start something"> | font(14) | fg(subtext))
                        | gap(8) | absolute(0, 0) | size(static_cast<float>(m.screen.width), static_cast<float>(m.screen.height - panel_height))
                        | align(Align::center) | justify(Justify::center))
                           .build());
    if (!covered(m)) desk.add_child(panel_view(m));
    for (const auto& n : m.scene.nodes)
        if (const auto t = m.textures.find(n.window); n.popup && t != m.textures.end())
            desk.add_child((image(t->second) | absolute(static_cast<float>(n.rect.left()), static_cast<float>(n.rect.top()))
                            | size(static_cast<float>(n.rect.size.width), static_cast<float>(n.rect.size.height)))
                               .build());
    if (m.launcher.open) desk.add_child(menu_view(m));
    if (m.context) desk.add_child(context_view(m));
    if (m.switcher) desk.add_child(switcher_view(m));
    if (!m.notice.empty()) desk.add_child(notice_view(m.notice, {m.screen.width, m.screen.height - panel_height}));
    return desk;
}

}  // namespace i4::head
