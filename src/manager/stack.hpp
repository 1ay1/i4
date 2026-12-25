#pragma once
// src/manager/stack.hpp — an ordinary desktop's window manager: windows that
// overlap, with title bars, moved and sized by hand.
//
// What i3 is in brain.hpp and manager.hpp, for people who want neither: the
// same News in and the same Orders out, so it runs over the same Wire. Pure:
// i4-head --desktop holds one in its model and draws what it decided in the
// same frame (head/desktop.hpp).
//
// Rectangles are of the whole window, title bar included (`outer`), unless
// they are said to be its `content`, which is what the session knows.

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "manager.hpp"

namespace i4::manager {

/// Where a window is when it is not where it was put: all of the work area,
/// or a half or a quarter of it.
enum class Fill : std::uint8_t { none, maximized, left, right, top_left, top_right, bottom_left, bottom_right };

/// The sides a resize moves: bits, as xdg_toplevel.resize_edge has them.
namespace edge {
inline constexpr std::uint32_t top = 1, bottom = 2, left = 4, right = 8;
}

enum class Direction : std::uint8_t { left, right, up, down };

/// What the shell draws around windows, in pixels.
struct Look {
    std::int32_t title = 34, panel = 48;
};

class Stack {
public:
    using Point = i4::Point<space::Desktop>;
    using Size = i4::Size<space::Desktop>;
    using Rect = i4::Rect<space::Desktop>;

    Stack() = default;
    explicit Stack(Look look) : look_(look) {}

    struct Frame {
        std::uint32_t window = 0;
        /// Where it goes when it fills nothing.
        Rect normal{};
        Fill fill = Fill::none;
        bool fullscreen = false, minimized = false;
        /// It has drawn, and has a place.
        bool placed = false;
        /// Its size is its own: nobody has set it here.
        bool own_size = true;
        /// It wants to be looked at.
        bool attention = false;
    };

    // -- the session ---------------------------------------------------------------
    [[nodiscard]] Orders hear(News news);
    [[nodiscard]] bool attached() const { return attached_; }
    [[nodiscard]] bool mine() const { return attached_ && holder_ == Holder::you; }
    /// Take the session from whoever manages it.
    [[nodiscard]] Orders claim(bool replace = true);
    /// What windows asked for that only who has the pointer can do: to be
    /// moved, resized, or shown their menu.
    struct Wish {
        std::uint32_t window;
        Ask what;
        std::uint32_t value;
    };
    [[nodiscard]] std::vector<Wish> wishes() { return std::exchange(wishes_, {}); }

    // -- what a person does ----------------------------------------------------------
    [[nodiscard]] Orders activate(std::uint32_t window);
    [[nodiscard]] Orders minimize(std::uint32_t window);
    [[nodiscard]] Orders fill(std::uint32_t window, Fill to);
    [[nodiscard]] Orders toggle_maximize(std::uint32_t window);
    [[nodiscard]] Orders toggle_fullscreen(std::uint32_t window);
    /// $mod+arrow: a half, then a quarter; up to all of it, down and away.
    [[nodiscard]] Orders push(std::uint32_t window, Direction to);
    [[nodiscard]] Orders close(std::uint32_t window) const { return {order::Close{window}}; }
    /// Everything out of the way; again: back.
    [[nodiscard]] Orders show_desktop();
    [[nodiscard]] Orders spawn(std::string command) const;

    // -- moving and sizing, with the pointer ----------------------------------------
    [[nodiscard]] Orders begin_move(std::uint32_t window, Point at);
    [[nodiscard]] Orders begin_resize(std::uint32_t window, std::uint32_t edges, Point at);
    [[nodiscard]] Orders drag(Point at);
    [[nodiscard]] Orders drop();
    /// As it was before.
    [[nodiscard]] Orders cancel();
    [[nodiscard]] std::optional<std::uint32_t> dragging() const {
        return drag_ ? std::optional{drag_->window} : std::nullopt;
    }
    /// What letting go here would do.
    [[nodiscard]] Fill snap() const { return drag_ ? drag_->snap : Fill::none; }

    // -- what there is ------------------------------------------------------------------
    /// Lowest first, minimized ones lowest of all: reversed, last used first.
    [[nodiscard]] const std::vector<Frame>& frames() const { return frames_; }
    /// In the order they were opened.
    [[nodiscard]] const std::vector<Window>& windows() const { return windows_; }
    [[nodiscard]] const Window* window(std::uint32_t id) const;
    [[nodiscard]] const Frame* frame(std::uint32_t id) const;
    /// 0: none.
    [[nodiscard]] std::uint32_t active() const { return active_; }
    [[nodiscard]] Size screen() const { return screen_; }
    /// The screen less the panel.
    [[nodiscard]] Rect work() const;
    [[nodiscard]] Rect area(Fill fill) const;
    [[nodiscard]] bool titled(const Frame& f) const;
    [[nodiscard]] Rect outer(const Frame& f) const;
    [[nodiscard]] Rect content(const Frame& f) const;
    /// In words, a window each (i4-watch --run "").
    [[nodiscard]] std::string overview() const;

private:
    struct Drag {
        std::uint32_t window;
        std::uint32_t edges;  // 0: it is being moved
        Point from;
        Rect start;
        Frame was;
        bool moved = false;
        Fill snap = Fill::none;
    };
    struct Told {
        Rect content{};
        bool shown = false;
        order::States states{};
    };

    [[nodiscard]] Frame* find(std::uint32_t id);
    [[nodiscard]] Orders take_over();
    [[nodiscard]] Orders update();
    [[nodiscard]] Orders commit();
    void note(Facts facts);
    void asked(const Window& w);
    void raise(std::uint32_t id);
    void activated(std::uint32_t id);
    void minimized(Frame& f, bool is);
    void next_active();
    void put(Frame& f);
    void reachable(Rect& r) const;
    void restore();
    [[nodiscard]] std::string packed() const;

    Look look_{};
    Holder holder_ = Holder::none;
    bool attached_ = false, claiming_ = false;
    std::uint32_t output_ = 0;
    Size screen_{};
    std::vector<Window> windows_{};
    Properties properties_{};
    std::vector<Frame> frames_{};
    std::uint32_t active_ = 0;
    std::optional<Drag> drag_{};
    std::vector<Wish> wishes_{};
    /// What show_desktop() put away.
    std::vector<std::uint32_t> away_{};

    // What the session was last told.
    std::uint32_t serial_ = 0;
    std::map<std::uint32_t, Told> told_{};
    std::vector<std::uint32_t> told_order_{};
    std::optional<std::uint32_t> told_focus_{};
    std::string saved_{};
};

}  // namespace i4::manager
