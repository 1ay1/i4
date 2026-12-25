// src/server/popup.cpp — xdg_positioner's rules, an axis at a time.
#include "popup.hpp"

#include <algorithm>

namespace i4::server {

namespace {

/// Toward which side of an axis: -1 left or top, 1 right or bottom, 0 neither.
/// (none, top, bottom, left, right, top_left, bottom_left, top_right, bottom_right)
int across(std::uint32_t v) { return v == 3 || v == 5 || v == 6 ? -1 : v == 4 || v == 7 || v == 8 ? 1 : 0; }
int along(std::uint32_t v) { return v == 1 || v == 5 || v == 7 ? -1 : v == 2 || v == 6 || v == 8 ? 1 : 0; }

struct Span {
    std::int32_t at, size;
    [[nodiscard]] std::int32_t end() const { return at + size; }
};

Span place(Span rect, std::int32_t size, std::int32_t offset, int anchor, int gravity, Span bounds, bool slide, bool flip, bool resize) {
    const auto wanted = [&](int a, int g) {
        const auto from = a < 0 ? rect.at : a > 0 ? rect.end() : rect.at + rect.size / 2;
        return Span{offset + (g < 0 ? from - size : g > 0 ? from : from - size / 2), size};
    };
    const auto fits = [&](Span s) { return s.at >= bounds.at && s.end() <= bounds.end(); };
    auto s = wanted(anchor, gravity);
    if (fits(s) || bounds.size <= 0) return s;
    if (flip)
        if (const auto other = wanted(-anchor, -gravity); fits(other)) return other;
    // Its start is what matters most: that is where one begins to read.
    if (slide) s.at = std::max(bounds.at, std::min(s.at, bounds.end() - s.size));
    if (resize && !fits(s)) {
        const auto from = std::max(s.at, bounds.at), to = std::min(s.end(), bounds.end());
        if (to > from) s = {from, to - from};
    }
    return s;
}

}  // namespace

Rect<space::Desktop> place(const Positioner& p, Rect<space::Desktop> bounds) {
    const auto may = [&](std::uint32_t bit) { return (p.adjust & bit) != 0; };
    const auto& r = p.anchor_rect;
    const auto x = place({r.origin.x, r.size.width}, p.size.width, p.offset.x, across(p.anchor), across(p.gravity),
                         {bounds.origin.x, bounds.size.width}, may(1), may(4), may(16));
    const auto y = place({r.origin.y, r.size.height}, p.size.height, p.offset.y, along(p.anchor), along(p.gravity),
                         {bounds.origin.y, bounds.size.height}, may(2), may(8), may(32));
    return {x.at, y.at, x.size, y.size};
}

}  // namespace i4::server
