#pragma once
// src/server/session.hpp — i4d's program: every decision, pure.
//
// The windows and where they are (desk.hpp), who arranges them, what each
// window was last told, which heads are attached. Its update functions read
// the model and return effects as values; the host (host.hpp) carries them
// out. Nothing here touches a socket, so all of it runs under
// jaal::headless in tests/test_session.cpp and tests/test_manager.cpp.
//
// Where windows go is a window manager's to say, and there is one at a time:
//   * a peer on the peers' socket that claimed (i4_manager_v1), or
//   * the one in here (builtin.hpp), whose State (link::Server) i4-head
//     holds a replica of. It manages until a peer claims, and again when
//     somebody uses i4-head; or
//   * nobody: a peer managed and left. Windows stay as they are.
// Each says what it wants in the same words (manage.hpp).
//
// The rules the session keeps whoever manages:
//   * a window is configured only when something new is to be said to it
//   * a commit takes effect whole
//   * a frame callback fires only when a head has shown that frame (or at
//     once when no head is attached), so clients draw at the screen's pace
//   * every change to the State goes to every welcomed head, in log order

#include <deque>
#include <map>
#include <optional>
#include <set>
#include <variant>

#include "desk.hpp"
#include "i4/link/predict.hpp"
#include "vocab.hpp"

namespace i4::server {

struct Session {
    struct Head {
        bool welcomed = false;
        /// The connection it is on (0: i4-head's link).
        PeerId peer;
        /// What it can sample in place (up::Caps); empty until it says.
        std::vector<link::up::Format> formats = {};
        bool caps_known = false;
        /// It takes frames as video (a head across a network).
        bool video = false;
        /// Per window: the newest generation it has released.
        std::map<wm::WindowId, std::uint64_t> released = {};
        /// Keys it has pressed and not released: let go of if it leaves,
        /// so a dropped head never leaves a key stuck down in a client.
        std::set<std::uint32_t> held = {};
        /// Its keymap and repeat rate, once it has said.
        std::optional<link::up::Keyboard> keyboard = {};
        link::up::Modifiers mods{};
        /// It says its modifiers exactly (`mods`), not with each key.
        bool exact = false;
        /// The modifiers its last key came with.
        wm::Mods coarse = {};
        /// What its keymap makes of its keys, for matching bindings.
        std::optional<Keysyms> keysyms = {};
    };

    /// Who arranges the desk.
    struct Builtin { friend bool operator==(Builtin, Builtin) = default; };
    struct Nobody { friend bool operator==(Nobody, Nobody) = default; };
    using Manager = std::variant<Builtin, Nobody, ManagerId>;

    /// What a manager has said that is not about windows: gone when it no
    /// longer manages.
    struct Rule {
        std::map<std::uint32_t, say::Bind> bindings = {};
        Size<space::Desktop> expect = {};
        std::uint32_t capabilities = kAllCapabilities;
        /// It has the pointer (i4_manager_v1.grab).
        bool grab = false;
        /// Commits with windows still to draw for them (Desk::Window::late),
        /// oldest first.
        struct Unsettled {
            std::uint32_t serial;
            /// Each with the Configure it has to answer.
            std::map<wm::WindowId, std::uint32_t> windows;
        };
        std::deque<Unsettled> unsettled = {};
        /// Messages (ev::Tell) it has not answered.
        std::set<std::uint32_t> asked = {};
    };

    /// Input as a device sent it.
    struct Said {
        HeadId head;
        link::Input input;
        std::uint32_t time = 0;
        wm::Mods mods = {};
    };

    struct Model {
        link::Server session;
        Desk desk;
        /// What presenters were last told to draw (fx::Scene).
        std::vector<fx::Node> scene;
        std::map<wm::WindowId, std::uint64_t> generation;
        std::optional<wm::WindowId> keyboard;
        /// Who clients were last told is typed to (Desk::typing).
        std::optional<wm::WindowId> typing;
        std::optional<wm::WindowId> pointer;
        /// Where the pointer last was (desktop px): a window that appears
        /// under, or moves away from, a still pointer gets enter/leave.
        std::optional<Point<space::Desktop>> pointer_at;
        std::map<HeadId, Head> heads;
        /// The head whose keyboard clients currently have (the last to type).
        std::optional<HeadId> typist;
        std::vector<link::App> apps;

