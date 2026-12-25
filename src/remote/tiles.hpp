#pragma once
// src/remote/tiles.hpp — frames for a head across a network.
//
// Lossless and incremental: a frame is cut into tiles, and only the tiles
// that differ from what this head already has travel, zstd-compressed (see
// link::down::Encoded). Text stays exactly as sharp as on the machine that
// drew it; a keystroke in a terminal costs a few hundred bytes; an idle
// window costs nothing.
//
// Pure byte-in/byte-out (no fds, no platform headers), so it builds for a
// head on any OS and tests/test_tiles.cpp checks it exactly.

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "i4/link/protocol.hpp"

namespace i4::remote {

/// What the far side has for one window: its pixels, tight 32-bit BGRA.
/// The encoder keeps one per (head, window); the decoder is the canvas.
struct Canvas {
    std::int32_t width = 0, height = 0;
    std::vector<std::byte> pixels;
    /// The encoder's: a hash of each row of `pixels`, or empty when not
    /// known. Whoever writes `pixels` by another way than encode() clears it.
    std::vector<std::uint64_t> rows = {};
};

/// A rectangle of a frame: x, y, w, h in its pixels.
using Rect = std::array<std::int32_t, 4>;

/// Where a frame is in a client's shared memory.
struct Source {
    std::span<const std::byte> memory;
    std::int32_t width, height, offset, stride;
    bool alpha;
    /// Everything that differs from the frame the shadow holds lies in
    /// these (the client's damage, since that frame): no other row is even
    /// read, so a typed letter costs the rows of the letter. nullopt: not
    /// known, and the whole frame is read.
    std::optional<std::span<const Rect>> damage = std::nullopt;
};

/// The tiles of `src` that differ from `shadow`, encoded, with `shadow`
/// updated to match. A size change (or an empty shadow) is a keyframe,
/// whatever the damage.
/// A scroll is found and sent as Encoded.scroll (the shadow moved first).
/// nullopt: `src` does not fit its memory (a client lying about its pool).
[[nodiscard]] std::optional<link::down::Encoded> encode(Canvas& shadow, const Source& src, std::uint32_t tile = 64,
                                                        int level = 1);

/// A vertical scroll between two frames, from one hash per row: the shift
/// most changed rows agree on, and the longest run of rows it explains.
[[nodiscard]] std::optional<link::down::Move> find_move(const std::vector<std::uint64_t>& now,
                                                        const std::vector<std::uint64_t>& was, std::int32_t width);

/// Apply an update to `canvas` (sized width x height; a keyframe may resize
/// it). false: malformed (a tile out of range, sizes that do not add up),
/// and the canvas is left as it was. With `rgba`, the canvas holds straight
/// (un-premultiplied) R,G,B,A bytes, converted only for the tiles that
/// changed: what a renderer that takes RGBA uploads as it is.
[[nodiscard]] bool apply(Canvas& canvas, std::int32_t width, std::int32_t height, const link::down::Encoded& e,
                         bool rgba = false);

/// The tiles that `damage` (x, y, w, h rects) touches in a width x height
/// frame: as runs along each row of tiles (one rect per run, to read in one
/// go), the tile indices in Encoded order, and the area covered.
struct Runs {
    std::vector<std::array<int, 4>> rects;
    std::vector<std::uint32_t> tiles;
    std::uint64_t area = 0;
};
[[nodiscard]] Runs runs(std::int32_t width, std::int32_t height, const std::vector<std::array<std::int32_t, 4>>& damage,
                        std::uint32_t tile = 64);
/// An update of just those tiles, from the runs' pixels (32-bit ARGB words,
/// packed run after run, rows tight): no shadow, no diff, no full frame.
[[nodiscard]] std::optional<link::down::Encoded> pack(const Runs& r, std::span<const std::byte> pixels, bool alpha,
                                                      std::uint32_t tile = 64, int level = 1);

/// Like apply(), onto a straight-RGBA picture (width * height * 4 bytes),
/// returning the rectangles written: what a renderer must re-upload.
[[nodiscard]] bool apply_rgba(std::vector<std::uint8_t>& rgba, std::int32_t width, std::int32_t height,
                              const link::down::Encoded& e, std::vector<std::array<int, 4>>& written);

/// An update as i4_output_v1.frame carries it in the tiles encoding
/// (protocols/i4/README.md, "Frame encodings"): everything but `alpha` and
/// `keyframe`, which are the frame's own flags.
[[nodiscard]] std::vector<std::byte> to_bytes(const link::down::Encoded& e);
/// And back. nullopt: not those bytes (cut short, a tile size or a length
/// out of range). What is returned is as safe to apply() as any update.
[[nodiscard]] std::optional<link::down::Encoded> from_bytes(std::span<const std::byte> bytes, bool alpha, bool alone);

/// `raw` as one zstd frame (nullopt: zstd would not), and back: exactly
/// `size` bytes or nullopt.
[[nodiscard]] std::optional<std::string> squeeze(std::span<const std::byte> raw, int level = 1);
[[nodiscard]] std::optional<std::vector<std::byte>> unsqueeze(std::span<const std::byte> bytes, std::size_t size);

}  // namespace i4::remote
