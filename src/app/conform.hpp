#pragma once
// src/app/conform.hpp — the pieces of i4-conform.
//
//   conform_echo.cpp   an app: answers each key press with one new frame
//   conform_net.cpp    a link that behaves like a network (delay, jitter, loss)
//   conform_head.cpp   a head with no screen: types, and times each answer
//   conform_control.cpp  a control peer: i4_control_v1, request by request
//   conform_peer.cpp   the head of --latency --peers: the same, over the four roles
//   conform_input.cpp  an input peer and an app: i4_input_v1, edge by edge
//   conform_presenter.cpp  a presenter and an app: i4_presenter_v1, pixel by pixel
//   conform_gpu.cpp    GPU buffers of known pixels, for that app
//   conform_manager.cpp  window managers, an app and a typist: i4_manager_v1
//   conform_wm.cpp     i4-wm itself, with an app and a typist
//   conform_app.hpp    the app of those two
//   conform_race.cpp   the same work asked of i4d and of a headless sway
//   conform.cpp        runs them against a real i4d and judges the numbers
//
// Each is one small translation unit with no jaal program and no mayag, so
// the tool builds in seconds and runs where there is no display.

#include <sys/types.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "../transport/channel.hpp"

namespace i4::transport {
class NetworkCarrier;
}

namespace i4::wl {
class Connection;
}