        /// Launches still running, and how many windows had been mapped
        /// when each began: one that ends with that count unchanged opened
        /// nothing here (it failed, or handed off to an instance elsewhere).
        struct Launch {
            std::string command;
            std::uint64_t maps_at_start;
        };
        std::map<LaunchId, Launch> launches;
        std::uint64_t maps = 0;
        /// What clients were last offered (so a change is announced once):
        /// the formats every sampling head shares (nullopt: no such head),
        /// and whether a video head needs the session's GPU to encode them.
        std::optional<std::vector<link::up::Format>> offered;
        bool offered_video = false, offered_once = false;
        /// How the pointer looks now; every head shows it, new ones at once.
        link::down::Cursor cursor;

        Manager manager = Builtin{};
        /// Rises when `manager` changes: what was asked of an earlier one is
        /// not this one's to answer.
        std::uint32_t term = 0;
        Rule rule;
        /// Every i4_manager_v1, and who it was last told manages.
        struct Peer {
            PeerId peer;
            fact::Who told;
        };
        std::map<ManagerId, Peer> managers;
        std::uint32_t configures = 0, bindings = 0;  // numbered so far

        /// The binding whose answer (handled) all input waits for, and that
        /// input.
        std::optional<std::uint32_t> holding;
        std::deque<Said> waiting;
        /// Keys and buttons down that a binding took: their release is its
        /// too, whoever manages by then.
        struct Taken {
            std::uint32_t binding, term;
            bool button;
            bool interrupted = false;
        };
        std::map<std::pair<HeadId, std::uint32_t>, Taken> taken;
        /// Buttons down, and those of them an application was told of.
        std::set<std::pair<HeadId, std::uint32_t>> buttons, passed;
    };

    using Msg = Event;
    using Cmd = jaal::Cmd<Msg, do_configure, do_close, do_keyboard_focus, do_pointer_at, do_key, do_button, do_send,
                          do_share, do_frames_done, do_release, do_formats, do_drop, do_spawn, do_keyboard,
                          do_modifiers, do_scroll, do_apps, do_notice, do_told, do_scene, do_inform, do_hold,
                          do_read_keymap, do_cursor, do_warp, do_capabilities, do_place_popup, do_dismiss>;

    /// Scan the .desktop files off the loop; they arrive as ev::AppsFound.
    static Cmd init(Model& m);

    static Cmd update(Model& m, ev::OutputReady e);
    static Cmd update(Model& m, ev::Resized e);
    static Cmd update(Model& m, ev::Mapped e);
    static Cmd update(Model& m, ev::Retitled e);
    static Cmd update(Model& m, ev::Unmapped e);
    static Cmd update(Model& m, ev::Committed e);
    static Cmd update(Model& m, ev::HeadJoined e);
    static Cmd update(Model& m, ev::HeadSaid e);
    static Cmd update(Model& m, ev::HeadLeft e);
    static Cmd update(Model& m, ev::AppsFound e);
    static Cmd update(Model& m, ev::Launched e);
    static Cmd update(Model& m, ev::Exited e);
    static Cmd update(Model& m, ev::CursorChanged e);
    /// Put to whoever manages. The words of the one in here are i3-msg's:
    /// "command" (body: i3 commands; answered with nothing, or with what was
    /// wrong, a line each) and "get_tree" (answered with the workspaces in
    /// i3's notation).
    static Cmd update(Model& m, ev::Tell e);
    static Cmd update(Model& m, ev::Asked e);
    static Cmd update(Model& m, ev::ManagerJoined e);
    static Cmd update(Model& m, ev::ManagerSaid e);
    static Cmd update(Model& m, ev::ManagerLeft e);
    static Cmd update(Model& m, ev::KeysymsKnown e);
    static Cmd update(Model& m, ev::HeldLong e);
    static Cmd update(Model& m, ev::UnsettledLong e);
    static Cmd update(Model& m, ev::PopupAsked e);

    // The host's events are the program's messages, one for one.
    template <class E>
        requires requires(Model& m, E e) { update(m, std::move(e)); }
    static std::optional<Msg> on(const Model&, const E& e) {
        return Msg{e};
    }
};

}  // namespace i4::server
