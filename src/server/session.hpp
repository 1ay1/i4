#pragma once
// src/server/session.hpp — i4d's program: every decision, pure.
//
// The window manager's truth (link::Server: the State and its event log),
// what each window was last told, who has focus, which heads are attached.
// Its update functions read the model and return effects as values; the
// host (host.hpp) carries them out. Nothing here touches a socket, so all
// of it runs under jaal::headless in tests/test_session.cpp.
//
// The rules it keeps:
//   * every State change goes out to every welcomed head, in log order
//   * a window is configured only when arrange(state) says something new
//     about it, and only with what arrange says
//   * a frame callback fires only when a head has shown that frame (or at
//     once when no head is attached), so clients draw at the screen's pace

#include <map>
#include <optional>
#include <set>
#include <variant>

#include "i4/link/predict.hpp"
#include "i4/wm/arrange.hpp"
#include "vocab.hpp"

namespace i4::server {

struct Session {
    struct Told {
        Size<space::Desktop> size;
        bool activated;
        friend bool operator==(const Told&, const Told&) = default;
    };
    struct Head {
        bool welcomed = false;
        /// What it can sample in place (up::Caps); empty until it says.
        std::vector<link::up::Format> formats;
        bool caps_known = false;
        /// It takes frames as video (a head across a network).
        bool video = false;
        /// Per window: the newest generation it has released.
        std::map<wm::WindowId, std::uint64_t> released;
        /// Keys it has pressed and not released: let go of if it leaves,
        /// so a dropped head never leaves a key stuck down in a client.
        std::set<std::uint32_t> held;
        /// Its keymap and repeat rate, once it has said.
        std::optional<link::up::Keyboard> keyboard;
        link::up::Modifiers mods{};
    };

    struct Model {
        link::Server session;
        wm::Arrangement arranged;
        /// What presenters were last told to draw (fx::Scene).
        std::vector<fx::Node> scene;
        std::map<wm::WindowId, Told> told;
        std::map<wm::WindowId, std::uint64_t> generation;
        std::optional<wm::WindowId> keyboard;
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
    };

    using Msg = Event;
    using Cmd = jaal::Cmd<Msg, do_configure, do_close, do_keyboard_focus, do_pointer_at, do_key, do_button, do_send,
                          do_share, do_frames_done, do_release, do_formats, do_drop, do_spawn, do_keyboard,
                          do_modifiers, do_scroll, do_apps, do_notice, do_told, do_scene>;

    /// Scan the .desktop files off the loop; they arrive as ev::AppsFound.
    static Cmd init(Model& m);

    static Cmd update(Model& m, ev::OutputReady e);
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
    /// The window manager is still in here, so it is the one told. Its
    /// words are i3-msg's: "command" (body: i3 commands; answered with
    /// nothing, or with what was wrong, a line each) and "get_tree"
    /// (answered with the workspaces in i3's notation).
    static Cmd update(Model& m, ev::Tell e);

    // The host's events are the program's messages, one for one.
    template <class E>
        requires requires(Model& m, E e) { update(m, std::move(e)); }
    static std::optional<Msg> on(const Model&, const E& e) {
        return Msg{e};
    }
};

}  // namespace i4::server
