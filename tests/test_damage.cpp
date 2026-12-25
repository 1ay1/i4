// tests/test_damage.cpp — what a head across a network has to be re-read.
#include "check.hpp"

#include <cstdint>
#include <random>

#include "remote/tiles.hpp"
#include "server/damage.hpp"

using namespace i4;
using server::DamageLog;

namespace {

using Rects = std::vector<remote::Rect>;

void note(DamageLog& log, std::uint64_t commit, const Rects& r) { log.note(commit, r); }

}  // namespace

TEST(a_head_gets_what_was_damaged_since_the_frame_it_holds) {
    DamageLog log;
    note(log, 1, {{0, 0, 10, 10}});
    note(log, 2, {{20, 0, 5, 5}});
    note(log, 3, {{0, 40, 8, 8}, {50, 50, 1, 1}});
    CHECK(log.since(2, 3) == (Rects{{0, 40, 8, 8}, {50, 50, 1, 1}}));
    // Up to date: nothing to read.
    CHECK(log.since(3, 3) == Rects{});
}

TEST(a_head_that_skipped_frames_gets_every_one_of_them) {
    // A slow link skips frames: the head holds commit 1 and is sent commit 4.
    DamageLog log;
    for (std::uint64_t c = 1; c <= 4; ++c) note(log, c, {{static_cast<std::int32_t>(c) * 10, 0, 4, 4}});
    CHECK(log.since(1, 4) == (Rects{{20, 0, 4, 4}, {30, 0, 4, 4}, {40, 0, 4, 4}}));
}

TEST(a_frame_still_on_its_way_is_not_counted) {
    // Commit 3 waits for its acquire point: the content is commit 2's.
    DamageLog log;
    note(log, 2, {{0, 0, 4, 4}});
    note(log, 3, {{100, 100, 4, 4}});
    CHECK(log.since(1, 2) == (Rects{{0, 0, 4, 4}}));
    CHECK(log.since(2, 3) == (Rects{{100, 100, 4, 4}}));
}

TEST(damage_sent_twice_for_one_frame_adds_up) {
    // Damage committed with no buffer belongs to the frame already noted.
    DamageLog log;
    note(log, 5, {{0, 0, 4, 4}});
    note(log, 5, {{8, 8, 4, 4}});
    CHECK(log.since(4, 5) == (Rects{{0, 0, 4, 4}, {8, 8, 4, 4}}));
}

TEST(an_empty_rectangle_is_nothing) {
    DamageLog log;
    note(log, 1, {{5, 5, 0, 10}, {5, 5, 10, 0}, {5, 5, -3, 4}});
    CHECK(log.by_commit.empty());
    CHECK(log.since(0, 1) == Rects{});
}

TEST(too_many_rectangles_become_one_around_them_all) {
    DamageLog log;
    Rects glyphs;
    for (std::int32_t i = 0; i < 100; ++i) glyphs.push_back({10 + i * 8, 20 + (i % 4) * 16, 8, 16});
    note(log, 1, glyphs);
    CHECK(log.since(0, 1) == (Rects{{10, 20, 800, 64}}));
    // "Everything from here": past the edge, and no overflow.
    glyphs.push_back({3, 7, INT32_MAX, INT32_MAX});
    note(log, 2, glyphs);
    CHECK(log.since(1, 2) == (Rects{{3, 7, INT32_MAX, INT32_MAX}}));
}

TEST(a_head_too_far_behind_has_the_whole_frame_read) {
    DamageLog log;
    const auto n = static_cast<std::uint64_t>(DamageLog::kCommits);
    for (std::uint64_t c = 1; c <= n + 10; ++c) note(log, c, {{0, 0, 1, 1}});
    CHECK_EQ(log.by_commit.size(), DamageLog::kCommits);
    CHECK_EQ(log.floor, std::uint64_t{10});
    CHECK(!log.since(9, n + 10));  // commit 10's damage is gone: no telling
    const auto kept = log.since(10, n + 10);
    CHECK(kept && kept->size() == DamageLog::kCommits);
}

