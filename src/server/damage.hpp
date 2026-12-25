#pragma once
// src/server/damage.hpp — what a client said changed, by commit.
//
// A head across a network holds some commit's frame. To send it the newest
// one, the encoder has to read only the rows the client damaged in between:
// every commit since, not just the last, because a slow link skips frames.
// Only the last few commits are remembered; a head further behind than that
// has the whole frame read, which is always right.

#include <algorithm>
#include <cstdint>
#include <deque>
#include <limits>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "../remote/tiles.hpp"

namespace i4::server {

/// wl_surface.damage is in surface units; the encoder reads buffer pixels
/// (in 64 bits: clients say INT32_MAX for "everything").
[[nodiscard]] inline remote::Rect to_buffer(const remote::Rect& surface, std::int32_t scale) {
    const auto px = [scale](std::int32_t v) {
        return static_cast<std::int32_t>(std::clamp<std::int64_t>(std::int64_t{v} * scale,
                                                                 std::numeric_limits<std::int32_t>::min(),
                                                                 std::numeric_limits<std::int32_t>::max()));
    };
    return {px(surface[0]), px(surface[1]), px(surface[2]), px(surface[3])};
}

struct DamageLog {
    static constexpr std::size_t kRects = 32;    // per commit, before they become one
    static constexpr std::size_t kCommits = 64;  // remembered

    /// Rectangles (x, y, w, h) in buffer pixels, with the commit whose frame
    /// they are part of. Oldest first.
    struct Entry {
        std::uint64_t commit;
        std::vector<remote::Rect> rects;
    };
    std::deque<Entry> by_commit;
    /// The newest commit forgotten.
    std::uint64_t floor = 0;

    /// `rects` are part of commit `commit`'s frame.
    void note(std::uint64_t commit, std::span<const remote::Rect> rects) {
        const auto something = [](const remote::Rect& r) { return r[2] > 0 && r[3] > 0; };
        if (std::ranges::none_of(rects, something)) return;
        auto& at = entry(commit);
        for (const auto& r : rects)
            if (something(r)) at.push_back(r);
        if (at.size() > kRects) {
            // A client listing every glyph: one rectangle around them all
            // (the encoder reads whole rows anyway).
            static constexpr std::int64_t lo = std::numeric_limits<std::int32_t>::min();
            static constexpr std::int64_t hi = std::numeric_limits<std::int32_t>::max();
            std::int64_t x0 = hi, y0 = hi, x1 = lo, y1 = lo;
            for (const auto& r : at) {
                x0 = std::min<std::int64_t>(x0, r[0]), y0 = std::min<std::int64_t>(y0, r[1]);
                x1 = std::max(x1, std::int64_t{r[0]} + r[2]), y1 = std::max(y1, std::int64_t{r[1]} + r[3]);
            }
            const auto len = [](std::int64_t n) { return static_cast<std::int32_t>(std::min(n, hi)); };
            at = {{static_cast<std::int32_t>(x0), static_cast<std::int32_t>(y0), len(x1 - x0), len(y1 - y0)}};
        }
    }

    /// What changed after commit `seen`, up to and including commit `upto`.
    /// nullopt: too long ago to say.
    [[nodiscard]] std::optional<std::vector<remote::Rect>> since(std::uint64_t seen, std::uint64_t upto) const {
        if (seen < floor) return std::nullopt;
        std::vector<remote::Rect> out;
        for (auto it = std::ranges::upper_bound(by_commit, seen, {}, &Entry::commit); it != by_commit.end() && it->commit <= upto;
             ++it)
            out.insert(out.end(), it->rects.begin(), it->rects.end());
        return out;
    }

    /// Nothing before commit `commit` is comparable with what comes after
    /// (the surface was detached): every head has the whole next frame read.
    void forget(std::uint64_t commit) {
        by_commit.clear();
        floor = commit;
    }

private:
    /// Where `commit`'s rectangles go. Nearly always it is the newest commit
    /// yet, and the oldest one's memory is used again for it.
    std::vector<remote::Rect>& entry(std::uint64_t commit) {
        if (!by_commit.empty() && by_commit.back().commit >= commit) {
            const auto it = std::ranges::lower_bound(by_commit, commit, {}, &Entry::commit);
            if (it->commit == commit) return it->rects;
            // Older than others here. The log may hold one more until the
            // next commit; none is forgotten for one that old.
            return by_commit.insert(it, Entry{commit, {}})->rects;
        }
        std::vector<remote::Rect> rects;
        while (by_commit.size() >= kCommits) {
            floor = by_commit.front().commit;
            rects = std::move(by_commit.front().rects);
            by_commit.pop_front();
        }
        rects.clear();
        return by_commit.emplace_back(Entry{commit, std::move(rects)}).rects;
    }
};

}  // namespace i4::server
