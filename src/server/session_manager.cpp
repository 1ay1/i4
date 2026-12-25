// src/server/session_manager.cpp — who arranges the desk, and what they say.
#include <algorithm>
#include <chrono>

#include "i4/base/match.hpp"
#include "turn.hpp"

namespace i4::server {

namespace {

using Cmd = Session::Cmd;
using Model = Session::Model;

/// How long a commit waits for windows to draw before it is settled anyway.
constexpr std::chrono::milliseconds kSettle{100};

/// Somebody is at i4-head, whose manager is the one in here.
bool head_attached(const Model& m) {
    return std::ranges::any_of(m.heads, [](const auto& h) { return h.second.welcomed && h.second.peer == PeerId{}; });
}

fact::Who who_manages(const Model& m, ManagerId asking) {
    if (const auto p = peer_manager(m)) return *p == asking ? fact::Who::you : fact::Who::other;
    // The one in here only stands in, unless it is somebody's.
    return builtin_manages(m) && head_attached(m) ? fact::Who::other : fact::Who::none;
}

void tell_holders(Turn& t) {
    for (auto& [id, p] : t.m.managers)
        if (const auto who = who_manages(t.m, id); who != p.told) {
            p.told = who;
            t.tell(id, fact::Holder{who});
        }
}

void capabilities(Turn& t, std::uint32_t bits) {
    auto& now = t.m.rule.capabilities;
    if (bits == now) return;
    now = bits;
    t.run(fx::Capabilities{bits});
    // xdg-shell: they take effect with the next configure.
    for (auto& [id, w] : t.m.desk.windows) w.again = true;
}

/// Every commit with nothing left to wait for, in order.
void settle(Turn& t) {
    auto& q = t.m.rule.unsettled;
    while (!q.empty() && q.front().windows.empty()) {
        t.tell_manager(fact::Settled{q.front().serial});
        q.pop_front();
    }
}

void commit(Turn& t, const ask::Commit& c) {
    auto& m = t.m;
    bool bound = false;
    for (const auto& s : c.sayings) {
        if (m.desk.apply(s)) continue;
        if (const auto* e = std::get_if<say::Expect>(&s)) m.rule.expect = e->size;
        if (const auto* b = std::get_if<say::Bind>(&s)) m.rule.bindings[b->id] = *b, bound = true;
        if (const auto* u = std::get_if<say::Unbind>(&s)) m.rule.bindings.erase(u->id);
        if (const auto* k = std::get_if<say::Capabilities>(&s)) capabilities(t, k->bits);
        if (const auto* w = std::get_if<say::Warp>(&s)) {
            const auto& r = m.desk.output.rect;
            const Point<space::Desktop> at{std::clamp(w->at.x, 0, std::max(0, r.size.width - 1)),
                                           std::clamp(w->at.y, 0, std::max(0, r.size.height - 1))};
            m.pointer_at = at;
            t.run(fx::Warp{at});
        }
    }
    publish(t);
    if (bound)
        for (const auto& [id, h] : m.heads) want_keysyms(t, id);

    // What is hidden now will not be waited for.
    auto& q = m.rule.unsettled;
    for (auto& u : q) std::erase_if(u.windows, [&](const auto& w) { return !m.desk.windows.at(w.first).visible(); });
    Session::Rule::Unsettled mine{c.serial, {}};
    for (const auto& [id, w] : m.desk.windows)
        if (w.visible() && w.late()) mine.windows.emplace(id, w.sized);
    if (!mine.windows.empty()) t.run(Cmd::after(kSettle, ev::UnsettledLong{m.term, c.serial}));
    q.push_back(std::move(mine));
    settle(t);
}

}  // namespace

std::optional<ManagerId> peer_manager(const Model& m) {
    const auto* p = std::get_if<ManagerId>(&m.manager);
    return p ? std::optional{*p} : std::nullopt;
}

bool builtin_manages(const Model& m) { return is<Session::Builtin>(m.manager); }

void manage(Turn& t, Session::Manager next) {
    auto& m = t.m;
    for (auto ticket : m.rule.asked) t.run(fx::Told{ticket, {}, false});
    ungrab(t);
    capabilities(t, kAllCapabilities);
    m.rule = {};
    m.manager = next;
    ++m.term;
    tell_holders(t);
    // A peer finds the desk as it is; the one in here says all it knows.
    if (builtin_manages(m)) sync(t); else publish(t);
    if (m.holding) {
        m.holding.reset();
        t.run(fx::Hold{false});
    }
    resume(t);
}

void heads_changed(Turn& t) {
    if (is<Session::Nobody>(t.m.manager) && head_attached(t.m)) return manage(t, Session::Builtin{});
    tell_holders(t);
}

void drew(Turn& t, wm::WindowId window) {
    auto& q = t.m.rule.unsettled;
    if (q.empty()) return;
    const auto* w = t.m.desk.find(window);
    for (auto& u : q)
        if (const auto it = u.windows.find(window);
            it != u.windows.end() && (!w || static_cast<std::int32_t>(w->drawn - it->second) >= 0))
            u.windows.erase(it);
    settle(t);
}

Cmd Session::update(Model& m, ev::ManagerJoined e) {
    Turn t{m};
    const auto who = who_manages(m, e.manager);
    m.managers[e.manager] = {e.peer, who};
    std::vector<Fact> all;
    all.push_back(fact::Holder{who});
    all.push_back(fact::Output{m.desk.output});
    // Lowest first, so one that takes over learns the order too.
    for (const auto& n : m.desk.scene()) {
        if (n.parent) continue;
        const auto& w = m.desk.windows.at(n.window);
        all.push_back(fact::Window{n.window, w.info, w.hints});
        all.push_back(fact::Placed{n.window, w.placed});
        if (!w.drew.empty()) all.push_back(fact::Drew{n.window, w.drew});
        for (const auto& [k, v] : w.properties) all.push_back(fact::Property{n.window, k, v});
    }
    for (const auto& [k, v] : m.desk.properties) all.push_back(fact::Property{std::nullopt, k, v});
    all.push_back(fact::Keyboard{m.keyboard});
    all.push_back(fact::Update{});
    t.run(fx::Inform{{e.manager}, std::move(all)});
    return t.done();
}

Cmd Session::update(Model& m, ev::ManagerLeft e) {
    Turn t{m};
    m.managers.erase(e.manager);
    if (peer_manager(m) == e.manager) {
        if (head_attached(m)) manage(t, Builtin{}); else manage(t, Nobody{});
    }
    return t.done();
}

Cmd Session::update(Model& m, ev::ManagerSaid e) {
    const auto me = m.managers.find(e.manager);
    if (me == m.managers.end()) return {};
    Turn t{m};
    const bool mine = peer_manager(m) == e.manager;
    if (const auto* c = std::get_if<ask::Claim>(&e.asking)) {
        const auto was = me->second.told;
        if (mine || c->replace || was == fact::Who::none) manage(t, e.manager);
        // There is always an answer, also when nothing changed.
        if (me->second.told == was) t.tell(e.manager, fact::Holder{was});
        return t.done();
    }
    if (!mine) return {};
    match(
        std::move(e.asking), [](ask::Claim&&) {}, [&](ask::Commit&& c) { commit(t, c); },
        [&](ask::Handled&& h) {
            if (m.holding != h.serial) return;
            m.holding.reset();
            t.run(fx::Hold{false});
            resume(t);
        },
        [&](ask::Grab&& g) { grab(t, g.shape); }, [&](ask::Ungrab&&) { ungrab(t); },
        [&](ask::Close&& c) {
            if (m.desk.find(c.window)) t.run(fx::Close{c.window});
        },
        [&](ask::SetProperty&& p) {
            auto* w = p.window ? m.desk.find(*p.window) : nullptr;
            if (p.window && !w) return;
            auto& all = w ? w->properties : m.desk.properties;
            if (p.value.empty()) all.erase(p.key); else all[p.key] = p.value;
            t.decided(fact::Property{p.window, std::move(p.key), std::move(p.value)});
        },
        [&](ask::Reply&& r) {
            if (m.rule.asked.erase(r.serial) != 0) t.run(fx::Told{r.serial, std::move(r.body)});
        });
    return t.done();
}

Cmd Session::update(Model& m, ev::UnsettledLong e) {
    auto& q = m.rule.unsettled;
    if (e.term != m.term || std::ranges::find(q, e.serial, &Rule::Unsettled::serial) == q.end()) return {};
    Turn t{m};
    for (bool last = false; !last; q.pop_front()) {
        last = q.front().serial == e.serial;
        t.tell_manager(fact::Settled{q.front().serial});
    }
    settle(t);
    return t.done();
}

}  // namespace i4::server
