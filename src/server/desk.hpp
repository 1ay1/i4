#pragma once
// src/server/desk.hpp — the scene store: what windows there are, and where a
// window manager said they go.
//
// It stores and never computes: no layout, no focus rule. Who arranged it,
// the manager inside i4d or a peer, does not show here.

#include <map>
#include <optional>
#include <string>
#include <vector>

#include "vocab.hpp"

namespace i4::server {

struct Desk {
    struct Window {
        wm::WindowInfo info;
        Hints hints = {};
        /// The size of what it last drew.
        Size<space::Desktop> drew{};
        /// Where its manager put it. Size 0: where, and as big as it draws.
        bool placed = false;
        Rect<space::Desktop> asked{};
        bool shown = false;
        std::uint64_t z = 0;
        std::uint32_t states = 0;
        Border border{};
        std::map<std::string, std::string> properties = {};

        /// What its application was last told.
        struct Told {
            Size<space::Desktop> size;
            bool activated;
            std::uint32_t states;
            friend bool operator==(const Told&, const Told&) = default;
        };
        std::optional<Told> told = {};
        /// The last Configure that changed its size, and the last it had
        /// acknowledged when it drew: it is still to draw for the first
        /// while the second is behind.
        std::uint32_t sized = 0, drawn = 0;
        /// To be told again though nothing in Told changed.
        bool again = false;
        /// What peers were last told of `placed`.
        bool placed_told = false;

        [[nodiscard]] Rect<space::Desktop> rect() const { return {asked.origin, asked.size.empty() ? drew : asked.size}; }
        [[nodiscard]] bool visible() const { return shown && placed; }
        [[nodiscard]] bool late() const { return static_cast<std::int32_t>(sized - drawn) > 0; }
    };

    std::map<wm::WindowId, Window> windows;

    /// A menu or the like. It is over every window, and its own window's
    /// manager never hears of it. Later ones are above earlier ones.
    struct Popup {
        wm::WindowId parent;
        /// Its parent's geometry starts here in its parent; and it is there
        /// in that.
        Point<space::Desktop> within{};
        Rect<space::Desktop> rect{};
        /// What it drew, and how much of its left and top is shadow. Size 0:
        /// nothing yet.
        Size<space::Desktop> drew{};
        Point<space::Desktop> inset{};
        bool grab = false;
        bool dismissed = false;
    };
    std::map<wm::WindowId, Popup> popups;
    /// The window it is, or is a popup of.
    [[nodiscard]] std::optional<wm::WindowId> window_of(wm::WindowId any) const;
    /// Where its pixels start.
    [[nodiscard]] Point<space::Desktop> origin(wm::WindowId any) const;
    [[nodiscard]] bool visible(wm::WindowId popup) const;
    /// Who is typed to: the focused window, or the menu it has open.
    [[nodiscard]] std::optional<wm::WindowId> typing() const;

    /// The window its manager gave the keyboard.
    std::optional<wm::WindowId> focus;
    wm::OutputInfo output;
    std::map<std::string, std::string> properties;

    /// A window appeared: unplaced and hidden, above the others.
    void add(wm::WindowId window, wm::WindowInfo info, Hints hints);
    void remove(wm::WindowId window);
    [[nodiscard]] Window* find(wm::WindowId window);

    /// One thing a manager said, once it is committed. false: it is not the
    /// desk's (a binding, an expectation). One naming a window that is gone
    /// does nothing.
    bool apply(const Saying& s);

    /// The display list: what is shown, lowest first, then what is hidden.
    /// (Not hidden popups: they are nowhere.)
    [[nodiscard]] std::vector<fx::Node> scene() const;
    /// The topmost shown window or popup at a point, and the point in it.
    [[nodiscard]] fx::PointerAt hit(Point<space::Desktop> at) const;

private:
    std::uint64_t top_ = 0;
};

}  // namespace i4::server
