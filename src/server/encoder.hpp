#pragma once
// src/server/encoder.hpp — client GPU buffers to video, on the GPU.
//
// For heads across a network. A client's dmabuf (any modifier this GPU can
// sample, NVIDIA's tiled ones included) is imported into GL, a shader splits
// it into G, B, R planes, CUDA hands those to NVENC, and out comes HEVC
// 4:4:4 RGB, LOSSLESS, one access unit per frame (no reordering, no
// lookahead). The pixels never leave video memory: no CPU copy on this
// side, and the head decodes in hardware on its side.
//
// One Stream per (head, window): a new head, a resize, or a decoder that
// lost its place gets a keyframe; everything else is a delta (a cursor
// blink in a terminal is a few hundred bytes).
//
// Everything it needs (EGL, GLES, CUDA, FFmpeg: a hundred libraries) is in a
// module of its own, i4-encoder.so beside i4d (encoder.cpp), which is opened
// only for a session a head can reach over a network. On a machine without
// NVENC, available() is false and remote heads get tiles.

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "i4/link/protocol.hpp"

namespace i4::server {

struct DmabufFrame {
    std::uint64_t buffer;  // stable per client buffer: its GL import is cached
    std::int32_t width, height;
    std::uint32_t fourcc;
    std::uint64_t modifier;
    struct Plane {
        int fd;
        std::uint32_t offset, stride;
    };
    std::vector<Plane> planes;
};

class Encoder {
public:
    /// Opening it is most of a second and 200 MB of driver, so a session no
    /// head can reach over a network passes false: never available.
    explicit Encoder(bool wanted);
    Encoder(const Encoder&) = delete;
    Encoder& operator=(const Encoder&) = delete;

    [[nodiscard]] bool available() const { return gpu_ && gpu_->available(); }
    /// The client buffer layouts this GPU can import (for linux-dmabuf).
    [[nodiscard]] std::vector<link::up::Format> formats() const;

    /// What the encoder keeps for one (head, window).
    struct Stream {
        virtual ~Stream() = default;
    };
    using StreamPtr = std::unique_ptr<Stream>;
    /// A new stream (its first frame is a keyframe).
    [[nodiscard]] StreamPtr stream();
    /// One frame of `s`; nullopt if it could not be imported or encoded.
    [[nodiscard]] std::optional<link::down::Video> encode(Stream& s, const DmabufFrame& f, bool keyframe = false);
    /// What changed in `f` since `s` last saw a frame, found on the GPU: a
    /// 64-bit hash per 64 px row segment, compared on the CPU with the last
    /// frame's. Also finds a scrolled region (a terminal printing, a page
    /// scrolling): rows that are an earlier frame's rows moved by dy.
    struct Scroll {
        std::int32_t x, y, w, h, dy;  // rows y..y+h of cols x..x+w now hold what was at row + dy
    };
    struct Changes {
        /// One byte per 64 px tile, row-major: changed (after `scroll`).
        std::vector<std::uint8_t> tiles;
        std::optional<Scroll> scroll;
        /// No earlier frame of this size: every tile is set (a keyframe).
        bool fresh = false;
    };
    /// Also stages `f` so read() of the same frame does not copy it again.
    /// nullopt: could not import.
    [[nodiscard]] std::optional<Changes> changes(Stream& s, const DmabufFrame& f);
    /// The client destroyed this buffer: drop its import.
    void forget(std::uint64_t buffer);
    /// The head lost a frame of this stream: the next frame is a keyframe
    /// (on the same encoder session: no ~35 ms re-open).
    void refresh(Stream& s);
    /// Read just these rectangles (x, y, w, h) of the frame back from the
    /// GPU, as 32-bit little-endian ARGB words (B,G,R,A bytes), packed rect
    /// after rect. For small damage: a few KB across PCIe, no encode, no
    /// decode, lossless. nullopt: could not import or read.
    [[nodiscard]] std::optional<std::vector<std::byte>> read(const DmabufFrame& f,
                                                            const std::vector<std::array<int, 4>>& rects);

    /// The same, as the module does it. Only called while available().
    struct Gpu {
        virtual ~Gpu() = default;
        [[nodiscard]] virtual bool available() const = 0;
        [[nodiscard]] virtual const std::string& why() const = 0;
        [[nodiscard]] virtual std::vector<link::up::Format> formats() const = 0;
        [[nodiscard]] virtual StreamPtr stream() = 0;
        [[nodiscard]] virtual std::optional<link::down::Video> encode(Stream& s, const DmabufFrame& f, bool keyframe) = 0;
        [[nodiscard]] virtual std::optional<Changes> changes(Stream& s, const DmabufFrame& f) = 0;
        virtual void forget(std::uint64_t buffer) = 0;
        virtual void refresh(Stream& s) = 0;
        [[nodiscard]] virtual std::optional<std::vector<std::byte>> read(const DmabufFrame& f,
                                                                         const std::vector<std::array<int, 4>>& rects) = 0;
    };

private:
    std::unique_ptr<Gpu> gpu_;
};

}  // namespace i4::server

/// What i4-encoder.so exports.
extern "C" i4::server::Encoder::Gpu* i4_encoder();
