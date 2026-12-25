#pragma once
// src/server/vocab.hpp — what i4d's host and its program say to each other.
//
// i4d is a jaal program (session.hpp) and a jaal host (host.hpp), and this
// is the whole conversation between them:
//
//   host  --event-->  Session::on(model, event) -> Msg -> update -> Cmd
//   host  <--effect-- the Cmd's effects, as values, carried out by handle()
//
// The PROGRAM is pure: the replicated window manager, every decision about
// who is told what, focus, pacing. No fd, no protocol object, no syscall.
// The HOST is the imperative shell: the Wayland display (i4::wl), each
// client's objects, the link sockets to heads. It turns what clients and
// heads do into the events below, and does what the effects below say.
//
// So everything i4d decides is testable with jaal::headless and no socket:
// send events, read the recorded effects (tests/test_session.cpp).

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <jaal/jaal.hpp>

#include "../transport/sendable.hpp"
#include "i4/base/flags.hpp"
#include "i4/base/geom.hpp"
#include "i4/base/id.hpp"
#include "i4/link/protocol.hpp"
#include "i4/wm/state.hpp"
#include "manage.hpp"
#include "popup.hpp"

namespace i4::server {

/// A head attached over the link: one connection.
using HeadId = Id<struct HeadTag>;
/// One `exec`: a process i4d started.
using LaunchId = Id<struct LaunchTag>;

// -- events: host -> program -------------------------------------------------

namespace ev {
/// The session's output, as configured (until heads report theirs).
struct OutputReady { wm::OutputInfo info; };
/// A presenter's screen is this big: so is the session's output now.
struct Resized { Size<space::Desktop> size; };
/// A toplevel's first commit: the client wants to be a window.
struct Mapped { wm::WindowId window; wm::WindowInfo info; Hints hints = {}; };
/// Its title, app id, transient-ness or a hint changed.
struct Retitled { wm::WindowId window; wm::WindowInfo info; Hints hints = {}; };
/// It asks for something (i4_window_v1.ask): to be fullscreen, to be moved.
struct Asked { wm::WindowId window; std::uint32_t what, value; };
/// Destroyed, or its client went away.
struct Unmapped { wm::WindowId window; };
/// It committed new pixels: content generation `generation`, of `size`,
/// drawn knowing fx::Configure number `answers`.
struct Committed {
    wm::WindowId window;
    std::uint64_t generation;
    Size<space::Desktop> size{};
    std::uint32_t answers = 0;
    /// A popup's: how much of its left and top is shadow.
    Point<space::Desktop> inset{};
};
/// A menu, a dropdown, a tooltip: `window` (numbered as windows are, but no
/// manager hears of it) wants to be `at` by `parent`, a window or a popup,
/// `within` which its geometry starts. Asked again, it moves. fx::PlacePopup
/// answers; it is on the screen once it has drawn.
struct PopupAsked {
    wm::WindowId window, parent;
    Positioner at;
    Point<space::Desktop> within{};
    /// It has the keyboard, and goes when somebody clicks elsewhere.
    bool grab = false;
    /// xdg_popup.reposition's.
    std::optional<std::uint32_t> token = {};
};
/// `peer`: the connection it is on, for an input device or a presenter.
struct HeadJoined { HeadId head; PeerId peer{}; };
/// A decoded message from a head (the host refuses undecodable ones). `time`
/// is an input's, by the device's clock (0: not known), and `mods` what the
/// device says is held, for an input that does not carry them.
struct HeadSaid { HeadId head; link::Up message; std::uint32_t time = 0; wm::Mods mods{}; };
struct HeadLeft { HeadId head; };
/// What can be launched here (the .desktop files), scanned off the loop.
struct AppsFound { std::vector<link::App> apps; };
/// fx::Spawn's answer: the process started (or could not).
struct Launched { LaunchId launch; std::string command; bool started; };
/// A launched process ended, and was reaped.
struct Exited { LaunchId launch; bool signalled; std::int32_t code; };
/// The client under the pointer changed how the pointer looks (or the
/// pointer moved to another client / to nothing: the default arrow).
struct CursorChanged { link::down::Cursor cursor; };
/// A control peer says something to the window manager (i4_control_v1
/// tell). `ticket` is the host's name for the question: fx::Told carries it
/// back.
struct Tell { std::uint32_t ticket; std::string name; std::string body; };
/// A peer bound i4_manager_v1: it may manage, and hears what a manager does.
struct ManagerJoined { ManagerId manager; PeerId peer; };
struct ManagerSaid { ManagerId manager; Asking asking; };
struct ManagerLeft { ManagerId manager; };
/// fx::ReadKeymap's answer. None: that keymap does not compile.
struct KeysymsKnown { HeadId head; std::optional<Keysyms> keysyms; };
/// The manager was given long enough to answer this binding.
struct HeldLong { std::uint32_t serial; };
/// Windows were given long enough to draw for this commit, `term` being
/// which manager's (Session::Model::term).
struct UnsettledLong { std::uint32_t term, serial; };
}  // namespace ev

using Event = std::variant<ev::OutputReady, ev::Resized, ev::Mapped, ev::Retitled, ev::Unmapped, ev::Committed,
                           ev::HeadJoined, ev::HeadSaid, ev::HeadLeft, ev::AppsFound, ev::Launched, ev::Exited,
                           ev::CursorChanged, ev::Tell, ev::Asked, ev::ManagerJoined, ev::ManagerSaid, ev::ManagerLeft,
                           ev::KeysymsKnown, ev::HeldLong, ev::UnsettledLong, ev::PopupAsked>;

// -- effects: program -> host ---------------------------------------------------
//
// Each is a jaal::pure_fx: a plain payload the host has a handle() for. A
// program that asks for an effect the host cannot run does not compile.

namespace fx {
/// Tell a window its size (0: its own to choose), whether it is the active
/// one, and i4_window_v1.states (xdg configure). `number` rises with each:
/// ev::Committed::answers names the last one the window has acknowledged.
struct Configure {
    wm::WindowId window;
    Size<space::Desktop> size;
    bool activated;
    std::uint32_t states = 0;
    std::uint32_t number = 0;
};
/// Ask a window to close (xdg_toplevel.close).
struct Close { wm::WindowId window; };
/// Keyboard enter/leave: this window, or none.
struct KeyboardFocus { std::optional<wm::WindowId> window; };
/// Under the pointer: this window at this point in it, or none.
struct PointerAt { std::optional<wm::WindowId> window; Point<space::Surface> at; };
/// Input for whoever has keyboard / pointer focus.
struct Key { std::uint32_t code; bool pressed; wm::Mods mods; };
struct Button { std::uint32_t button; bool pressed; };
/// The keymap and repeat rate clients should use (the typing head's own).
struct Keyboard { link::up::Keyboard keyboard; };
/// Exact xkb modifier masks in that keymap.
struct Modifiers { link::up::Modifiers mods; };
/// One pointer frame of scrolling for whoever has the pointer.
struct Scroll { link::up::Scroll scroll; };
/// A link message to these heads.
struct Send { std::vector<HeadId> to; link::Down message; };
/// A window's current pixels to these heads (the host owns the buffer).
struct Share { std::vector<HeadId> to; wm::WindowId window; };
/// Frames up to `generation` have been shown: fire the frame callbacks.
struct FramesDone { wm::WindowId window; std::uint64_t generation; };
/// Every head is done reading frames up to `generation`: their buffers may
/// go back to the client (wl_buffer.release), the current one excepted.
struct Release { wm::WindowId window; std::uint64_t generation; };
/// What clients should render into: the GPU buffer layouts every attached
/// head can sample in place (nullopt: no head samples), and whether a video
/// head also needs them encodable by the session's GPU. The host intersects
/// with what its encoder imports. Empty in the end: shm only.
struct Formats { std::optional<std::vector<link::up::Format>> formats; bool video = false; };
/// Disconnect a head that broke the protocol.
struct Drop { HeadId head; };
/// Start a process in the session (answered by ev::Launched).
struct Spawn { std::string command; };
/// What can be launched here, for the control peers (i4_control_v1).
struct Apps { std::vector<link::App> apps; };
/// Something the person should know, for the control peers.
struct Notice { std::string text; };
/// The window manager's answer to ev::Tell. Not `answered`: there is none.
struct Told { std::uint32_t ticket; std::string body; bool answered = true; };
/// To these peers' i4_manager_v1, in order.
struct Inform { std::vector<ManagerId> to; std::vector<Fact> facts; };
/// Input is being held back, or no longer: what devices send meanwhile has
/// reached no client.
struct Hold { bool on; };
/// What the keys of this keymap are (none: the session's own). Answered by
/// ev::KeysymsKnown.
struct ReadKeymap { HeadId head; std::optional<link::up::Keyboard> keyboard; };
/// The pointer looks like this whatever is under it
/// (wp_cursor_shape_device_v1.shape), until a client next says.
struct Cursor { std::uint32_t shape; };
/// Heads with a pointer to move: put it here.
struct Warp { Point<space::Desktop> at; };
/// What windows are told may usefully be asked for (i4_manager_v1).
struct Capabilities { std::uint32_t bits; };
/// A rectangle of pixels on the output: a window's surface, where the
/// window manager put it (i4_output_v1's node).
struct Node {
    wm::WindowId window;
    Rect<space::Desktop> rect;
    bool shown = true;
    Border border{};
    /// A popup's: the node it belongs to.
    std::optional<wm::WindowId> parent = {};
    friend bool operator==(const Node&, const Node&) = default;
};
/// Everything a presenter draws, lowest first; then what is hidden but
/// kept sized (background tabs, other workspaces). Sent when it changes.
struct Scene { std::vector<Node> nodes; };
/// A popup goes here, in its parent's window geometry.
struct PlacePopup { wm::WindowId window; Rect<space::Desktop> rect; std::optional<std::uint32_t> token; };
/// It is to go (xdg_popup.popup_done).
struct Dismiss { wm::WindowId window; };
}  // namespace fx

// The effect rows. Named `do_*` so they can never collide with POSIX
// functions (close, send) pulled in by any header.
using do_configure = jaal::pure_fx<fx::Configure, "i4d.configure">;
using do_close = jaal::pure_fx<fx::Close, "i4d.close">;
using do_keyboard_focus = jaal::pure_fx<fx::KeyboardFocus, "i4d.keyboard_focus">;
using do_pointer_at = jaal::pure_fx<fx::PointerAt, "i4d.pointer_at">;
using do_key = jaal::pure_fx<fx::Key, "i4d.key">;
using do_button = jaal::pure_fx<fx::Button, "i4d.button">;
using do_keyboard = jaal::pure_fx<fx::Keyboard, "i4d.keyboard">;
using do_modifiers = jaal::pure_fx<fx::Modifiers, "i4d.modifiers">;
using do_scroll = jaal::pure_fx<fx::Scroll, "i4d.scroll">;
using do_send = jaal::pure_fx<fx::Send, "i4d.send">;
using do_share = jaal::pure_fx<fx::Share, "i4d.share">;
using do_frames_done = jaal::pure_fx<fx::FramesDone, "i4d.frames_done">;
using do_release = jaal::pure_fx<fx::Release, "i4d.release">;
using do_formats = jaal::pure_fx<fx::Formats, "i4d.formats">;
using do_drop = jaal::pure_fx<fx::Drop, "i4d.drop">;
using do_spawn = jaal::pure_fx<fx::Spawn, "i4d.spawn">;
using do_apps = jaal::pure_fx<fx::Apps, "i4d.apps">;
using do_notice = jaal::pure_fx<fx::Notice, "i4d.notice">;
using do_told = jaal::pure_fx<fx::Told, "i4d.told">;
using do_scene = jaal::pure_fx<fx::Scene, "i4d.scene">;
using do_inform = jaal::pure_fx<fx::Inform, "i4d.inform">;
using do_hold = jaal::pure_fx<fx::Hold, "i4d.hold">;
using do_read_keymap = jaal::pure_fx<fx::ReadKeymap, "i4d.read_keymap">;
using do_cursor = jaal::pure_fx<fx::Cursor, "i4d.cursor">;
using do_warp = jaal::pure_fx<fx::Warp, "i4d.warp">;
using do_capabilities = jaal::pure_fx<fx::Capabilities, "i4d.capabilities">;
using do_place_popup = jaal::pure_fx<fx::PlacePopup, "i4d.place_popup">;
using do_dismiss = jaal::pure_fx<fx::Dismiss, "i4d.dismiss">;

}  // namespace i4::server

static_assert(jaal::Sendable<i4::server::Event>, "every event crosses into the program");
