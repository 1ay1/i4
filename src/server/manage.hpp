#pragma once
// src/server/manage.hpp — what a window manager and the session say to each
// other, as values.
//
// The words are i4_manager_v1's (protocols/i4/i4-manager-v1.xml). A manager
// on the peers' socket has them read off the wire by host_manager.cpp; the
// one inside i4d (builtin.hpp) makes the same ones. So the desk (desk.hpp)
// cannot tell who arranges it.
//
//   say::*   pending until commit: where windows go, focus, bindings
//   ask::*   what a manager does at once, a commit among them
//   fact::*  what managers are told

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "i4/base/geom.hpp"
#include "i4/base/id.hpp"
#include "i4/wm/bindings.hpp"
#include "i4/wm/state.hpp"

namespace i4::server {

/// An i4_manager_v1 some peer bound: one that manages, or could.
using ManagerId = Id<struct ManagerTag>;
/// A connection on the peers' socket. 0: not from there (i4-head's link).
using PeerId = Id<struct PeerTag>;

/// i4_window_v1.states, as bits.
namespace states {
inline constexpr std::uint32_t maximized = 1, fullscreen = 2, resizing = 4, tiled_left = 8, tiled_right = 16, tiled_top = 32,
                               tiled_bottom = 64, tiled = tiled_left | tiled_right | tiled_top | tiled_bottom;
}
/// i4_window_v1.edges, every one.
inline constexpr std::uint32_t kAllEdges = 15;
/// i4_manager_v1.capabilities, every one.
inline constexpr std::uint32_t kAllCapabilities = 15;

/// What an application says of its window that only a peer manager is told.
struct Hints {
    std::int32_t pid = 0;
    Size<space::Desktop> min{}, max{};  // 0: no limit
    std::optional<wm::WindowId> parent = {};
    /// i4_window_v1.decoration_hint: 0, it draws its own frame whatever it is told.
    std::uint32_t frame = 0;
    friend bool operator==(const Hints&, const Hints&) = default;
};

/// The line around a window, outside its rectangle.
struct Border {
    std::uint32_t edges = 0;
    std::int32_t width = 0;
    std::uint32_t argb = 0;
    friend bool operator==(const Border&, const Border&) = default;
};

/// What a head's keymap makes of its keys: the keysym by evdev code (in the
/// first layout, no modifier held), and the masks of the modifiers a binding
/// can name.
struct Keysyms {
    std::vector<std::uint32_t> sym;
    std::uint32_t shift = 0, ctrl = 0, alt = 0, super = 0;
};

namespace say {
/// Size 0: the window chooses.
struct Place { wm::WindowId window; Rect<space::Desktop> rect; };
struct Show { wm::WindowId window; bool shown; };
struct Raise { wm::WindowId window; };
struct Above { wm::WindowId window, sibling; };
struct States { wm::WindowId window; std::uint32_t states; };
struct Line { wm::WindowId window; Border border; };
struct Focus { std::optional<wm::WindowId> window; };
/// The size a new window is asked for before its manager has heard of it.
struct Expect { Size<space::Desktop> size; };
enum class By : std::uint8_t { key, sym, button };
struct Bind { std::uint32_t id; By by; wm::Mods mods; std::uint32_t code; };
struct Unbind { std::uint32_t id; };
struct Warp { Point<space::Desktop> at; };
struct Capabilities { std::uint32_t bits; };
}  // namespace say
using Saying = std::variant<say::Place, say::Show, say::Raise, say::Above, say::States, say::Line, say::Focus, say::Expect,
                            say::Bind, say::Unbind, say::Warp, say::Capabilities>;

namespace ask {
struct Claim { bool replace; };
struct Commit { std::uint32_t serial; std::vector<Saying> sayings; };
struct Handled { std::uint32_t serial; };
struct Grab { std::uint32_t shape; };
struct Ungrab {};
struct Close { wm::WindowId window; };
/// On the session, or on a window. An empty value removes the key.
struct SetProperty { std::optional<wm::WindowId> window; std::string key, value; };
struct Reply { std::uint32_t serial; std::string body; };
}  // namespace ask
using Asking = std::variant<ask::Claim, ask::Commit, ask::Handled, ask::Grab, ask::Ungrab, ask::Close, ask::SetProperty, ask::Reply>;

namespace fact {
enum class Who : std::uint8_t { none, you, other };
struct Holder { Who who; };
struct Output { wm::OutputInfo info; };
/// It is there, or something it says of itself changed.
struct Window { wm::WindowId window; wm::WindowInfo info; Hints hints; };
struct Placed { wm::WindowId window; bool placed; };
struct Drew { wm::WindowId window; Size<space::Desktop> size; };
struct Property { std::optional<wm::WindowId> window; std::string key, value; };
struct Keyboard { std::optional<wm::WindowId> window; };
/// i4_window_v1.ask.
struct Asks { wm::WindowId window; std::uint32_t what, value; };
struct Entered { wm::WindowId window; };
struct Interacted { wm::WindowId window; };
struct Closed { wm::WindowId window; };
enum class Press : std::uint8_t { released, pressed, interrupted };
struct Binding { std::uint32_t serial, id; Press state; std::uint32_t time; };
struct Drag { Point<space::Desktop> at; };
struct DragEnd {};
struct Message { std::uint32_t serial; std::string name, body; };
struct Settled { std::uint32_t serial; };
/// The end of a batch of state.
struct Update {};
}  // namespace fact
using Fact = std::variant<fact::Holder, fact::Output, fact::Window, fact::Placed, fact::Drew, fact::Property, fact::Keyboard,
                          fact::Asks, fact::Entered, fact::Interacted, fact::Closed, fact::Binding, fact::Drag, fact::DragEnd,
                          fact::Message, fact::Settled, fact::Update>;

}  // namespace i4::server
