// src/server/session.cpp — i4d's decisions: windows, heads and frames.
// (Input is session_input.cpp's, peers that manage session_manager.cpp's.)

#include <algorithm>

#include "apps.hpp"
#include "builtin.hpp"
#include "i4/base/match.hpp"
#include "i4/wm/arrange.hpp"
#include "turn.hpp"

namespace i4::server {

namespace {

using Cmd = Session::Cmd;
using Model = Session::Model;

std::vector<HeadId> welcomed(const Model& m) {
    std::vector<HeadId> out;
    for (const auto& [id, h] : m.heads)
        if (h.welcomed) out.push_back(id);
    return out;
}

/// What the State's change came to, beside the change: to every head, and
/// the processes and windows it is about.
void carry_out(Turn& t, link::Server::Step& s) {
    if (auto to = welcomed(t.m); !to.empty()) t.run(fx::Send{std::move(to), link::Down{std::move(s.broadcast)}});
    for (const auto& effect : s.outcome.effects)
        match(
            effect, [&](const wm::fx::Spawn& sp) { t.run(fx::Spawn{sp.command}); },
            [&](const wm::fx::Close& c) { t.run(fx::Close{c.window}); });
}

/// The newest generation of `w` that EVERY welcomed head has released: only
/// those buffers are free, since any head may still be sampling the rest.
std::uint64_t released_by_all(const Model& m, wm::WindowId w) {
    std::optional<std::uint64_t> low;
    for (const auto& [id, h] : m.heads) {
        if (!h.welcomed) continue;
        const auto it = h.released.find(w);
        const std::uint64_t g = it == h.released.end() ? 0 : it->second;
        low = low ? std::min(*low, g) : g;
    }
    return low.value_or(0);
}

/// Offer clients the GPU layouts every head that has said can sample in
/// place (each fourcc+modifier in all of them). A head that has not sent
/// its caps yet does not narrow the offer; with none known nothing changes.
/// A head that takes video (remote) does not sample buffers: it narrows the
/// offer to what the session's own GPU can encode from (the host knows).
void offer(Model& m, std::vector<Cmd>& out) {
    std::optional<std::vector<link::up::Format>> common;
    bool video = false, known = false;
    for (const auto& [id, h] : m.heads) {
        if (!h.welcomed || !h.caps_known) continue;
        known = true;
        if (h.video) {
            video = true;
            continue;
        }
        if (!common) {
            common = h.formats;
            continue;
        }
        std::erase_if(*common, [&](const auto& f) { return std::ranges::find(h.formats, f) == h.formats.end(); });
    }
    if (!known) return;
    if (common == m.offered && video == m.offered_video && m.offered_once) return;
    m.offered = std::move(common);
    m.offered_video = video;
    m.offered_once = true;
    out.push_back(fx::Formats{m.offered, video});
}

}  // namespace

void Turn::tell(ManagerId to, Fact f) {
    std::vector<Fact> one;
    one.push_back(std::move(f));
    run(fx::Inform{{to}, std::move(one)});
}

void Turn::tell_manager(Fact f) {
    if (const auto id = peer_manager(m)) tell(*id, std::move(f));
}

void Turn::tell_all(Fact f) {
    if (m.managers.empty()) return;
    fx::Inform all;
    for (const auto& [id, p] : m.managers) all.to.push_back(id);
    all.facts.push_back(std::move(f));
    run(std::move(all));
}

Cmd Turn::done() {
    if (!news_.empty()) {
        const auto manager = peer_manager(m);
        fx::Inform others, mine;
        for (const auto& [id, p] : m.managers) (id == manager ? mine : others).to.push_back(id);
        for (auto& n : news_) {
            if (!n.decided && !mine.to.empty()) mine.facts.push_back(n.fact);
            if (!others.to.empty()) others.facts.push_back(std::move(n.fact));
        }
        for (auto* i : {&others, &mine})
            if (!i->facts.empty()) {
                i->facts.push_back(fact::Update{});
                run(std::move(*i));
            }
        news_.clear();
    }
    if (out.empty()) return Cmd::none();
    return out.size() == 1 ? std::move(out.front()) : Cmd::batch(std::move(out));
}

void publish(Turn& t) {
    auto& m = t.m;
    auto& d = m.desk;
    for (auto& [id, w] : d.windows) {
        // Not placed yet: the size its manager expected it to get, or its own.
        // (A dialog, or one that cannot be resized: always its own.)
        const bool own = w.hints.parent || (!w.hints.min.empty() && w.hints.min == w.hints.max);
        const auto size = w.placed ? w.asked.size : w.told ? w.told->size : own ? Size<space::Desktop>{} : m.rule.expect;
        const Desk::Window::Told now{size, w.shown && d.focus == id, w.states};
        if (w.told != now || w.again) {
            const auto number = ++m.configures;
            if (!w.told || w.told->size != now.size) w.sized = number;
            w.told = now;
            w.again = false;
            t.run(fx::Configure{id, now.size, now.activated, now.states, number});
        }
        if (w.placed != w.placed_told) {
            w.placed_told = w.placed;
            t.decided(fact::Placed{id, w.placed});
        }
    }

    if (d.focus != m.keyboard) dismiss(t, d.focus);

    // The same as a display list, for presenters.
    if (auto scene = d.scene(); scene != m.scene) {
        m.scene = scene;
        t.run(fx::Scene{std::move(scene)});
    }

    if (d.focus != m.keyboard) {
        // A window that closed took the keyboard with it: no manager's doing.
        const bool closed = m.keyboard && !d.find(*m.keyboard);
        m.keyboard = d.focus;
        if (closed) t.news(fact::Keyboard{m.keyboard}); else t.decided(fact::Keyboard{m.keyboard});
    }
    if (const auto to = d.typing(); to != m.typing) {
        m.typing = to;
        t.run(fx::KeyboardFocus{to});
    }
    // The pointer did not move, the windows did: whatever is under it now
    // has the pointer (a window mapped under it can be scrolled at once).
    if (m.pointer_at && !m.rule.grab) {
        const auto p = d.hit(*m.pointer_at);
        if (p.window != m.pointer) {
            m.pointer = p.window;
            t.run(p);
        }
    }
}

void dismiss(Turn& t, std::optional<wm::WindowId> window) {
    auto& d = t.m.desk;
    for (auto p = d.popups.rbegin(); p != d.popups.rend(); ++p)
        if (p->second.grab && !p->second.dismissed && !(window && d.window_of(p->first) == window)) {
            p->second.dismissed = true;
            t.run(fx::Dismiss{p->first});
        }
}

void sync(Turn& t) {
    auto& m = t.m;
    const auto& state = m.session.state();
    if (!state.outputs.empty())
        if (const auto& info = state.outputs.begin()->second.info; info != m.desk.output) {
            m.desk.output = info;
            t.news(fact::Output{info});
        }
    if (builtin_manages(m))
        for (const auto& s : arranged(state)) (void)m.desk.apply(s);
    publish(t);
}

std::vector<wm::Result> step(Turn& t, wm::Event e) {
    auto s = t.m.session.apply(std::move(e));
    carry_out(t, s);
    sync(t);
    return std::move(s.outcome.results);
}

Cmd Session::init(Model&) { return Cmd::perform<ev::AppsFound>(&scan_apps); }

Cmd Session::update(Model& m, ev::AppsFound e) {
    m.apps = std::move(e.apps);
    Turn t{m};
    if (auto to = welcomed(m); !to.empty()) t.run(fx::Send{std::move(to), link::Down{link::down::Apps{m.apps}}});
    t.run(fx::Apps{m.apps});
    return t.done();
}

Cmd Session::update(Model& m, ev::PopupAsked e) {
    Turn t{m};
    auto& p = m.desk.popups[e.window];
    p.parent = e.parent;
    p.within = e.within;
    p.grab = p.grab || e.grab;
    const auto from = m.desk.origin(e.parent) + e.within;
    p.rect = place(e.at, {-from, m.desk.output.rect.size});
    t.run(fx::PlacePopup{e.window, p.rect, e.token});
    publish(t);
    return t.done();
}

namespace {

/// The program's name, for a person: "google-chrome-stable" from
/// "/usr/bin/google-chrome-stable --incognito".
std::string program(const std::string& command) {
    auto first = command.substr(0, command.find(' '));
    if (auto slash = first.rfind('/'); slash != std::string::npos) first = first.substr(slash + 1);
    return first;
}

Cmd tell(Model& m, std::string text) {
    Turn t{m};
    if (auto to = welcomed(m); !to.empty()) t.run(fx::Send{std::move(to), link::Down{link::down::Notice{text}}});
    t.run(fx::Notice{std::move(text)});
    return t.done();
}

}  // namespace

Cmd Session::update(Model& m, ev::Launched e) {
    if (!e.started) return tell(m, "could not start " + program(e.command));
    m.launches[e.launch] = {std::move(e.command), m.maps};
    return {};
}

Cmd Session::update(Model& m, ev::Exited e) {
    auto it = m.launches.find(e.launch);
    if (it == m.launches.end()) return {};
    const auto launch = std::move(it->second);
    m.launches.erase(it);
    if (m.maps != launch.maps_at_start) return {};  // something opened here: fine
    const auto name = program(launch.command);
    if (e.signalled) return tell(m, name + " was killed by signal " + std::to_string(e.code));
    if (e.code != 0) return tell(m, name + " failed (exit " + std::to_string(e.code) + ")");
    // Exited cleanly having opened nothing: almost always a single-instance
    // app (Chrome, Firefox, VS Code) passing the request to a copy already
    // running on another display.
    return tell(m, name + " opened nothing here: is it already running on another display?");
}

Cmd Session::update(Model& m, ev::OutputReady e) {
    Turn t{m};
    step(t, wm::ev::OutputAdded{std::move(e.info)});
    return t.done();
}

Cmd Session::update(Model& m, ev::Resized e) {
    auto info = m.desk.output;
    if (e.size.empty() || e.size == info.rect.size) return {};
    info.rect.size = e.size;
    Turn t{m};
    step(t, wm::ev::OutputChanged{std::move(info)});
    return t.done();
}

Cmd Session::update(Model& m, ev::Mapped e) {
    ++m.maps;
    Turn t{m};
    m.desk.add(e.window, e.info, e.hints);
    t.news(fact::Window{e.window, e.info, e.hints});
    step(t, wm::ev::WindowMapped{e.window, std::move(e.info)});
    return t.done();
}

Cmd Session::update(Model& m, ev::Retitled e) {
    auto* w = m.desk.find(e.window);
    if (!w) return {};
    Turn t{m};
    const bool renamed = w->info != e.info;
    w->info = e.info;
    w->hints = e.hints;
    t.news(fact::Window{e.window, e.info, e.hints});
    if (renamed) step(t, wm::ev::WindowChanged{e.window, std::move(e.info)});
    return t.done();
}

Cmd Session::update(Model& m, ev::Unmapped e) {
    m.generation.erase(e.window);
    if (m.pointer == e.window) m.pointer.reset();
    Turn t{m};
    if (m.desk.popups.erase(e.window) != 0) {
        publish(t);
        return t.done();
    }
    m.desk.remove(e.window);
    t.news(fact::Closed{e.window});
    drew(t, e.window);
    step(t, wm::ev::WindowUnmapped{e.window});
    return t.done();
}

Cmd Session::update(Model& m, ev::Asked e) {
    Turn t{m};
    if (m.desk.find(e.window)) t.news(fact::Asks{e.window, e.what, e.value});
    return t.done();
}

Cmd Session::update(Model& m, ev::Committed e) {
    m.generation[e.window] = e.generation;
    Turn t{m};
    if (auto to = welcomed(m); to.empty()) {
        // Nobody to show it to: the frame is as shown, and as released, as it
        // will ever be.
        t.run(fx::FramesDone{e.window, e.generation});
        t.run(fx::Release{e.window, e.generation});
    } else {
        t.run(fx::Share{std::move(to), e.window});
    }
    if (auto* w = m.desk.find(e.window)) {
        w->drawn = e.answers;
        if (!e.size.empty() && e.size != w->drew) {
            w->drew = e.size;
            t.news(fact::Drew{e.window, e.size});
            if (w->asked.size.empty()) publish(t);  // it is as big as it draws
        }
        drew(t, e.window);
    } else if (const auto p = m.desk.popups.find(e.window); p != m.desk.popups.end()) {
        if (p->second.drew != e.size || p->second.inset != e.inset) {
            p->second.drew = e.size;
            p->second.inset = e.inset;
            publish(t);
        }
    }
    return t.done();
}

Cmd Session::update(Model& m, ev::HeadJoined e) {
    Turn t{m};
    m.heads[e.head] = Head{.peer = e.peer};
    want_keysyms(t, e.head);
    return t.done();
}

Cmd Session::update(Model& m, ev::CursorChanged e) {
    if (e.cursor == m.cursor) return {};
    m.cursor = std::move(e.cursor);
    auto to = welcomed(m);
    if (to.empty()) return {};
    return fx::Send{std::move(to), link::Down{m.cursor}};
}

Cmd Session::update(Model& m, ev::HeadLeft e) {
    Turn t{m};
    if (m.heads.contains(e.head)) let_go(t, e.head);
    if (m.typist == e.head) m.typist.reset();
    m.heads.erase(e.head);
    if (welcomed(m).empty()) {
        // The last head is gone: nothing will show or read a frame again, so
        // every client is released from waiting and from its buffers.
        for (const auto& [w, g] : m.generation) {
            t.run(fx::FramesDone{w, g});
            t.run(fx::Release{w, g});
        }
    } else {
        // It may have been the one holding buffers back, or narrowing formats.
        for (const auto& [w, g] : m.generation) t.run(fx::Release{w, released_by_all(m, w)});
        offer(m, t.out);
    }
    heads_changed(t);
    return t.done();
}

Cmd Session::update(Model& m, ev::Tell e) {
    Turn t{m};
    if (peer_manager(m)) {
        m.rule.asked.insert(e.ticket);
        t.tell_manager(fact::Message{e.ticket, std::move(e.name), std::move(e.body)});
        return t.done();
    }
    if (!builtin_manages(m)) return fx::Told{e.ticket, {}, false};
    std::string answer;
    if (e.name == "command") {
        if (auto script = wm::parse(e.body); !script) {
            answer = wm::complaint(script.error());
        } else {
            answer = wm::complaint(step(t, wm::ev::Run{std::move(*script)}));
        }
    } else if (e.name == "get_tree") {
        answer = wm::overview(m.session.state());
    } else {
        answer = "unknown message: " + e.name;
    }
    t.run(fx::Told{e.ticket, std::move(answer)});
    return t.done();
}

Cmd Session::update(Model& m, ev::HeadSaid e) {
    if (!m.heads.contains(e.head)) return {};
    auto reply = m.session.receive(e.message);
    Turn t{m};

    if (reply.to_sender) {
        const bool welcome = is<link::down::Welcome>(*reply.to_sender);
        t.run(fx::Send{{e.head}, std::move(*reply.to_sender)});
        if (!welcome) {
            t.run(fx::Drop{e.head});
            m.heads.erase(e.head);
            return t.done();
        }
        m.heads[e.head].welcomed = true;
        // What it can launch, then every window's current pixels.
        t.run(fx::Send{{e.head}, link::Down{link::down::Apps{m.apps}}});
        t.run(fx::Send{{e.head}, link::Down{m.cursor}});
        for (const auto& [w, g] : m.generation) t.run(fx::Share{{e.head}, w});
        heads_changed(t);
    }
    if (reply.step) {
        carry_out(t, *reply.step);
        // The manager follows the person: a command given at i4-head is its
        // manager's, the one in here. (Its size is not a command.)
        const auto* asked = std::get_if<link::up::Request>(&e.message);
        if (!builtin_manages(m) && asked && !is<wm::ev::OutputChanged>(asked->event)) manage(t, Builtin{}); else sync(t);
    }
    if (reply.input) input(t, {e.head, std::move(*reply.input), e.time, e.mods});
    if (reply.shown) t.run(fx::FramesDone{reply.shown->window, reply.shown->generation});
    if (reply.released) {
        auto& mine = m.heads[e.head].released[reply.released->window];
        mine = std::max(mine, reply.released->generation);
        t.run(fx::Release{reply.released->window, released_by_all(m, reply.released->window)});
    }
    if (reply.caps) {
        auto& h = m.heads[e.head];
        h.formats = std::move(reply.caps->formats);
        h.video = reply.caps->video;
        h.caps_known = true;
        offer(m, t.out);
    }
    return t.done();
}

}  // namespace i4::server