TEST(after_a_detach_the_whole_frame_is_read) {
    DamageLog log;
    note(log, 1, {{0, 0, 4, 4}});
    note(log, 2, {{0, 0, 4, 4}});
    log.forget(3);  // commit 3 attached nothing
    note(log, 4, {{0, 0, 1, 1}});
    CHECK(!log.since(2, 4));
    CHECK(log.since(4, 4) == Rects{});
}

TEST(surface_damage_is_scaled_to_buffer_pixels) {
    CHECK(server::to_buffer({3, 5, 10, 20}, 1) == (remote::Rect{3, 5, 10, 20}));
    CHECK(server::to_buffer({3, 5, 10, 20}, 2) == (remote::Rect{6, 10, 20, 40}));
    CHECK(server::to_buffer({0, 0, INT32_MAX, INT32_MAX}, 2) == (remote::Rect{0, 0, INT32_MAX, INT32_MAX}));
    CHECK(server::to_buffer({-4, INT32_MIN, 8, 8}, 3) == (remote::Rect{-12, INT32_MIN, 24, 24}));
}

TEST(two_heads_at_different_frames_both_end_up_exact) {
    // One client, a head on a fast link (every frame) and one on a slow link
    // (every 7th, and once so late that the log has forgotten): each is sent
    // only the rows the log names, at a 2x buffer scale, and each ends with
    // the client's pixels.
    constexpr std::int32_t w = 256, h = 192, stride = w * 4;
    std::vector<std::byte> mem(static_cast<std::size_t>(stride * h));
    std::mt19937 r{7};
    for (auto& b : mem) b = static_cast<std::byte>(r());
    const auto src = [&] { return remote::Source{mem, w, h, 0, stride, true}; };

    DamageLog log;
    remote::Canvas fast, slow, slow_head;
    std::uint64_t fast_seen = 1, slow_seen = 1;
    (void)remote::encode(fast, src());
    CHECK(remote::apply(slow_head, w, h, *remote::encode(slow, src())));
    std::size_t whole = 0;
    for (std::uint64_t commit = 2; commit < 400; ++commit) {
        // The client paints a rectangle and says so in surface units.
        const auto x = static_cast<std::int32_t>(r() % 120), y = static_cast<std::int32_t>(r() % 90);
        const auto rw = static_cast<std::int32_t>(1 + r() % 8), rh = static_cast<std::int32_t>(1 + r() % 6);
        for (auto py = y * 2; py < (y + rh) * 2; ++py)
            for (auto px = x * 2; px < (x + rw) * 2; ++px)
                mem[static_cast<std::size_t>(py * stride + px * 4 + static_cast<std::int32_t>(r() % 4))] =
                    static_cast<std::byte>(r());
        const Rects said = {server::to_buffer({x, y, rw, rh}, 2)};
        log.note(commit, said);

        const auto send = [&](remote::Canvas& shadow, std::uint64_t& seen) {
            const auto damage = log.since(seen, commit);
            if (!damage) ++whole;
            auto s = src();
            if (damage) s.damage = *damage;
            seen = commit;
            return remote::encode(shadow, s);
        };
        CHECK(send(fast, fast_seen).has_value());
        // The slow head: every 7th frame, but for one long stall.
        if (commit % 7 == 0 && (commit < 100 || commit > 100 + DamageLog::kCommits + 7)) {
            const auto e = send(slow, slow_seen);
            CHECK(e && remote::apply(slow_head, w, h, *e));
        }
    }
    CHECK_EQ(whole, std::size_t{1});  // the stall, and only the stall
    const auto e = [&] {
        auto s = src();
        const auto damage = log.since(slow_seen, 399);
        if (damage) s.damage = *damage;
        return remote::encode(slow, s);
    }();
    CHECK(e && remote::apply(slow_head, w, h, *e));
    CHECK(fast.pixels == slow.pixels);
    CHECK(slow_head.pixels == slow.pixels);
    // And both are the client's pixels: a full read finds nothing to send.
    const auto again = remote::encode(fast, src());
    CHECK(again && again->tiles.empty());
}
