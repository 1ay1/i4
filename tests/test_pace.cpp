// tests/test_pace.cpp — the bound on what is in flight, over a simulated path.
#include "check.hpp"

#include <algorithm>
#include <deque>
#include <vector>

#include "server/pace.hpp"

using namespace i4;
using namespace std::chrono_literals;
using server::Pace;
using Span = Pace::Span;

namespace {

constexpr Span kRefresh = 16667us;

/// An application that draws a frame of `bytes` at every refresh, sent over a
/// path of `rate` bytes a second and `way` each way. What cannot go is
/// skipped for the next, as the server does.
struct Path {
    double rate;
    Span way;
    Pace pace{};
    Pace::Time now{std::chrono::hours{1}};
    Pace::Time idle = now;  // when the bottleneck has sent all it was given
    struct Shown {
        Pace::Time at;
        std::uint32_t generation;
    };
    std::deque<Shown> coming{};
    std::uint32_t generation = 0;

    struct Seen {
        std::size_t frames = 0, bytes = 0;
        std::vector<Span> late{};  // how long each sent frame queued
        [[nodiscard]] Span typical() {
            std::ranges::sort(late);
            return late.empty() ? Span{} : late[late.size() / 2];
        }
        [[nodiscard]] Span worst() { return late.empty() ? Span{} : std::ranges::max(late); }
    };
    Seen run(Span time, std::size_t bytes) {
        Seen seen;
        for (const auto end = now + time; now < end; now += kRefresh) {
            // Between two refreshes: what was skipped goes when there is room.
            bool owed = true;
            const auto next = now + kRefresh;
            auto t = now;
            for (;;) {
                if (owed && pace.open(t)) {
                    const auto starts = std::max(idle, t);
                    seen.late.push_back(starts - t);
                    idle = starts + std::chrono::duration_cast<Span>(std::chrono::duration<double>(static_cast<double>(bytes) / rate));
                    pace.sent(1, ++generation, bytes, t);
                    coming.push_back({idle + 2 * way, generation});
                    seen.bytes += bytes;
                    ++seen.frames;
                    owed = false;
                }
                if (coming.empty() || coming.front().at >= next) break;
                t = coming.front().at;
                pace.shown(1, coming.front().generation, t);
                coming.pop_front();
            }
        }
        return seen;
    }
};

std::size_t share(const Path::Seen& s, double rate, double seconds) {
    return static_cast<std::size_t>(100.0 * static_cast<double>(s.bytes) / (rate * seconds));
}

}  // namespace

TEST(a_path_with_room_carries_every_frame) {
    // 40 ms there and back: a frame a round trip would be 25 a second.
    Path p{.rate = 12e6, .way = 20ms};
    (void)p.run(1s, 20'000);
    const auto seen = p.run(5s, 20'000);
    CHECK(seen.frames >= 299);
}

TEST(a_path_without_it_is_used_and_not_filled) {
    for (const double rate : {1e6, 2.5e6, 10e6})
        for (const Span way : {2ms, 20ms, 60ms}) {
            Path p{.rate = rate, .way = way};
            (void)p.run(3s, 60'000);
            auto seen = p.run(10s, 60'000);
            const auto used = share(seen, rate, 10);
            const auto wait = seen.typical(), worst = seen.worst();
            const Span one = std::chrono::duration_cast<Span>(std::chrono::duration<double>(60'000 / rate));
            // A frame waits for no more than about one other.
            if (used < (rate < 10e6 ? 70u : 30u) || wait > kRefresh + one || worst > 3 * (kRefresh + one))
                std::fprintf(stderr, "rate %.0f way %lld ms: used %zu%%, waits %.1f ms, at worst %.1f ms, bound %zu\n", rate,
                             static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(way).count()), used,
                             std::chrono::duration<double, std::milli>(wait).count(),
                             std::chrono::duration<double, std::milli>(worst).count(), p.pace.bound());
            CHECK(used >= (rate < 10e6 ? 70u : 30u));
            CHECK(wait <= kRefresh + one);
            CHECK(worst <= 3 * (kRefresh + one));
        }
}

TEST(a_path_that_narrows_is_felt_and_one_that_widens_found) {
    Path p{.rate = 10e6, .way = 10ms};
    (void)p.run(3s, 40'000);
    p.rate = 1e6;
    (void)p.run(2s, 40'000);
    auto narrow = p.run(5s, 40'000);
    CHECK(narrow.typical() <= 2 * (kRefresh + Span{40ms}));
    CHECK(share(narrow, 1e6, 5) >= 70);
    p.rate = 10e6;
    (void)p.run(5s, 40'000);
    const auto wide = p.run(5s, 40'000);
    CHECK(wide.frames >= 290);
}

TEST(small_frames_are_never_held) {
    // Typing over a slow path: 600 bytes at a time.
    Path p{.rate = 1e6, .way = 40ms};
    auto seen = p.run(10s, 600);
    CHECK(seen.frames >= 600);
    CHECK(seen.worst() <= kRefresh);
}

TEST(a_presenter_that_says_nothing_is_still_sent_frames) {
    Pace p;
    const Pace::Time t{std::chrono::hours{1}};
    p.sent(1, 1, Pace::kStart, t);
    CHECK(!p.open(t + 100ms));
    CHECK(p.reopens() == t + Pace::kForgotten);
    CHECK(p.open(t + Pace::kForgotten + 1ms));
}

TEST(what_was_lost_is_not_in_flight) {
    Pace p;
    const Pace::Time t{std::chrono::hours{1}};
    p.sent(1, 1, 1000, t);
    p.sent(2, 1, 500, t);
    p.lost(1, t + 1ms);
    CHECK(p.in_flight() == 500);
    CHECK(p.bound() < Pace::kStart);
    // A frame shown stands for those of its node before it.
    p.sent(2, 2, 500, t + 2ms);
    p.shown(2, 2, t + 3ms);
    CHECK(p.in_flight() == 0);
}
