#pragma once
// src/head/desktop.hpp — i4-head --desktop: an ordinary desktop.
//
//   a panel with a launcher, the open windows and a clock; windows with title
//   bars that overlap, move, snap to edges and halves, minimize, maximize
//
// A second program for the host Head runs on (host.hpp), so frames, the GPU,
// the keyboard and the cursor are Head's own code: its Model is a Head's and
// one more manager (manager/stack.hpp). What differs is who arranges the
// windows, and that a press here is looked up on the shell first:
//
//   desktop.cpp  what a key, a press and a movement do
//   shell.cpp    where everything is (hit()), and how it looks (view())
//
// Both of shell.cpp's are over the same rectangles, so what is drawn as a
// button is one.

#include <array>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "../manager/stack.hpp"
#include "head.hpp"

namespace i4::head {

struct Desktop {
    using At = Point<space::Desktop>;
    using Area = Rect<space::Desktop>;

    /// What is at a point.
    struct Hit {
        enum class On : std::uint8_t {
            nothing,
            client,
            popup,
            title,
            close,
            maximize,
            minimize,
            edge,
            panel,
            start,
            task,
            peek,
            menu,
            app,
            leave,
            context,
            choice,
            switcher,
            window,
            other,
        };
        On on = On::nothing;
        std::uint32_t window = 0;
        std::uint32_t edges = 0;
        std::size_t row = 0;
        friend bool operator==(const Hit&, const Hit&) = default;
    };

    /// What a window's menu offers (right click on its title or its task).
    enum class Choice : std::uint8_t { minimize, maximize, left, right, fullscreen, close };
    static constexpr std::array choices{Choice::minimize, Choice::maximize,   Choice::left,
                                        Choice::right,    Choice::fullscreen, Choice::close};

    struct Model : Head::Model {
        manager::Stack stack;

        /// Windows on their way to where they are, and how much of each is
        /// to be seen: one that opens grows in, one put away goes to its task.
        std::map<std::uint32_t, Moving> moving;
        std::map<std::uint32_t, mayag::Animated<float>> seen;
        /// Where a window being moved would snap to.
        std::optional<Moving> preview;

        struct Context {
            std::uint32_t window;
            At at;
        };
        std::optional<Context> context;
        /// Alt+Tab, while Alt is down: last used first.
        struct Switcher {
            std::vector<std::uint32_t> windows;
            std::size_t at = 0;
            std::uint32_t held = 0;  // the real modifiers that keep it open
        };
        std::optional<Switcher> switcher;
        /// The launcher's first row on screen.
        std::size_t menu_top = 0;

        /// Under the pointer, and pressed and not let go.
        Hit over;
        std::optional<Hit> armed;
        /// Buttons whose press an application was given, and which one.
        std::set<std::uint32_t> through;
        std::uint32_t through_to = 0;
        /// Where that was.
        At pressed{};
        /// Presses of ours the session will tell every manager of.
        int echoes = 0;
        /// Whether the session knows the pointer is over a window.
        bool inside = false;
        /// What the application under the pointer wants it to look like.
        link::down::Cursor client_cursor{};
        std::uint32_t cursor = 1;
        /// Super went down and nothing else since.
        bool super_alone = false;

        std::string time, date;
    };

    using Msg = Head::Msg;
    using Cmd = Head::Cmd;
    using Sub = Head::Sub;

    static Cmd init(Model& m);
    static Cmd update(Model& m, Heard h);
    static Cmd update(Model& m, manager::News n);
    static Cmd update(Model& m, Scene s);
    static Cmd update(Model& m, KeyInput k);
    static Cmd update(Model& m, ModsInput k);
    static Cmd update(Model& m, KeyboardLeft k);
    static Cmd update(Model& m, ScrollInput s);
    static Cmd update(Model& m, mayag::ScrollEvent s);
    static Cmd update(Model& m, mayag::KeyEvent k);
    static Cmd update(Model& m, mayag::TextEvent t);
    static Cmd update(Model& m, mayag::MouseMove e);
    static Cmd update(Model& m, mayag::MouseDown e);
    static Cmd update(Model& m, mayag::MouseUp e);
    static Cmd update(Model& m, mayag::ResizeEvent e);
    static Cmd update(Model& m, Head::Tick t);
    static Cmd update(Model&, mayag::Clicked) { return {}; }
    // The rest is a head's, whoever arranges the windows.
    template <class E>
        requires(std::same_as<E, GpuDone> || std::same_as<E, GpuReady> || std::same_as<E, Lost> || std::same_as<E, SoftwareVideo> ||
                 std::same_as<E, KeymapInput> || std::same_as<E, RepeatInput> || std::same_as<E, Head::ClearNotice> ||
                 std::same_as<E, mayag::CloseRequest>)
    static Cmd update(Model& m, E e) {
        return Head::update(m, std::move(e));
    }

    template <class E>
        requires std::constructible_from<Msg, E>
    static std::optional<Msg> on(const Model&, const E& e) {
        return Msg{e};
    }

    static Sub subscribe(const Model& m);
    static mayag::Node view(const Model& m);

    // -- where things are (shell.cpp) ---------------------------------------------------
    static constexpr std::int32_t title_height = 34, panel_height = 48;
    [[nodiscard]] static Hit hit(const Model& m, At at);
    /// button 0 is the one at the corner: close, maximize, minimize.
    [[nodiscard]] static Area title_button(Area outer, int button);
    [[nodiscard]] static Area start_button(Size<space::Desktop> screen);
    [[nodiscard]] static Area task(const Model& m, std::size_t i);
    [[nodiscard]] static Area menu(const Model& m);
    [[nodiscard]] static std::size_t menu_rows(const Model& m);
    [[nodiscard]] static Area menu_row(const Model& m, std::size_t on_screen);
    [[nodiscard]] static Area leave_button(const Model& m);
    [[nodiscard]] static Area context(const Model& m);
    [[nodiscard]] static Area context_row(const Model& m, std::size_t i);
    [[nodiscard]] static Area switcher(const Model& m);
    [[nodiscard]] static Area switcher_row(const Model& m, std::size_t i);
    /// The windows with a task on the panel, in the order they were opened.
    [[nodiscard]] static std::vector<std::uint32_t> tasks(const Model& m);
};

}  // namespace i4::head