namespace i4::conform {

// -- the app -----------------------------------------------------------------

/// A Wayland client with one window. Every key press changes one 64x64 tile
/// (what a letter typed in a terminal changes) and commits it, `draw` after
/// the key arrived. Never returns: the caller kills the process.
[[noreturn]] void echo_client(std::chrono::microseconds draw);

// -- the network ---------------------------------------------------------------

/// One direction's behaviour is the same both ways. Times are one way.
struct Net {
    std::string name;
    double delay_ms = 0;   // every packet
    double jitter_ms = 0;  // plus uniform [0, jitter]
    double loss = 0;       // fraction of packets lost
    /// What the path itself costs a request and its answer: two delays, and
    /// the median / 99th percentile of two jitters. What a measurement shows
    /// above this is the software's.
    [[nodiscard]] double round_trip_p50() const { return 2 * delay_ms + jitter_ms; }
    [[nodiscard]] double round_trip_p99() const { return 2 * delay_ms + 1.859 * jitter_ms; }
};

/// A relay between a head and i4d's --remote port that treats bytes as `net`
/// says: TCP in order (a lost segment arrives two round trips late and
/// holds what follows it, as a retransmission does), datagrams each on their
/// own (lost, or late by delay + jitter, so they may overtake each other).
/// Listens on 127.0.0.1:port(), TCP and UDP; serves one head.
class Netsim {
public:
    Netsim(std::uint16_t target_port, Net net);
    ~Netsim();
    Netsim(const Netsim&) = delete;
    Netsim& operator=(const Netsim&) = delete;
    [[nodiscard]] bool ok() const { return port_ != 0; }
    [[nodiscard]] std::uint16_t port() const { return port_; }
    /// Datagrams relayed and dropped so far.
    [[nodiscard]] std::uint64_t datagrams() const { return datagrams_.load(); }
    [[nodiscard]] std::uint64_t dropped() const { return dropped_.load(); }

private:
    void run();
    Net net_;
    std::uint16_t target_ = 0, port_ = 0;
    int listener_ = -1, udp_head_ = -1, udp_server_ = -1;
    std::atomic<bool> stop_{false};
    std::atomic<std::uint64_t> datagrams_{0}, dropped_{0};
    std::thread thread_;
};

/// A TCP port on 127.0.0.1 nothing is listening on (its UDP twin too).
[[nodiscard]] std::uint16_t free_port();

// -- the head ------------------------------------------------------------------

struct Measured {
    /// Key sent to the first frame whose `input` reaches it, per key (ms).
    std::vector<double> ms;
    /// Keys no frame answered within the time allowed.
    int unanswered = 0;
    /// Frames whose `input` went backwards, or named input not yet sent.
    int incoherent = 0;
    /// Times the head had to ask for a window whole (a frame lost beyond repair).
    int refreshes = 0;
    /// Frames that came by datagram / on the link.
    int by_datagram = 0, by_link = 0;
    std::string error;  // why nothing could be measured
};

struct Typing {
    int keys = 200;
    int warm_up = 5;  // typed first, not counted
    std::chrono::milliseconds gap{6};          // between an answer and the next key (plus up to as much again)
    std::chrono::milliseconds patience{2000};  // for one answer
};

/// Attach to the session at `link` (a path, or tcp:HOST:PORT with `key`) as
/// a head, type, and time every answer.
[[nodiscard]] Measured measure(const std::string& link, const transport::Key* key, const Typing& typing);

// -- reaching the peers' socket ----------------------------------------------------

/// Where a session's peers connect.
struct Peers {
    std::string address;                  // i4-peers.<display>, or tcp:HOST:PORT
    const transport::Key* key = nullptr;  // with tcp:, the pairing key
    [[nodiscard]] bool across() const { return key != nullptr; }
};

/// The same typing, over i4_input_v1 and i4_presenter_v1.
[[nodiscard]] Measured measure(const Peers& peers, const Typing& typing);

/// A Wayland connection to it, on the socket or in lanes over the network
/// (protocols/i4/README.md, "Across a network"). null: said why. `link`: what
/// carries it, if it is one; it lives as long as the connection.
[[nodiscard]] std::unique_ptr<wl::Connection> dial(const Peers& peers, transport::NetworkCarrier** link = nullptr);

// -- the control peer ------------------------------------------------------------

/// Speak i4_control_v1 to the session whose applications connect to
/// `display` (its peers' socket is i4-peers.<display>), and check every
/// answer against protocols/i4/i4-control-v1.xml. The session's one
/// launchable application must be conform.cpp's. `watch` is an i4-watch to
/// run as the session's i4-msg (empty: not checked). 0: all as specified.
[[nodiscard]] int control(const std::string& display, const std::string& watch);

// -- the input peer --------------------------------------------------------------

/// Be an application on `display` and an input peer of its session at `peers`
/// (i4_input_v1), and check that what the peer types and points is what
/// the application is told, as protocols/i4/i4-input-v1.xml says. The
/// session must have no other window. 0: all as specified.
[[nodiscard]] int input(const std::string& display, const Peers& peers);

// -- the presenter ---------------------------------------------------------------

/// Be an application on `display` and a presenter (with an input device)
/// at `peers`: an output that takes raw frames, as
/// protocols/i4/i4-presenter-v1.xml says. The session must have no other
/// window and no head. 0: all as specified.
[[nodiscard]] int presenter(const std::string& display, const Peers& peers);

/// A dmabuf, as an application attaches one. Its files are closed with it.
struct GpuBuffer {
    std::int32_t width = 0, height = 0;
    std::uint32_t fourcc = 0;
    std::uint64_t modifier = 0;
    struct Plane {
        int fd;
        std::uint32_t offset, stride;
    };
    std::vector<Plane> planes;
    GpuBuffer() = default;
    GpuBuffer(const GpuBuffer&) = delete;
    GpuBuffer& operator=(const GpuBuffer&) = delete;
    ~GpuBuffer();
};

/// This machine's first GPU, to make buffers on.
class Gpu {
public:
    Gpu();
    ~Gpu();
    /// A new buffer of these pixels (0xAARRGGBB, row by row). Null: there is
    /// no GPU, or its driver exports no textures.
    [[nodiscard]] std::unique_ptr<GpuBuffer> buffer(std::int32_t width, std::int32_t height, std::span<const std::uint32_t> argb);

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

// -- the manager -----------------------------------------------------------------

/// Be an application on `display` and its session's window manager at `peers`
/// (i4_manager_v1), then lose the session to a second one, as
/// protocols/i4/i4-manager-v1.xml says. The session must have no other
/// window and no head. 0: all as specified.
[[nodiscard]] int manage(const std::string& display, const Peers& peers);

/// Be an application on `display` and somebody typing at `peers`, while
/// i4-wm manages. `start_wm` starts one, which runs until what it returns is
/// let go. The session (800x600, files in `dir`) must have no other window
/// and no head. 0: all as it should be.
[[nodiscard]] int run_wm(const std::string& display, const Peers& peers, const std::string& dir,
                         const std::function<std::shared_ptr<void>()>& start_wm);

// -- the race ----------------------------------------------------------------------

/// The same work, `times` over with `windows` windows open, asked of this i4d
/// (process `i4d`, heads at `link`) and of a headless sway started in `dir`,
/// in turns. Prints both. 0: i4d's median was the lower in all of it; with
/// no sway installed i4d runs alone.
[[nodiscard]] int race(const std::string& display, const Peers& peers, pid_t i4d, const std::string& link, const std::string& dir,
                       int times, int windows);

}  // namespace i4::conform
