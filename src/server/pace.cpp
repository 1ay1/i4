// src/server/pace.cpp — the bound, and what moves it.
#include "pace.hpp"

#include <algorithm>
#include <utility>

namespace i4::server {

void Pace::land(std::size_t i) {
    const auto it = flying_.begin() + static_cast<std::ptrdiff_t>(i);
    in_flight_ -= it->bytes;
    flying_.erase(it);
}

void Pace::sent(std::uint32_t node, std::uint32_t generation, std::size_t bytes, Time now) {
    in_flight_ += bytes;
    flying_.push_back({node, generation, bytes, in_flight_, now});
}

/// At most once in the time a frame takes: what was sent before the last time
/// says nothing about the bound since. And to no less than half, for one slow
/// frame may be the radio's doing.
void Pace::shrink(std::size_t to, Time now) {
    settled_ = true;
    if (to >= bound_) return;
    bound_ = std::max({kLeast, bound_ / 2, to});
    shrunk_ = now;
}

void Pace::shown(std::uint32_t node, std::uint32_t generation, Time now) {
    std::size_t landed = 0;
    std::optional<Flying> it;
    for (std::size_t i = 0; i < flying_.size();) {
        const auto& f = flying_[i];
        if (f.node != node || f.generation > generation) {
            ++i;
            continue;
        }
        landed += f.bytes;
        if (f.generation == generation) it = f;
        land(i);
    }
    if (!it) return;

    const Span took = std::max<Span>(now - it->at, std::chrono::microseconds{1});
    if (now - stretch_ > kBelieved) {
        before_ = std::exchange(least_, std::nullopt);
        stretch_ = now;
    }
    least_ = std::min(least_.value_or(took), took);
    const Span empty = std::min(*least_, before_.value_or(*least_));

    const bool limited = std::exchange(limited_, false);
    if (took > empty + refresh_) {
        if (shrunk_ && it->at < *shrunk_) return;
        const double carries = static_cast<double>(it->among) / std::chrono::duration<double>(took).count();
        shrink(static_cast<std::size_t>(carries * std::chrono::duration<double>(empty + refresh_).count()), now);
    } else if (limited) {
        bound_ += settled_ ? landed / 8 : landed;
    }
}

void Pace::lost(std::uint32_t node, Time now) {
    bool any = false, fresh = false;
    for (std::size_t i = 0; i < flying_.size();) {
        if (flying_[i].node != node) {
            ++i;
            continue;
        }
        any = true;
        fresh = fresh || !shrunk_ || flying_[i].at >= *shrunk_;
        land(i);
    }
    if (any && fresh) shrink(bound_ / 4 * 3, now);
}

}  // namespace i4::server
