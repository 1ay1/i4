#pragma once
// src/server/pace.hpp — how much may be on its way to a presenter.
//
// A presenter across a network says when each frame was shown. The server does
// not wait for that before an application draws again (host_presenter.cpp has
// the clock), so something else has to keep the path from filling up: this. It
// bounds the bytes sent and not yet shown.
//
// The bound follows delay, not loss. The least time a frame has taken is the
// path with nothing queued on it; a frame that took more than that by longer
// than a refresh waited behind others, and the bytes then in flight over the
// time they took are what the path carries. The bound becomes what it carries
// in its empty time and one refresh, and creeps up again while it is what
// holds frames back.
//
// Pure: the caller has the clock (tests/test_pace.cpp has a simulated path).

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>

namespace i4::server {

class Pace {
public:
    using Time = std::chrono::steady_clock::time_point;
    using Span = std::chrono::steady_clock::duration;

    /// Before anything is known, and the least it becomes.
    static constexpr std::size_t kStart = 256u << 10, kLeast = 16u << 10;
    /// How long the least time a frame took is believed. (Routes change.)
    static constexpr std::chrono::seconds kBelieved{10};
    /// A frame not shown by now never will be.
    static constexpr std::chrono::seconds kForgotten{2};

    /// One refresh of the presenter's screen.
    void refresh(Span s) { refresh_ = s; }

    /// May another frame go? One always may when none is on its way.
    [[nodiscard]] bool open(Time now) {
        while (!flying_.empty() && now - flying_.front().at > kForgotten) land(0);
        if (flying_.empty() || in_flight_ < bound_) return true;
        limited_ = true;
        return false;
    }
    /// When open() may say yes though nothing is shown.
    [[nodiscard]] std::optional<Time> reopens() const {
        if (flying_.empty()) return std::nullopt;
        return flying_.front().at + kForgotten;
    }

    void sent(std::uint32_t node, std::uint32_t generation, std::size_t bytes, Time now);
    /// It was shown, and none of the node before it will be.
    void shown(std::uint32_t node, std::uint32_t generation, Time now);
    /// The presenter asked for the node again: something was lost.
    void lost(std::uint32_t node, Time now);

    [[nodiscard]] std::size_t in_flight() const { return in_flight_; }
    [[nodiscard]] std::size_t bound() const { return bound_; }

private:
    struct Flying {
        std::uint32_t node, generation;
        std::size_t bytes;
        std::size_t among;  // in flight once it was sent, itself included
        Time at;
    };
    void land(std::size_t i);
    void shrink(std::size_t to, Time now);

    Span refresh_ = std::chrono::microseconds{16667};
    std::deque<Flying> flying_;
    std::size_t in_flight_ = 0, bound_ = kStart;
    bool limited_ = false;  // the bound held a frame back since the last shown
    bool settled_ = false;  // it has been too much once
    /// The least a frame took: in this stretch of kBelieved, and the last.
    std::optional<Span> least_, before_;
    Time stretch_{};
    std::optional<Time> shrunk_;
};

}  // namespace i4::server
