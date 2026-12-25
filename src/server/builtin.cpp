// src/server/builtin.cpp — the window manager inside i4d.
#include "builtin.hpp"

#include <algorithm>

#include "i4/wm/arrange.hpp"

namespace i4::server {

std::vector<Saying> arranged(const wm::State& state) {
    const auto a = wm::arrange(state);
    std::vector<Saying> out;
    std::size_t tiles = a.hidden.size();
    for (const auto& sc : a.screens) tiles += sc.tiles.size();
    out.reserve(tiles * 5 + 1);
    const auto put = [&](const wm::Tile& t, bool shown) {
        // Never 0: that would ask the application to choose.
        const Size<space::Desktop> size{std::max(1, t.content.size.width), std::max(1, t.content.size.height)};
        out.push_back(say::Place{t.window, {t.content.origin, size}});
        out.push_back(say::Show{t.window, shown});
        out.push_back(say::Raise{t.window});
        // Tiled on every edge: no client shadows, corners or resize handles.
        out.push_back(say::States{t.window, states::tiled});
        out.push_back(say::Line{
            t.window, {kAllEdges, std::max(0, t.content.origin.x - t.frame.origin.x),
                       t.focused ? wm::kFocusedColour : wm::kUnfocusedColour}});
    };
    for (const auto& sc : a.screens)
        for (const auto& t : sc.tiles) put(t, true);
    for (const auto& t : a.hidden) put(t, false);
    out.push_back(say::Focus{a.keyboard_focus});
    return out;
}

}  // namespace i4::server
