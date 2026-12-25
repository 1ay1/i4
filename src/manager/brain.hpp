#pragma once
// src/manager/brain.hpp — i3 as a window manager peer, without the wire.
//
//   facts (outputs, windows, properties)  --update()-->  orders
//   a chord, a command                    --act()----->  orders
//
// What the session says is written into `outputs`, `windows` and `properties`
// (note()), and update() ends the batch. What comes back is what to tell the
// session, in order, as values: wire.cpp sends them as i4_manager_v1
// requests. No I/O and no clock, so a head can hold one in its model
// (manager.hpp) and draw what it decided in the frame of the keypress.

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "i4/base/geom.hpp"
#include "i4/wm/apply.hpp"
#include "i4/wm/bindings.hpp"
#include "i4/wm/state.hpp"

namespace i4::manager {

// -- what there is ------------------------------------------------------------------

struct Output {
    std::uint32_t id = 0;
    std::string name{};
    Size<space::Desktop> size{};
    /// What bars leave of it, in its own pixels; empty: all of it.
    Rect<space::Desktop> usable{};
    bool removed = false;
    /// Where its left edge is on the desktop: outputs stand in a row. (Brain's.)
    std::int32_t left = 0;
};

/// What a window can ask for: i4_window_v1.ask, by its values.
enum class Ask : std::uint8_t { fullscreen, maximize, minimize, move, resize, attention, menu };

struct Window {
    std::uint32_t id = 0;
    std::string app_id{}, title{};
    /// The size it last drew, and the least and greatest it takes.
    Size<space::Desktop> drew{}, min{}, max{};
    /// It has a parent.
    bool dialog = false;
    std::uint32_t parent = 0;
    /// It draws its own title bar: it knows no other way, or would rather.
    bool own_frame = true;
    bool closed = false;
    /// It asked to enter or leave fullscreen, and was not answered.
    std::optional<bool> fullscreen{};
    /// All it asked for since the last batch.
    struct Asked {
        Ask what;
        std::uint32_t value;
    };
    std::vector<Asked> asked{};

    /// What the session was last told of it. (Brain's.)
    struct Told {
        std::uint32_t output;
        Rect<space::Desktop> rect;
        bool shown, fullscreen, focused;
        std::int32_t border;
        friend bool operator==(const Told&, const Told&) = default;
    };
    std::optional<Told> told{};
};

using Properties = std::map<std::string, std::string, std::less<>>;

/// What is new since the last batch: whole records of what changed (closed
/// and removed ones too, for the last time), and properties, empty ones gone.
struct Facts {
    std::vector<Output> outputs{};
    std::vector<Window> windows{};
    Properties properties{};
};

// -- what to tell the session ---------------------------------------------------------

namespace order {
/// rect: in the output's own pixels.
struct Place { std::uint32_t window, output; Rect<space::Desktop> rect; friend bool operator==(const Place&, const Place&) = default; };
struct Show { std::uint32_t window; bool shown; friend bool operator==(const Show&, const Show&) = default; };
struct States {
    std::uint32_t window;
    bool fullscreen, maximized = false, resizing = false;
    friend bool operator==(const States&, const States&) = default;
};
struct Border { std::uint32_t window; std::int32_t width; std::uint32_t argb; friend bool operator==(const Border&, const Border&) = default; };
struct Raise { std::uint32_t window; friend bool operator==(const Raise&, const Raise&) = default; };
/// 0: no window.
struct Focus { std::uint32_t window; friend bool operator==(const Focus&, const Focus&) = default; };
/// The size the next window will get.
struct Expect { Size<space::Desktop> size; friend bool operator==(const Expect&, const Expect&) = default; };
struct Commit { std::uint32_t serial; friend bool operator==(const Commit&, const Commit&) = default; };
struct Close { std::uint32_t window; friend bool operator==(const Close&, const Close&) = default; };
struct Spawn { std::string command; std::uint32_t output; friend bool operator==(const Spawn&, const Spawn&) = default; };
/// Keep this on the session; empty: drop it.
struct Store { std::string key, value; friend bool operator==(const Store&, const Store&) = default; };
/// What this manager does when a window asks: i4_manager_v1.capabilities.
struct Capabilities { std::uint32_t bits; friend bool operator==(const Capabilities&, const Capabilities&) = default; };

// Not the brain's, but its Manager's (manager.hpp).
/// Manage the session; from whoever does now, if `replace`.
struct Claim { bool replace; friend bool operator==(const Claim&, const Claim&) = default; };
/// This chord is binding `id`, wherever it is typed.
struct Bind { std::uint32_t id; wm::Chord chord; friend bool operator==(const Bind&, const Bind&) = default; };
/// Done with a binding: input goes on.
struct Handled { std::uint32_t asked; friend bool operator==(const Handled&, const Handled&) = default; };
struct Reply { std::uint32_t asked; std::string text; friend bool operator==(const Reply&, const Reply&) = default; };
}  // namespace order
using Order = std::variant<order::Place, order::Show, order::States, order::Border, order::Raise, order::Focus, order::Expect,
                           order::Commit, order::Close, order::Spawn, order::Store, order::Capabilities, order::Claim, order::Bind,
                           order::Handled, order::Reply>;
using Orders = std::vector<Order>;

/// The largest value a property, or an answer, can have.
inline constexpr std::size_t kLargest = 2048;

// -- the manager -----------------------------------------------------------------------

class Brain {
public:
    explicit Brain(wm::Settings settings = {}) : settings_(settings) {}

    std::vector<Output> outputs;
    std::vector<Window> windows;
    Properties properties;

    [[nodiscard]] Window* window(std::uint32_t id);
    [[nodiscard]] Output* output(std::uint32_t id);
    /// Write these down; nothing is done about them yet.
    void note(Facts facts);

    /// The session is ours now: go on from the tree the last manager left on
    /// it, or start one. Always ends in a commit.
    [[nodiscard]] Orders take_over();
    /// The end of a batch of facts, while the session is ours.
    [[nodiscard]] Orders update();
    /// The same while it is another's: only forgets what is gone.
    void watch();

    struct Acted {
        Orders orders;
        std::vector<wm::Result> results;
    };
    [[nodiscard]] Acted act(const wm::Event& event);

    /// The answer to a message, and what doing it came to.
    struct Answered {
        Orders orders;
        std::string text;
    };
    [[nodiscard]] Answered answer(std::string_view name, std::string_view body);

    [[nodiscard]] const wm::State& state() const { return state_; }
    [[nodiscard]] std::optional<wm::WindowId> focus() const { return focus_; }

private:
    void reconcile();
    void commit(Orders& out, bool always = false);
    void save(Orders& out);
    void forget();
    [[nodiscard]] const Output* output_of(wm::ConId con) const;
    [[nodiscard]] Size<space::Desktop> next_size() const;

    wm::Settings settings_;
    wm::State state_{};
    std::uint32_t serial_ = 0, revision_ = 0;
    std::vector<std::uint32_t> order_{};
    std::optional<wm::WindowId> focus_{};
    Size<space::Desktop> expected_{};
    std::string saved_{};
};

}  // namespace i4::manager
