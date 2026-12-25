// src/server/session_input.cpp — where a key, a click and a movement go.
//
// To the manager, if a peer manages and bound them; else to whoever has the
// keyboard or the pointer. After a binding, input waits until the manager
// has answered it: the key typed right after a chord meets what it did.
#include <algorithm>
#include <chrono>

#include "i4/base/match.hpp"
#include "turn.hpp"

namespace i4::server {

namespace {

using Cmd = Session::Cmd;
using Model = Session::Model;
using Said = Session::Said;

/// How long input is held for a manager that does not answer.
constexpr std::chrono::milliseconds kHold{200};
/// wp_cursor_shape_device_v1.shape default, the arrow.
constexpr std::uint32_t kArrow = 1;

wm::Mods mods_of(const Session::Head& h, const Said& s) {
    if (h.exact && h.keysyms) {
        const auto down = h.mods.depressed | h.mods.latched | h.mods.locked;
        wm::Mods out;
        if (down & h.keysyms->shift) out |= wm::Mod::shift;
        if (down & h.keysyms->ctrl) out |= wm::Mod::ctrl;
        if (down & h.keysyms->alt) out |= wm::Mod::alt;
        if (down & h.keysyms->super) out |= wm::Mod::super;
        return out;
    }
    if (const auto* k = std::get_if<link::up::Key>(&s.input)) return k->mods;
    return h.peer == PeerId{} ? h.coarse : s.mods;
}

/// The binding this key or button is, if the manager took it.
std::optional<std::uint32_t> bound(const Model& m, const Said& s, bool button, std::uint32_t code) {
    const auto manager = peer_manager(m);
    if (!manager || m.rule.bindings.empty()) return std::nullopt;
    const auto& h = m.heads.at(s.head);
    // A manager saw its own devices' input before it sent it here.
    if (h.peer != PeerId{} && h.peer == m.managers.at(*manager).peer) return std::nullopt;
    const auto mods = mods_of(h, s);
    const std::uint32_t sym = !button && h.keysyms && code < h.keysyms->sym.size() ? h.keysyms->sym[code] : 0;
    for (const auto& [id, b] : m.rule.bindings) {
        if (b.mods != mods) continue;
        switch (b.by) {
            case say::By::key: if (!button && b.code == code) return id; break;
            case say::By::sym: if (sym != 0 && b.code == sym) return id; break;
            case say::By::button: if (button && b.code == code) return id; break;
        }
    }
    return std::nullopt;
}

/// A bound chord went down or up. The manager is told, and everything after
/// it waits for its answer.
void fire(Turn& t, std::uint32_t binding, fact::Press state, std::uint32_t time) {
    auto& m = t.m;
    if (++m.bindings == 0) ++m.bindings;
    m.holding = m.bindings;
    t.run(fx::Hold{true});
    t.tell_manager(fact::Binding{m.bindings, binding, state, time});
    t.run(Cmd::after("held", kHold, ev::HeldLong{m.bindings}));
}

/// `code` went up: if a binding had taken it, so it does its release.
bool release_taken(Turn& t, HeadId head, std::uint32_t code, std::uint32_t time) {
    const auto it = t.m.taken.find({head, code});
    if (it == t.m.taken.end()) return false;
    const auto was = it->second;
    t.m.taken.erase(it);
    if (was.term == t.m.term) fire(t, was.binding, fact::Press::released, time);
    return true;
}

void key(Turn& t, const Said& s, const link::up::Key& k, bool match_bindings) {
    auto& m = t.m;
    auto& h = m.heads.at(s.head);
    h.coarse = k.mods;
    if (!k.pressed) {
        if (release_taken(t, s.head, k.code, s.time)) return;
    } else {
        if (m.taken.contains({s.head, k.code})) return;
        for (auto& [which, taken] : m.taken)
            if (!taken.button && !taken.interrupted && taken.term == m.term) {
                taken.interrupted = true;
                t.tell_manager(fact::Binding{0, taken.binding, fact::Press::interrupted, s.time});
            }
        if (const auto id = match_bindings ? bound(m, s, false, k.code) : std::nullopt) {
            m.taken[{s.head, k.code}] = {*id, m.term, false};
            return fire(t, *id, fact::Press::pressed, s.time);
        }
    }
    if (k.pressed) h.held.insert(k.code); else h.held.erase(k.code);
    // Another head's keyboard starts typing: clients switch to its layout
    // and modifier state before its first key.
    if (m.typist != s.head && h.keyboard) {
        m.typist = s.head;
        t.run(fx::Keyboard{*h.keyboard});
        t.run(fx::Modifiers{h.mods});
    }
    t.run(fx::Key{k.code, k.pressed, k.mods});
}

/// The pointer is under nobody's hand but the applications' again.
void regain(Turn& t) {
    auto& m = t.m;
    t.run(fx::Cursor{kArrow});
    if (!m.pointer_at) return;
    const auto p = m.desk.hit(*m.pointer_at);
    m.pointer = p.window;
    t.run(p);
}

void button(Turn& t, const Said& s, const link::up::Button& b, bool match_bindings) {
    auto& m = t.m;
    const std::pair which{s.head, b.button};
    if (b.pressed) m.buttons.insert(which); else m.buttons.erase(which);
    const bool took = !b.pressed && release_taken(t, s.head, b.button, s.time);
    if (m.rule.grab) {
        if (m.buttons.empty()) {
            m.rule.grab = false;
            t.tell_manager(fact::DragEnd{});
            regain(t);
        }
        return;
    }
    if (took) return;
    if (!b.pressed) {
        if (m.passed.erase(which) != 0) t.run(fx::Button{b.button, false});
        return;
    }
    if (const auto id = match_bindings ? bound(m, s, true, b.button) : std::nullopt) {
        m.taken[which] = {*id, m.term, true};
        return fire(t, *id, fact::Press::pressed, s.time);
    }
    // A click in a menu is one in its window. Elsewhere, it closes the menu.
    const auto window = m.pointer ? m.desk.window_of(*m.pointer) : std::nullopt;
    dismiss(t, window);
    publish(t);
    if (window) {
        t.tell_all(fact::Interacted{*window});
        // Click to focus, as in i3.
        if (builtin_manages(m) && m.desk.focus != window) step(t, wm::ev::WindowActivated{*window});
    }
    m.passed.insert(which);
    t.run(fx::Button{b.button, true});
}

void motion(Turn& t, const link::up::Motion& mo) {
    auto& m = t.m;
    m.pointer_at = mo.at;
    if (m.rule.grab) return t.tell_manager(fact::Drag{mo.at});
    const auto p = m.desk.hit(mo.at);
    const bool entered = p.window && p.window != m.pointer;
    m.pointer = p.window;
    t.run(p);
    if (entered)
        if (const auto window = m.desk.window_of(*p.window)) t.tell_all(fact::Entered{*window});
}

void route(Turn& t, const Said& s, bool match_bindings) {
    auto& m = t.m;
    if (!m.heads.contains(s.head)) return;
    match(
        s.input, [&](const link::up::Key& k) { key(t, s, k, match_bindings); },
        [&](const link::up::Keyboard& k) {
            auto& h = m.heads.at(s.head);
            h.keyboard = k;
            h.keysyms.reset();
            want_keysyms(t, s.head);
            if (!m.typist || m.typist == s.head) {
                m.typist = s.head;
                t.run(fx::Keyboard{k});
            }
        },
        [&](const link::up::Modifiers& k) {
            auto& h = m.heads.at(s.head);
            h.mods = k;
            h.exact = true;
            if (m.typist == s.head) t.run(fx::Modifiers{k});
        },
        [&](const link::up::Scroll& x) {
            if (!m.rule.grab) t.run(fx::Scroll{x});
        },
        [&](const link::up::Motion& mo) { motion(t, mo); }, [&](const link::up::Button& b) { button(t, s, b, match_bindings); });
}

}  // namespace

void want_keysyms(Turn& t, HeadId head) {
    const auto& h = t.m.heads.at(head);
    const bool presenter = h.welcomed && h.peer != PeerId{};
    if (h.keysyms || presenter || !peer_manager(t.m) || t.m.rule.bindings.empty()) return;
    t.run(fx::ReadKeymap{head, h.keyboard});
}

void input(Turn& t, Said said) {
    auto& m = t.m;
    if (!m.holding && m.waiting.empty()) return route(t, said, true);
    // A position: only the newest matters.
    if (is<link::up::Motion>(said.input) && !m.waiting.empty() && m.waiting.back().head == said.head &&
        is<link::up::Motion>(m.waiting.back().input))
        m.waiting.back() = std::move(said);
    else
        m.waiting.push_back(std::move(said));
}

void resume(Turn& t) {
    auto& q = t.m.waiting;
    while (!t.m.holding && !q.empty()) {
        const auto said = std::move(q.front());
        q.pop_front();
        route(t, said, true);
    }
}

void let_go(Turn& t, HeadId head) {
    auto& m = t.m;
    // It is not here to wait: what it sent happens now, to applications.
    std::vector<Said> last;
    std::erase_if(m.waiting, [&](Said& s) {
        if (s.head != head) return false;
        last.push_back(std::move(s));
        return true;
    });
    for (const auto& s : last) route(t, s, false);
    for (auto code : m.heads.at(head).held) t.run(fx::Key{code, false, {}});
    std::vector<std::pair<std::uint32_t, bool>> down;
    for (const auto& [which, taken] : m.taken)
        if (which.first == head && !taken.button) down.emplace_back(which.second, false);
    for (const auto& [h, code] : m.buttons)
        if (h == head) down.emplace_back(code, true);
    for (const auto& [code, is_button] : down) {
        if (is_button) route(t, {head, link::up::Button{code, false}}, false);
        else (void)release_taken(t, head, code, 0);
    }
}

void grab(Turn& t, std::uint32_t shape) {
    auto& m = t.m;
    if (!m.rule.grab) {
        if (m.buttons.empty()) return t.tell_manager(fact::DragEnd{});
        m.rule.grab = true;
        // To applications the pointer has left, buttons and all.
        m.passed.clear();
        if (m.pointer) {
            m.pointer.reset();
            t.run(fx::PointerAt{std::nullopt, {}});
        }
        if (m.pointer_at) t.tell_manager(fact::Drag{*m.pointer_at});
    }
    t.run(fx::Cursor{shape});
}

void ungrab(Turn& t) {
    if (!t.m.rule.grab) return;
    t.m.rule.grab = false;
    regain(t);
}

Cmd Session::update(Model& m, ev::KeysymsKnown e) {
    if (const auto it = m.heads.find(e.head); it != m.heads.end()) it->second.keysyms = std::move(e.keysyms);
    return {};
}

Cmd Session::update(Model& m, ev::HeldLong e) {
    if (m.holding != e.serial) return {};
    Turn t{m};
    m.holding.reset();
    t.run(fx::Hold{false});
    resume(t);
    return t.done();
}

}  // namespace i4::server
