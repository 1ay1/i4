#pragma once
// src/server/popup.hpp — where a menu, a dropdown or a tooltip goes.
//
// xdg_positioner as a value: a popup says where it would like to be, against
// a rectangle of its parent, and what may be done if that is off the screen.
// All in one space, the parent's window geometry. Pure (tests/test_popup.cpp).

#include <cstdint>

#include "i4/base/geom.hpp"

namespace i4::server {

struct Positioner {
    /// Of the popup, without its shadow.
    Size<space::Desktop> size{};
    Rect<space::Desktop> anchor_rect{};
    /// xdg_positioner.anchor and .gravity, by their values.
    std::uint32_t anchor = 0, gravity = 0;
    /// xdg_positioner.constraint_adjustment.
    std::uint32_t adjust = 0;
    Point<space::Desktop> offset{};
    friend bool operator==(const Positioner&, const Positioner&) = default;
};

/// Where it goes, given what there is to be seen.
[[nodiscard]] Rect<space::Desktop> place(const Positioner& p, Rect<space::Desktop> bounds);

}  // namespace i4::server
