// src/server/desk.cpp — the scene store.
#include "desk.hpp"

#include <algorithm>
#include <tuple>
#include <utility>

#include "i4/base/match.hpp"

namespace i4::server {

void Desk::add(wm::WindowId window, wm::WindowInfo info, Hints hints) {
    auto& w = windows[window];
    w.info = std::move(info);
    w.hints = hints;
    w.z = ++top_;
}

void Desk::remove(wm::WindowId window) {
    windows.erase(window);
    if (focus == window) focus.reset();
}

Desk::Window* Desk::find(wm::WindowId window) {
    const auto it = windows.find(window);
    return it == windows.end() ? nullptr : &it->second;
}

std::optional<wm::WindowId> Desk::window_of(wm::WindowId any) const {
    // A parent is older than its popups, so this ends.
    for (auto it = popups.find(any); it != popups.end(); it = popups.find(any)) {
        if (it->second.parent >= any) return std::nullopt;
        any = it->second.parent;
    }
    return windows.contains(any) ? std::optional{any} : std::nullopt;
}

Point<space::Desktop> Desk::origin(wm::WindowId any) const {
    Point<space::Desktop> at{};
    for (auto it = popups.find(any); it != popups.end() && it->second.parent < any; it = popups.find(any)) {
        const auto& p = it->second;
        at = at + p.within + p.rect.origin - p.inset;
        any = p.parent;
    }
    const auto w = windows.find(any);
    return w == windows.end() ? at : at + w->second.asked.origin;
}

bool Desk::visible(wm::WindowId popup) const {
    const auto it = popups.find(popup);
    const auto w = window_of(popup);
    return it != popups.end() && !it->second.drew.empty() && w && windows.at(*w).visible();
}

std::optional<wm::WindowId> Desk::typing() const {
    if (focus)
        for (auto p = popups.rbegin(); p != popups.rend(); ++p)
            if (p->second.grab && !p->second.dismissed && visible(p->first) && window_of(p->first) == focus) return p->first;
    return focus;
}

bool Desk::apply(const Saying& s) {
    const auto with = [&](wm::WindowId id, auto&& f) {
        if (auto* w = find(id)) f(*w);
        return true;
    };
    return match(
        s,
        [&](const say::Place& p) {
            return with(p.window, [&](Window& w) {
                w.placed = true;
                w.asked = p.rect;
            });
        },
        [&](const say::Show& p) { return with(p.window, [&](Window& w) { w.shown = p.shown; }); },
        [&](const say::Raise& p) { return with(p.window, [&](Window& w) { w.z = ++top_; }); },
        [&](const say::Above& p) {
            if (p.window == p.sibling || !find(p.window) || !find(p.sibling)) return true;
            std::vector<std::pair<std::uint64_t, wm::WindowId>> order;
            for (const auto& [id, w] : windows)
                if (id != p.window) order.emplace_back(w.z, id);
            std::ranges::sort(order);
            top_ = 0;
            for (const auto& [z, id] : order) {
                windows[id].z = ++top_;
                if (id == p.sibling) windows[p.window].z = ++top_;
            }
            return true;
        },
        [&](const say::States& p) { return with(p.window, [&](Window& w) { w.states = p.states; }); },
        [&](const say::Line& p) { return with(p.window, [&](Window& w) { w.border = p.border; }); },
        [&](const say::Focus& p) {
            if (!p.window || find(*p.window)) focus = p.window;
            return true;
        },
        [](const say::Expect&) { return false; }, [](const say::Bind&) { return false; }, [](const say::Unbind&) { return false; },
        [](const say::Warp&) { return false; }, [](const say::Capabilities&) { return false; });
}

std::vector<fx::Node> Desk::scene() const {
    std::vector<std::tuple<bool, std::uint64_t, const Window*, wm::WindowId>> order;
    order.reserve(windows.size());
    // Never placed: it is nowhere, so it is not shown whatever was said.
    for (const auto& [id, w] : windows) order.emplace_back(!w.visible(), w.z, &w, id);
    std::ranges::sort(order, {}, [](const auto& o) { return std::pair{std::get<0>(o), std::get<1>(o)}; });
    std::vector<fx::Node> out;
    out.reserve(order.size() + popups.size());
    const auto over = [&] {
        for (const auto& [id, p] : popups)
            if (visible(id)) out.push_back({id, {origin(id), p.drew}, true, {}, p.parent});
    };
    bool above = false;
    for (const auto& [hidden, z, w, id] : order) {
        if (hidden && !std::exchange(above, true)) over();
        out.push_back({id, w->rect(), !hidden, w->border});
    }
    if (!above) over();
    return out;
}

fx::PointerAt Desk::hit(Point<space::Desktop> at) const {
    for (auto p = popups.rbegin(); p != popups.rend(); ++p) {
        const Rect<space::Desktop> r{origin(p->first), p->second.drew};
        if (!visible(p->first) || p->second.dismissed || !r.contains(at)) continue;
        const auto d = at - r.origin;
        return {p->first, Point<space::Surface>{d.x, d.y}};
    }
    const Window* top = nullptr;
    fx::PointerAt under{std::nullopt, {}};
    for (const auto& [id, w] : windows) {
        if (!w.visible() || (top && w.z < top->z) || !w.rect().contains(at)) continue;
        top = &w;
        const auto d = at - w.asked.origin;
        under = {id, Point<space::Surface>{d.x, d.y}};
    }
    return under;
}

}  // namespace i4::server
