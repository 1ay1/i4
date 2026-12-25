// src/head/desktop.cpp — what a key, a press and a movement do (desktop.hpp).
//
// The session is told of the pointer only while it is over an application's
// own pixels: a title bar lies over other windows, and what is under it must
// not feel the pointer. A press the shell takes never reaches the session.
#include "desktop.hpp"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <utility>

#include "keys.hpp"

namespace i4::head {

namespace {

using Cmd = Desktop::Cmd;
using Model = Desktop::Model;
using On = Desktop::Hit::On;
using manager::Direction;
using manager::Fill;
namespace edge = manager::edge;

/// A window opening, and one being put away.
constexpr mayag::Spring kMove{420.0f, 38.0f}, kFade{380.0f, 39.0f};
/// Where no window is.
constexpr Desktop::At kNowhere{-100'000, -100'000};
/// The left button, by evdev.
constexpr std::uint32_t kLeft = 0x110;
/// xkb's real modifiers, whose places are the same in every keymap.
constexpr std::uint32_t kMod1 = 1u << 3, kMod4 = 1u << 6;
constexpr std::uint32_t kLeftMeta = 125, kRightMeta = 126;

Cmd say(link::Up u) { return Say{std::move(u)}; }
Cmd batch(std::vector<Cmd> out) { return out.empty() ? Cmd::none() : Cmd::batch(std::move(out)); }

mayag::Vec4 vec(Desktop::Area r) {
    return {static_cast<float>(r.left()), static_cast<float>(r.top()), static_cast<float>(r.size.width),
            static_cast<float>(r.size.height)};
}

void look_at_clock(Model& m) {
    const std::time_t now = std::time(nullptr);
    std::tm local{};
#if defined(_WIN32)
    ::localtime_s(&local, &now);
#else
    ::localtime_r(&now, &local);
#endif
    char text[64];
    m.time.assign(text, std::strftime(text, sizeof text, "%H:%M", &local));
    m.date.assign(text, std::strftime(text, sizeof text, "%a %d %b", &local));
}

/// Every window toward where the manager has it now.
void settle(Model& m) {
    const auto tasks = Desktop::tasks(m);
    const auto held = m.stack.dragging();
    for (const auto& f : m.stack.frames()) {
        if (!f.placed) continue;
        const auto rect = m.stack.outer(f);
        auto [at, fresh] = m.moving.try_emplace(f.window);
        auto& seen = m.seen[f.window];
        if (f.minimized) {
            const auto t = std::ranges::find(tasks, f.window);
            if (t != tasks.end()) at->second.to(vec(Desktop::task(m, static_cast<std::size_t>(t - tasks.begin()))));
            seen.to(0.0f);
            continue;
        }
        if (fresh) at->second.snap(vec(rect.inset(std::min(rect.size.width, rect.size.height) / 24)));
        if (held == f.window) at->second.snap(vec(rect));
        else at->second.to(vec(rect));
        seen.to(1.0f);
    }
    std::erase_if(m.moving, [&](const auto& x) { return m.stack.frame(x.first) == nullptr; });
    std::erase_if(m.seen, [&](const auto& x) { return m.stack.frame(x.first) == nullptr; });
    if (m.context && !m.stack.frame(m.context->window)) m.context.reset();
    if (m.switcher) {
        std::erase_if(m.switcher->windows, [&](auto w) { return m.stack.frame(w) == nullptr; });
        if (m.switcher->windows.empty()) m.switcher.reset();
        else m.switcher->at = std::min(m.switcher->at, m.switcher->windows.size() - 1);
    }

    if (const auto to = m.stack.snap(); to != Fill::none && held) {
        if (!m.preview) m.preview.emplace().snap(vec(m.stack.outer(*m.stack.frame(*held))));
        m.preview->to(vec(m.stack.area(to)));
    } else {
        m.preview.reset();
    }
}

/// Done, and drawn in this frame.
Cmd order(Model& m, manager::Orders orders) {
    settle(m);
    return orders.empty() ? Cmd{} : Cmd{Order{std::move(orders)}};
}

void close_menus(Model& m) {
    m.launcher.hide();
    m.context.reset();
}

void toggle_menu(Model& m) {
    const bool was = m.launcher.open;
    close_menus(m);
    if (was) return;
    m.launcher.show(m.apps);
    m.menu_top = 0;
}

/// The selected row stays on screen.
void follow(Model& m) {
    const auto rows = Desktop::menu_rows(m);
    if (m.launcher.selected < m.menu_top) m.menu_top = m.launcher.selected;
    if (m.launcher.selected >= m.menu_top + rows) m.menu_top = m.launcher.selected + 1 - rows;
}

Cmd launch(Model& m) {
    const auto pick = m.launcher.choice();
    m.launcher.hide();
    if (!pick || *pick >= m.apps.size()) return {};
    return order(m, m.stack.spawn(command(m.apps[*pick], m.terminal)));
}

Cmd choose(Model& m, Desktop::Choice what) {
    const auto w = std::exchange(m.context, std::nullopt)->window;
    using enum Desktop::Choice;
    switch (what) {
        case minimize: return order(m, m.stack.minimize(w));
        case maximize: return order(m, m.stack.toggle_maximize(w));
        case left: return order(m, m.stack.fill(w, Fill::left));
        case right: return order(m, m.stack.fill(w, Fill::right));
        case fullscreen: return order(m, m.stack.toggle_fullscreen(w));
        case close: return order(m, m.stack.close(w));
    }
    return {};
}

// -- Alt+Tab ----------------------------------------------------------------------------

Cmd pick_window(Model& m) {
    const auto s = *std::exchange(m.switcher, std::nullopt);
    return order(m, m.stack.activate(s.windows[s.at]));
}

Cmd switch_windows(Model& m, int by, std::uint32_t held) {
    if (!m.switcher) {
        close_menus(m);
        Model::Switcher s;
        const auto& frames = m.stack.frames();
        for (auto f = frames.rbegin(); f != frames.rend(); ++f)
            if (f->placed) s.windows.push_back(f->window);
        if (s.windows.empty()) return {};
        s.held = held;
        // With nothing active, the last used is the first, not the second.
        if (m.stack.active() == 0) by = by > 0 ? 0 : by;
        m.switcher = std::move(s);
    }
    auto& s = *m.switcher;
    const auto n = static_cast<long>(s.windows.size());
    s.at = static_cast<std::size_t>(((static_cast<long>(s.at) + by) % n + n) % n);
    // Where a release is never seen, it cannot wait for one.
    return m.raw_keyboard ? Cmd{} : pick_window(m);
}

// -- keys --------------------------------------------------------------------------------

/// What the desktop does with a key press. `took`: no application gets it.
Cmd command(Model& m, const mayag::KeyEvent& k, bool& took) {
    using K = mayag::Key;
    took = true;
    m.swallow.clear();
    const auto c = chord(k);
    const bool shift = k.mods.shift;

    if (m.stack.dragging() && k.key == K::escape) return order(m, m.stack.cancel());
    if (m.switcher) {
        switch (k.key) {
            case K::escape: m.switcher.reset(); return {};
            case K::enter: return pick_window(m);
            case K::tab: return switch_windows(m, shift ? -1 : 1, 0);
            case K::up:
            case K::left: return switch_windows(m, -1, 0);
            case K::down:
            case K::right: return switch_windows(m, 1, 0);
            default: return {};
        }
    }
    if (m.context) {
        m.context.reset();
        if (k.key == K::escape) return {};
    }

    if (c) {
        const auto mod = wm::Mods{m.mod}, alt = wm::Mods{wm::Mod::alt};
        const auto is = [&](wm::Mods mods, std::string_view key) { return c->mods == mods && c->key == key; };
        const auto active = m.stack.active();
        if (is(alt, "Tab") || is(alt | wm::Mod::shift, "Tab")) return switch_windows(m, shift ? -1 : 1, kMod1);
        if (is(mod, "Tab") || is(mod | wm::Mod::shift, "Tab"))
            return switch_windows(m, shift ? -1 : 1, m.mod == wm::Mod::super ? kMod4 : kMod1);
        if (is(alt, "space") || is(alt, "F1") || is(mod, "space")) {
            m.swallow = c->key;
            toggle_menu(m);
            return {};
        }
        if (is(alt, "F4") || is(mod, "q")) {
            m.swallow = c->key;
            return active != 0 ? order(m, m.stack.close(active)) : Cmd{};
        }
        if (is(mod, "d")) {
            m.swallow = c->key;
            close_menus(m);
            return order(m, m.stack.show_desktop());
        }
        if (is(mod, "Return")) return order(m, m.stack.spawn(m.terminal));
        if (active != 0) {
            if (is(mod, "Left")) return order(m, m.stack.push(active, Direction::left));
            if (is(mod, "Right")) return order(m, m.stack.push(active, Direction::right));
            if (is(mod, "Up")) return order(m, m.stack.push(active, Direction::up));
            if (is(mod, "Down")) return order(m, m.stack.push(active, Direction::down));
        }
    }

    if (m.launcher.open) {
        switch (k.key) {
            case K::escape: m.launcher.hide(); return {};
            case K::enter: return launch(m);
            case K::up: m.launcher.move(-1); break;
            case K::down:
            case K::tab: m.launcher.move(+1); break;
            case K::backspace: m.launcher.erase(m.apps); break;
            default: return {};  // printable keys arrive as TextEvent
        }
        follow(m);
        return {};
    }
    took = false;
    return {};
}

// -- the pointer ----------------------------------------------------------------------------

/// wp_cursor_shape_device_v1.shape.
std::uint32_t shape(const Desktop::Hit& h) {
    if (h.on != On::edge) return 1;
    switch (h.edges) {
        case edge::left:
        case edge::right: return 26;
        case edge::top:
        case edge::bottom: return 27;
        case edge::top | edge::right:
        case edge::bottom | edge::left: return 28;
        default: return 29;
    }
}

/// An application's own pixels.
bool to_session(const Desktop::Hit& h) { return h.on == On::client || h.on == On::popup || h.on == On::other; }

void show_cursor(Model& m, std::vector<Cmd>& out) {
    // 0: the application's own.
    const std::uint32_t want = to_session(m.over) ? 0 : shape(m.over);
    if (want == m.cursor) return;
    m.cursor = want;
    out.push_back(ShowCursor{want == 0 ? m.client_cursor : link::down::Cursor{link::down::CursorShape{want}}});
}

/// The pointer is here now, or what is under it changed.
void feel(Model& m, std::vector<Cmd>& out) {
    m.over = Desktop::hit(m, m.pointer);
    if (m.over.on == On::app) m.launcher.selected = m.over.row;
    if (m.over.on == On::window && m.switcher) m.switcher->at = m.over.row;
    show_cursor(m, out);
    if (to_session(m.over)) {
        m.inside = true;
        out.push_back(say(link::up::Motion{m.pointer}));
    } else if (std::exchange(m.inside, false)) {
        out.push_back(say(link::up::Motion{kNowhere}));
    }
}

}  // namespace

// -- the program -----------------------------------------------------------------------------------

Cmd Desktop::init(Model& m) {
    m.mod = options.mod;
    m.terminal = options.terminal;
    m.stack = manager::Stack{manager::Look{.title = title_height, .panel = panel_height}};
    look_at_clock(m);
    return Cmd{mayag::SetTitle{"i4"}};
}

Cmd Desktop::update(Model& m, Heard h) {
    if (auto* c = std::get_if<link::down::Cursor>(&h.message)) {
        // It speaks for the application under the pointer: not for an edge.
        m.client_cursor = std::move(*c);
        if (m.cursor != 0) return {};
        return ShowCursor{m.client_cursor};
    }
    const bool apps = std::holds_alternative<link::down::Apps>(h.message);
    auto cmd = Head::update(m, std::move(h));
    if (apps) m.menu_top = 0;
    return cmd;
}

Cmd Desktop::update(Model& m, manager::News n) {
    // A press of ours comes back as news of a click: it was dealt with here.
    if (std::holds_alternative<manager::news::Interacted>(n) && m.echoes > 0) return --m.echoes, Cmd{};
    const bool first = !m.stack.attached();
    std::vector<Cmd> out;
    auto orders = m.stack.hear(std::move(n));
    if (first && m.stack.attached()) out.push_back(Resize{m.screen});
    out.push_back(order(m, std::move(orders)));

    for (const auto& w : m.stack.wishes()) {
        const bool held = m.through.contains(kLeft) && m.through_to == w.window;
        // From where it was pressed: the hand did not wait for the asking.
        if (w.what == manager::Ask::move && held) out.push_back(order(m, m.stack.begin_move(w.window, m.pressed)));
        if (w.what == manager::Ask::resize && held) out.push_back(order(m, m.stack.begin_resize(w.window, w.value, m.pressed)));
        if (w.what != manager::Ask::menu && held) out.push_back(order(m, m.stack.drag(m.pointer)));
        if (w.what == manager::Ask::menu) m.context = Model::Context{w.window, m.pointer};
    }

    for (auto it = m.textures.begin(); it != m.textures.end();) {
        if (first || m.stack.window(it->first.value) || m.scene.has_popup(it->first)) {
            ++it;
            continue;
        }
        out.push_back(mayag::ReleaseImage{texture_of(it->first)});
        out.push_back(Forget{it->first});
        it = m.textures.erase(it);
    }
    if (!m.stack.dragging() && m.through.empty()) feel(m, out);
    return batch(std::move(out));
}

Cmd Desktop::update(Model& m, Scene s) {
    // (A popup's texture goes with it; and what is under the pointer may be new.)
    auto cmd = Head::update(m, std::move(s));
    std::vector<Cmd> out;
    out.push_back(std::move(cmd));
    if (m.stack.attached() && !m.stack.dragging() && m.through.empty()) feel(m, out);
    return batch(std::move(out));
}

Cmd Desktop::update(Model& m, KeyInput k) {
    m.raw_keyboard = true;
    if (!m.stack.attached()) return {};
    if (k.key.key == mayag::Key::super || k.code == kLeftMeta || k.code == kRightMeta) {
        // Super by itself opens the launcher, when it is let go.
        if (k.pressed) m.super_alone = true;
        else if (std::exchange(m.super_alone, false)) toggle_menu(m);
        return {};
    }
    m.super_alone = false;
    const auto mods = head::mods(k.key.mods);
    if (!k.pressed) {
        // A release goes where its press went.
        if (m.taken.erase(k.code) != 0 || m.held.erase(k.code) == 0) return {};
        return say(link::up::Key{k.code, false, mods});
    }
    if (m.held.contains(k.code) || m.taken.contains(k.code)) return {};
    bool took = false;
    auto cmd = m.stack.mine() ? command(m, k.key, took) : Cmd{};
    if (took) {
        m.taken.insert(k.code);
        return cmd;
    }
    m.held.insert(k.code);
    return Cmd::batch(std::move(cmd), say(link::up::Key{k.code, true, mods}));
}

Cmd Desktop::update(Model& m, ModsInput k) {
    auto cmd = Head::update(m, k);
    if (m.switcher && m.switcher->held != 0 && (k.mods.depressed & m.switcher->held) == 0)
        return Cmd::batch(std::move(cmd), pick_window(m));
    return cmd;
}

Cmd Desktop::update(Model& m, KeyboardLeft k) {
    m.switcher.reset();
    m.super_alone = false;
    return Head::update(m, k);
}

Cmd Desktop::update(Model& m, mayag::KeyEvent k) {
    if (!m.stack.mine()) return {};
    if (m.raw_keyboard) {
        // Presses came through KeyInput. The desktop's own lists repeat.
        using K = mayag::Key;
        const bool list = k.key == K::up || k.key == K::down || k.key == K::tab || k.key == K::backspace;
        if (!k.repeat || !list || !(m.launcher.open || m.switcher)) return {};
        bool took = false;
        return command(m, k, took);
    }
    bool took = false;
    auto cmd = command(m, k, took);
    if (took) return cmd;
    const auto code = evdev(k.key);
    if (!code) return cmd;
    const auto mods = head::mods(k.mods);
    return Cmd::batch(std::move(cmd), say(link::up::Key{*code, true, mods}), say(link::up::Key{*code, false, mods}));
}

Cmd Desktop::update(Model& m, mayag::TextEvent t) {
    // The text of a chord is part of it (head.hpp, Model::swallow).
    const auto twin = std::exchange(m.swallow, {});
    if (t.text.size() == 1 && ((twin == "space" && t.text == " ") || (twin.size() == 1 && (t.text[0] | 0x20) == (twin[0] | 0x20))))
        return {};
    if (!m.launcher.open) return {};
    m.launcher.type(m.apps, t.text);
    m.menu_top = 0;
    return {};
}

Cmd Desktop::update(Model& m, ScrollInput s) {
    if (m.launcher.open && s.scroll.dy != 0) {
        const auto most = m.launcher.shown.size() - std::min(m.launcher.shown.size(), menu_rows(m));
        m.menu_top = s.scroll.dy > 0 ? std::min(m.menu_top + 1, most) : m.menu_top - std::min<std::size_t>(m.menu_top, 1);
        std::vector<Cmd> out;
        feel(m, out);
        return batch(std::move(out));
    }
    return m.inside ? say(s.scroll) : Cmd{};
}

Cmd Desktop::update(Model& m, mayag::ScrollEvent s) {
    if (m.raw_keyboard) return {};
    link::up::Scroll out;
    out.dx = static_cast<std::int32_t>(-s.delta.x * 256.0f);
    out.dy = static_cast<std::int32_t>(-s.delta.y * 256.0f);
    return update(m, ScrollInput{out});
}

Cmd Desktop::update(Model& m, mayag::MouseMove e) {
    m.pointer = {static_cast<std::int32_t>(e.position.x), static_cast<std::int32_t>(e.position.y)};
    if (!m.stack.attached()) return {};
    if (m.stack.dragging()) return order(m, m.stack.drag(m.pointer));
    std::vector<Cmd> out;
    if (!m.through.empty()) {
        // Pressed in a window, it has the pointer until it is let go: text is
        // selected, and a slider moved, past its edge.
        if (const auto* f = m.stack.frame(m.through_to); f && !m.scene.popup_at(m.pointer)) {
            const auto c = m.stack.content(*f);
            out.push_back(say(link::up::Motion{{std::clamp(m.pointer.x, c.left(), c.right() - 1),
                                                std::clamp(m.pointer.y, c.top(), c.bottom() - 1)}}));
            return batch(std::move(out));
        }
    }
    feel(m, out);
    return batch(std::move(out));
}

Cmd Desktop::update(Model& m, mayag::MouseDown e) {
    using mayag::MouseButton;
    m.pointer = {static_cast<std::int32_t>(e.position.x), static_cast<std::int32_t>(e.position.y)};
    m.super_alone = false;
    if (!m.stack.attached() || m.stack.dragging()) return {};
    std::vector<Cmd> out;
    feel(m, out);
    const auto h = m.over;
    const bool left = e.button == MouseButton::left, right = e.button == MouseButton::right, middle = e.button == MouseButton::middle;
    const auto then = [&](Cmd cmd) {
        out.push_back(std::move(cmd));
        return batch(std::move(out));
    };
    const auto to_client = [&] {
        m.through.insert(evdev(e.button));
        m.through_to = h.window;
        m.pressed = m.pointer;
        ++m.echoes;
        out.push_back(say(link::up::Button{evdev(e.button), true}));
    };

    if (!m.stack.mine()) {
        if (h.on == On::panel && left) return then(order(m, m.stack.claim()));
        if (h.on == On::other) to_client();
        return batch(std::move(out));
    }
    if (m.switcher) {
        if (h.on == On::window) return then(pick_window(m));
        if (h.on != On::switcher) m.switcher.reset();
        return batch(std::move(out));
    }
    if (h.on == On::choice) return then(left ? choose(m, choices[h.row]) : Cmd{});
    if (h.on == On::app) {
        m.launcher.selected = h.row;
        return then(left ? launch(m) : Cmd{});
    }
    if (h.on == On::leave) return then(left ? Cmd::quit(0) : Cmd{});
    if (h.on == On::menu || h.on == On::context) return batch(std::move(out));
    if (h.on == On::start) {
        toggle_menu(m);
        return batch(std::move(out));
    }
    // Anywhere else puts the menus away, and does what it does.
    close_menus(m);
    if (h.on == On::popup) {
        to_client();
        return batch(std::move(out));
    }
    // An application's too, whose session does not hear of a press on the shell.
    if (!to_session(h) && std::ranges::any_of(m.scene.nodes, &Scene::Node::popup)) {
        out.push_back(say(link::up::Button{kLeft, true}));
        out.push_back(say(link::up::Button{kLeft, false}));
    }

    switch (h.on) {
        case On::client: {
            const bool ours = head::mods(e.mods).has(m.mod);
            if (ours && left) return then(order(m, m.stack.begin_move(h.window, m.pointer)));
            if (ours && right) {
                // By the nearest corner.
                const auto mid = m.stack.outer(*m.stack.frame(h.window)).center();
                const auto edges = (m.pointer.x < mid.x ? edge::left : edge::right) | (m.pointer.y < mid.y ? edge::top : edge::bottom);
                return then(order(m, m.stack.begin_resize(h.window, edges, m.pointer)));
            }
            // It has the keyboard before the press arrives.
            if (m.stack.active() != h.window) out.push_back(order(m, m.stack.activate(h.window)));
            to_client();
            break;
        }
        case On::title:
            if (left && e.click_count == 2) return then(order(m, m.stack.toggle_maximize(h.window)));
            if (left) return then(order(m, m.stack.begin_move(h.window, m.pointer)));
            if (right) {
                out.push_back(order(m, m.stack.activate(h.window)));
                m.context = Model::Context{h.window, m.pointer};
            }
            break;
        case On::edge:
            if (left) return then(order(m, m.stack.begin_resize(h.window, h.edges, m.pointer)));
            break;
        case On::close:
        case On::maximize:
        case On::minimize:
            // Done when it is let go, if it still is there.
            if (left) m.armed = h;
            break;
        case On::task:
            if (left) return then(order(m, m.stack.active() == h.window ? m.stack.minimize(h.window) : m.stack.activate(h.window)));
            if (middle) return then(order(m, m.stack.close(h.window)));
            if (right) m.context = Model::Context{h.window, m.pointer};
            break;
        case On::peek:
            if (left) return then(order(m, m.stack.show_desktop()));
            break;
        default: break;
    }
    return batch(std::move(out));
}

Cmd Desktop::update(Model& m, mayag::MouseUp e) {
    m.pointer = {static_cast<std::int32_t>(e.position.x), static_cast<std::int32_t>(e.position.y)};
    std::vector<Cmd> out;
    const auto button = evdev(e.button);
    // (Super and the right button size a window too.)
    if (m.stack.dragging()) out.push_back(order(m, m.stack.drop()));
    if (m.through.erase(button) != 0) out.push_back(say(link::up::Button{button, false}));
    if (const auto armed = std::exchange(m.armed, std::nullopt); armed && armed == hit(m, m.pointer)) {
        if (armed->on == On::close) out.push_back(order(m, m.stack.close(armed->window)));
        if (armed->on == On::maximize) out.push_back(order(m, m.stack.toggle_maximize(armed->window)));
        if (armed->on == On::minimize) out.push_back(order(m, m.stack.minimize(armed->window)));
    }
    if (m.stack.attached() && m.through.empty() && !m.stack.dragging()) feel(m, out);
    return batch(std::move(out));
}

Cmd Desktop::update(Model& m, mayag::ResizeEvent e) {
    m.screen = {std::max(1, static_cast<std::int32_t>(e.size.x)), std::max(1, static_cast<std::int32_t>(e.size.y))};
    std::vector<Cmd> out;
    if (m.stack.attached()) out.push_back(Resize{m.screen});
    const auto scale = options.remote ? std::max(1, static_cast<std::int32_t>(e.dpi_scale + 0.5f)) : 1;
    if (std::exchange(m.scale, scale) != scale && m.caps) {
        m.caps->scale = scale;
        out.push_back(say(*m.caps));
    }
    return batch(std::move(out));
}

Cmd Desktop::update(Model& m, Head::Tick t) {
    for (auto& [w, at] : m.moving) at.step(t.dt, kMove);
    for (auto& [w, seen] : m.seen) seen.step(t.dt, kFade);
    if (m.preview) m.preview->step(t.dt, kMove);
    look_at_clock(m);
    return {};
}

Desktop::Sub Desktop::subscribe(const Model& m) {
    const auto going = [](const auto& all) { return std::ranges::any_of(all, [](const auto& x) { return x.second.animating(); }); };
    const bool moving = going(m.moving) || going(m.seen) || (m.preview && m.preview->animating());
    return Sub::batch(mayag::when(moving, Sub::on_frame([](double dt) -> Msg { return Head::Tick{dt}; })),
                      Sub::every(std::chrono::milliseconds{1000}, Msg{Head::Tick{0.0}}));
}

}  // namespace i4::head
