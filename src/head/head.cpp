// src/head/head.cpp — i4-head's decisions.
//
// Keys: a chord in the bindings is the window manager's (predicted: applied
// to the replica now, sent as a Request); anything else is the focused
// client's (sent as up::Key, evdev). mayag reports presses only, so a key
// sent to a client is a press followed at once by its release — enough for
// typing and shortcuts; held-key semantics (games) need key-up from mayag.
//
// Pointer: positions convert from window pixels to desktop pixels by
// subtracting the bar. A click is the session's to route (it focuses the
// window under the pointer, as in i3).
#include "head.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <utility>

#include "i4/base/match.hpp"
#include "keys.hpp"

namespace i4::head {

namespace {

using Cmd = Head::Cmd;

Cmd say(link::Up u) { return Say{std::move(u)}; }

Cmd batch(std::vector<Cmd> out) { return out.empty() ? Cmd::none() : Cmd::batch(std::move(out)); }

/// The session has said what there is.
bool ready(const Head::Model& m) { return m.manager ? m.manager->attached() : m.replica.ready(); }

/// The scene as an arrangement: what another's manager lets a head know.
wm::Arrangement arranged(const Head::Model& m) {
    wm::Screen screen{};
    screen.rect = {{}, m.screen};
    for (const auto& n : m.scene.nodes) {
        if (n.popup) continue;
        const auto b = n.border;
        const auto& r = n.rect;
        wm::Tile t{};
        t.window = n.window;
        t.frame = {{r.origin.x - b, r.origin.y - b}, {r.size.width + 2 * b, r.size.height + 2 * b}};
        t.content = r;
        t.focused = n.argb == wm::kFocusedColour;
        const auto& known = m.manager->brain().windows;
        if (const auto w = std::ranges::find(known, n.window.value, &manager::Window::id); w != known.end())
            t.label = w->title.empty() ? w->app_id : w->title;
        screen.tiles.push_back(std::move(t));
    }
    wm::Arrangement a{};
    a.screens.push_back(std::move(screen));
    return a;
}

void rearrange(Head::Model& m) {
    m.arranged = !m.manager          ? wm::arrange(m.replica.shown())
                 : m.manager->mine() ? wm::arrange(m.manager->brain().state())
                                     : arranged(m);
    m.motion.retarget(m.arranged);
}

Cmd order(manager::Orders orders) { return orders.empty() ? Cmd{} : Cmd{Order{std::move(orders)}}; }

/// Do this, now: the frame of the keypress shows it.
Cmd act(Head::Model& m, wm::Event event) {
    auto cmd = m.manager ? order(m.manager->act(std::move(event))) : say(m.replica.act(std::move(event)));
    rearrange(m);
    return cmd;
}

/// Run the launcher's selection: `exec`, as a binding would.
Cmd launch(Head::Model& m) {
    const auto pick = m.launcher.choice();
    m.launcher.hide();
    if (!pick || !ready(m)) return {};
    return act(m, wm::ev::Run{wm::Script{wm::cmd::Exec{command(m.apps[*pick], m.terminal)}}});
}

/// Free the textures of windows that are gone.
template <class F>
void forget(Head::Model& m, F exists, std::vector<Cmd>& out) {
    for (auto it = m.textures.begin(); it != m.textures.end();) {
        if (exists(it->first)) {
            ++it;
            continue;
        }
        out.push_back(mayag::ReleaseImage{texture_of(it->first)});  // its copied frames
        out.push_back(Forget{it->first});                           // its imported buffers
        it = m.textures.erase(it);
    }
}

Point<space::Desktop> desktop(mayag::Vec2 p) {
    return {static_cast<std::int32_t>(p.x), static_cast<std::int32_t>(p.y - bar_height)};
}

/// The session should lay out for this screen: a predicted event like any
/// other, so the tiles move in this frame, not after a round trip.
Cmd report_output(Head::Model& m) {
    if (m.manager)
        return ready(m) ? Cmd{Resize{{std::max(1, m.screen.width), std::max(1, m.screen.height - static_cast<std::int32_t>(bar_height))}}}
                        : Cmd{};
    if (!m.replica.ready()) return {};
    const auto h = std::max(1, m.screen.height - static_cast<std::int32_t>(bar_height));
    const auto& outs = m.replica.shown().outputs;
    const std::string name = outs.empty() ? std::string("i4-0") : outs.begin()->second.info.name;
    auto req = m.replica.act(wm::ev::OutputChanged{wm::OutputInfo{name, {0, 0, std::max(1, m.screen.width), h}}});
    rearrange(m);
    return say(std::move(req));
}

/// The window under the pointer, by the arrangement on screen.
std::optional<wm::WindowId> under(const Head::Model& m) {
    const auto p = m.pointer;
    for (const auto& sc : m.arranged.screens)
        for (auto t = sc.tiles.rbegin(); t != sc.tiles.rend(); ++t) {
            const auto& f = t->frame;
            if (p.x >= f.left() && p.x < f.left() + f.size.width && p.y >= f.top() && p.y < f.top() + f.size.height)
                return t->window;
        }
    return std::nullopt;
}

/// Scroll is predicted here: the pixels we have move at once, by the same
/// distance the client will move them (Wayland's smooth scroll is in
/// surface px; I4_NO_PREDICT_SCROLL=1 turns it off). The frame that answers
/// replaces the shifted picture. A shift never exceeds a screen: past that
/// there is nothing to show but what the session sends.
void predict_scroll(Head::Model& m, double dy_px) {
    static const bool off = std::getenv("I4_NO_PREDICT_SCROLL") != nullptr;
    if (off || dy_px == 0.0) return;
    const auto w = under(m);
    if (!w || !m.textures.contains(*w)) return;
    auto& s = m.shifts[*w];
    s = std::clamp(s + static_cast<float>(dy_px), -static_cast<float>(m.screen.height),
                   static_cast<float>(m.screen.height));
}

}  // namespace

Cmd Head::init(Model& m) {
    m.mod = options.mod;
    m.terminal = options.terminal;
    m.bindings = wm::default_bindings(m.mod, options.terminal);
    if (options.peers) {
        m.manager.emplace(manager::Options{.bindings = m.bindings});
        return Cmd{mayag::SetTitle{"i4"}};
    }
    // Hello first. What this head can sample in place follows as up::Caps
    // once the GPU is up (GpuReady); until then clients get shm.
    return Cmd::batch(say(link::Replica::hello()), Cmd{mayag::SetTitle{"i4"}});
}

Cmd Head::update(Model& m, Heard h) {
    std::vector<Cmd> out;
    const bool first = !m.replica.ready();

    if (const auto* c = std::get_if<link::down::Content>(&h.message)) {
        // A new frame. A GPU buffer was imported by the host as this
        // window's texture already (zero copy) and is released when the GPU
        // has finished with it (GpuDone). Copied pixels are uploaded, and
        // the client's memory is free again at once. A frame that came over
        // the network was released by the session when it sent it; over the
        // old link it was also paced by then, and nothing goes back.
        const bool remote = std::holds_alternative<link::down::Encoded>(c->layout) ||
                            std::holds_alternative<link::down::Video>(c->layout);
        const auto tex = texture_of(c->window);
        // A predicted scroll gives way to the client's own: the session's
        // move (buffer px) is how far it really went. Frames that do not
        // answer it (a cursor blink drawn before the scroll) leave it; three
        // in a row mean the client is not scrolling (htop ignores the wheel).
        if (auto sh = m.shifts.find(c->window); sh != m.shifts.end()) {
            const auto* e = std::get_if<link::down::Encoded>(&c->layout);
            if (e && e->scroll) {
                const float moved = static_cast<float>(e->scroll->dy) / static_cast<float>(std::max(1, m.scale));
                const float left = sh->second - moved;
                if (left * sh->second <= 0.0f || std::abs(left) < 1.0f) m.shifts.erase(sh);
                else sh->second = left;
                m.unanswered.erase(c->window);
            } else if (++m.unanswered[c->window] >= 3) {
                m.shifts.erase(sh);
                m.unanswered.erase(c->window);
            }
        }
        if (h.texture != 0) {
            m.textures[c->window] = h.texture;
        } else if (h.patch) {
            m.textures[c->window] = tex;
            out.push_back(mayag::PatchImage{tex, std::move(*h.patch)});
        } else if (h.pixels) {
            m.textures[c->window] = tex;
            out.push_back(mayag::upload(tex, std::move(*h.pixels)));
            if (!remote) out.push_back(say(link::up::Released{c->window, c->generation}));
        } else if (!remote) {
            out.push_back(say(link::up::Released{c->window, c->generation}));
        }
        if (!remote || m.manager || options.peers) out.push_back(say(link::up::Shown{c->window, c->generation}));
        return batch(std::move(out));
    }

    if (auto* cur = std::get_if<link::down::Cursor>(&h.message)) return ShowCursor{std::move(*cur)};
    if (const auto* a = std::get_if<link::down::Apps>(&h.message)) {
        m.apps = a->apps;
        if (m.launcher.open) m.launcher.refilter(m.apps);
        return {};
    }
    if (const auto* n = std::get_if<link::down::Notice>(&h.message)) {
        m.notice = n->text;
        // Keyed: a newer notice replaces this timer, so it gets its full time.
        return Cmd::after("notice", std::chrono::milliseconds{6000}, ClearNotice{});
    }

    if (auto ok = m.replica.receive(h.message); !ok) {
        std::fprintf(stderr, "i4-head: the session refused this head (a different build?)\n");
        return Cmd::quit(1);
    }
    forget(m, [&](wm::WindowId w) { return m.replica.shown().windows.contains(w); }, out);
    rearrange(m);
    if (first && m.replica.ready()) out.push_back(report_output(m));
    return batch(std::move(out));
}

Cmd Head::update(Model& m, manager::News n) {
    if (!m.manager) return {};
    const bool first = !ready(m);
    auto orders = m.manager->hear(std::move(n));
    std::vector<Cmd> out;
    // The size first: what is decided next is decided for it.
    if (first && ready(m)) out.push_back(report_output(m));
    if (!orders.empty()) out.push_back(order(std::move(orders)));
    const auto& known = m.manager->brain().windows;
    if (!first)
        forget(m, [&](wm::WindowId w) { return std::ranges::contains(known, w.value, &manager::Window::id) || m.scene.has_popup(w); }, out);
    rearrange(m);
    return batch(std::move(out));
}

Cmd Head::update(Model& m, Scene s) {
    const auto was = std::exchange(m.scene, std::move(s));
    if (m.manager && !m.manager->mine()) rearrange(m);
    std::vector<Cmd> out;
    forget(m, [&](wm::WindowId w) { return !was.has_popup(w) || m.scene.has_popup(w); }, out);
    return batch(std::move(out));
}

Cmd Head::update(Model&, GpuDone d) { return say(link::up::Released{d.window, d.generation}); }

/// The session offers clients exactly this over linux-dmabuf, so they render
/// straight into memory this GPU shows as it is.
Cmd Head::update(Model& m, GpuReady g) {
    // Across a network the session reads each frame to send it. From shm that
    // costs ~0.7 ms; from a GPU buffer (even LINEAR) on a discrete card it is
    // a read across PCIe from video memory, ~8 ms, on the session's loop. So
    // a remote head offers none: clients draw to shm. (Native speed for GPU
    // clients needs the read on the GPU: an encoder next to the session.)
    if (!options.zero_copy || options.remote) g.formats.clear();
    std::fprintf(stderr, "i4-head: GPU ready, %zu zero-copy buffer layouts%s, scale %d\n", g.formats.size(),
                 options.remote ? ", frames as video" : "", m.scale);
    link::up::Caps caps{std::move(g.formats), options.remote};
    caps.scale = m.scale;
    m.caps = caps;
    return say(std::move(caps));
}

Cmd Head::update(Model& m, SoftwareVideo) {
    if (!m.caps) return {};
    m.caps->video_hw = false;
    return say(*m.caps);
}

Cmd Head::update(Model& m, Lost) {
    m.lost = true;
    std::fprintf(stderr, "i4-head: the session is gone\n");
    return Cmd::quit(0);
}

namespace {

/// What the head itself does with a key press: a binding, the launcher.
/// Sets `took` when the key is the head's, so it never reaches a client.
Cmd command(Head::Model& m, const mayag::KeyEvent& k, bool& took) {
    took = true;
    const auto c = chord(k);
    m.swallow.clear();

    // $mod+d toggles the launcher; while it is open it has the keyboard.
    if (c && *c == wm::Chord{m.mod, "d"}) {
        m.swallow = c->key;
        if (m.launcher.open)
            m.launcher.hide();
        else
            m.launcher.show(m.apps);
        return {};
    }
    if (m.launcher.open) {
        using K = mayag::Key;
        switch (k.key) {
            case K::escape: m.launcher.hide(); return {};
            case K::enter: return launch(m);
            case K::up: m.launcher.move(-1); return {};
            case K::down:
            case K::tab: m.launcher.move(+1); return {};
            case K::backspace: m.launcher.erase(m.apps); return {};
            default: return {};  // printable keys arrive as TextEvent
        }
    }

    if (c) {
        if (*c == wm::Chord{m.mod | wm::Mod::shift, "e"}) return Cmd::quit(0);  // i3's exit
        if (const auto* script = wm::lookup(m.bindings, *c)) {
            m.swallow = c->key;
            return act(m, wm::ev::Run{*script});
        }
    }
    took = false;
    return {};
}

}  // namespace

Cmd Head::update(Model& m, mayag::KeyEvent k) {
    if (!ready(m)) return {};
    if (m.raw_keyboard) {
        // Presses came through KeyInput already. Only the launcher uses
        // mayag's repeat (holding Down scrolls the list); clients repeat
        // keys themselves from wl_keyboard.repeat_info.
        if (!k.repeat || !m.launcher.open) return {};
        using K = mayag::Key;
        if (k.key != K::up && k.key != K::down && k.key != K::tab && k.key != K::backspace) return {};
        bool took = false;
        return command(m, k, took);
    }
    bool took = false;
    auto cmd = command(m, k, took);
    if (took) return cmd;
    const auto code = evdev(k.key);
    if (!code) return {};
    const auto mods = head::mods(k.mods);
    return Cmd::batch(say(link::up::Key{*code, true, mods}), say(link::up::Key{*code, false, mods}));
}

Cmd Head::update(Model& m, KeyInput k) {
    m.raw_keyboard = true;
    if (!ready(m)) return {};
    if (!k.pressed) {
        // A release goes where its press went.
        if (m.taken.erase(k.code) != 0) return {};
        if (m.held.erase(k.code) == 0) return {};
        return say(link::up::Key{k.code, false, head::mods(k.key.mods)});
    }
    if (m.held.contains(k.code) || m.taken.contains(k.code)) return {};  // a platform repeat: clients repeat
    bool took = false;
    auto cmd = command(m, k.key, took);
    if (took) {
        m.taken.insert(k.code);
        return cmd;
    }
    m.held.insert(k.code);
    return say(link::up::Key{k.code, true, head::mods(k.key.mods)});
}

Cmd Head::update(Model& m, KeymapInput k) {
    m.raw_keyboard = true;
    m.keyboard.keymap = std::move(k.keymap);
    return say(m.keyboard);
}

Cmd Head::update(Model& m, RepeatInput r) {
    m.keyboard.rate = r.rate;
    m.keyboard.delay = r.delay;
    if (m.keyboard.keymap.empty()) return {};
    return say(m.keyboard);
}

Cmd Head::update(Model&, ModsInput k) { return say(k.mods); }

Cmd Head::update(Model& m, KeyboardLeft) {
    // The head window lost the keyboard (the user alt-tabbed away on the
    // machine it runs on): whatever was down is up, for clients too.
    std::vector<Cmd> out;
    for (auto code : m.held) out.push_back(say(link::up::Key{code, false, {}}));
    m.held.clear();
    m.taken.clear();
    out.push_back(say(link::up::Modifiers{0, 0, 0, 0}));
    return batch(std::move(out));
}

Cmd Head::update(Model& m, ScrollInput s) {
    if (!ready(m) || m.launcher.open) return {};
    // Smooth scroll: wl_fixed (1/256 px), positive is down.
    predict_scroll(m, static_cast<double>(s.scroll.dy) / 256.0);
    return say(s.scroll);
}

Cmd Head::update(Model& m, mayag::ScrollEvent s) {
    // Platforms without the raw tap: mayag's coalesced pixels, sent as
    // smooth scrolling (wl_fixed; wl_pointer's positive is down/right).
    if (m.raw_keyboard || !ready(m) || m.launcher.open) return {};
    link::up::Scroll out;
    out.dx = static_cast<std::int32_t>(-s.delta.x * 256.0f);
    out.dy = static_cast<std::int32_t>(-s.delta.y * 256.0f);
    predict_scroll(m, -static_cast<double>(s.delta.y));
    return say(out);
}

Cmd Head::update(Model& m, mayag::TextEvent t) {
    if (false) std::fprintf(stderr, "i4-head: text '%s'\n", t.text.c_str());
    if (const auto twin = std::exchange(m.swallow, {});
        twin.size() == 1 && t.text.size() == 1 && (t.text[0] | 0x20) == (twin[0] | 0x20))
        return {};
    if (m.launcher.open) m.launcher.type(m.apps, t.text);
    return {};
}

Cmd Head::update(Model& m, mayag::Clicked c) {
    if (!m.launcher.open) return {};
    for (std::size_t i = 0; i < m.launcher.shown.size(); ++i)
        if (c.node == launcher_row(i)) {
            m.launcher.selected = i;
            return launch(m);
        }
    return {};
}

Cmd Head::update(Model& m, mayag::MouseMove e) {
    if (!ready(m) || m.launcher.open) return {};
    m.pointer = desktop(e.position);
    return say(link::up::Motion{desktop(e.position)});
}

Cmd Head::update(Model& m, mayag::MouseDown e) {
    if (!ready(m) || m.launcher.open) return {};
    m.pointer = desktop(e.position);
    auto moved = say(link::up::Motion{m.pointer});
    auto down = say(link::up::Button{evdev(e.button), true});
    // Click to focus, here where the manager is: before the click arrives.
    if (const auto w = under(m); w && !m.scene.popup_at(m.pointer) && m.manager && m.manager->mine() && m.manager->brain().focus() != w)
        return Cmd::batch(std::move(moved), act(m, wm::ev::WindowActivated{*w}), std::move(down));
    return Cmd::batch(std::move(moved), std::move(down));
}

Cmd Head::update(Model& m, mayag::MouseUp e) {
    if (!ready(m)) return {};
    return say(link::up::Button{evdev(e.button), false});
}

Cmd Head::update(Model& m, mayag::ResizeEvent e) {
    m.screen = {static_cast<std::int32_t>(e.size.x), static_cast<std::int32_t>(e.size.y)};
    // A remote head asks for pixels at its backing scale (Retina: 2), so
    // windows arrive as sharp as local ones. Integer scales only.
    const auto scale = options.remote ? std::max(1, static_cast<std::int32_t>(e.dpi_scale + 0.5f)) : 1;
    if (scale == m.scale) return report_output(m);
    m.scale = scale;
    if (!m.caps) return report_output(m);
    m.caps->scale = scale;
    return Cmd::batch(report_output(m), say(*m.caps));
}

Cmd Head::update(Model& m, Tick t) {
    m.motion.step(t.dt);
    return {};
}

Cmd Head::update(Model& m, ClearNotice) {
    m.notice.clear();
    return {};
}

Cmd Head::update(Model&, mayag::CloseRequest) { return Cmd::quit(0); }

Head::Sub Head::subscribe(const Model& m) {
    return mayag::when(m.motion.animating(), Sub::on_frame([](double dt) -> Msg { return Tick{dt}; }));
}

mayag::Node Head::view(const Model& m) {
    Hud hud;
    hud.in_flight = m.replica.pending();
    hud.corrections = m.replica.corrections();
    hud.mod_name = m.mod == wm::Mod::super ? "Super" : "Alt";
    if (!ready(m)) hud.mod_name += "  ·  connecting...";
    const bool mine = m.manager && m.manager->mine();
    if (mine || !m.manager) {
        const auto& s = mine ? m.manager->brain().state() : m.replica.shown();
        for (const auto& [id, o] : s.outputs)
            for (auto ws : o.workspaces) hud.workspaces.push_back(s.workspaces.at(ws).name);
    }
    for (const auto& sc : m.arranged.screens) hud.focused_workspace = sc.workspace_name;
    hud.latency_ms = m.manager ? 0 : -1;  // a real link: the bar shows requests in flight instead
    auto frame = head::view(m.arranged, m.motion, hud, m.textures, m.shifts);
    for (const auto& n : m.scene.nodes)
        if (const auto t = m.textures.find(n.window); n.popup && t != m.textures.end()) {
            using namespace mayag::dsl;
            frame.add_child((image(t->second) | absolute(static_cast<float>(n.rect.left()), static_cast<float>(n.rect.top()) + bar_height)
                             | size(static_cast<float>(n.rect.size.width), static_cast<float>(n.rect.size.height)))
                                .build());
        }
    if (m.launcher.open) frame.add_child(launcher_view(m.launcher, m.apps, m.screen));
    if (!m.notice.empty()) frame.add_child(notice_view(m.notice, m.screen));
    return frame;
}

}  // namespace i4::head
