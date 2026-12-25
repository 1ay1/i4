// src/app/conform_presenter.cpp — i4-conform's presenter.
//
// The smallest head there is, as protocols/i4/i4-presenter-v1.xml says it:
// an output that takes raw frames, a map of nodes, `shown` for what it
// showed. Beside it, in the same process, an application whose every pixel
// is known: what the presenter is handed must be those pixels, where the
// window manager put them, and the application must be paced by `shown`.

#include <poll.h>
#include <unistd.h>

#include <cstdio>
#include <map>
#include <string>
#include <vector>

#include <i4/wl/affine.hpp>
#include <i4/wl/proto/i4_input_v1.hpp>
#include <i4/wl/proto/i4_presenter_v1.hpp>
#include <i4/wl/proto/wayland.hpp>
#include <i4/wl/proto/xdg_shell.hpp>
#include <i4/wl/registry.hpp>
#include <i4/wl/shm.hpp>

#include "conform.hpp"

namespace i4::conform {

namespace {
using namespace i4::wl;
using namespace i4::wl::proto;
using P = i4_presenter_v1;
using O = i4_output_v1;
using I = i4_input_v1;
using D = i4_input_device_v1;
using Clock = std::chrono::steady_clock;

struct Core {
    using wl_display = proto::wl_display;
    using wl_registry = proto::wl_registry;
};

int failures = 0;

void expect(bool ok, const char* what) {
    std::printf("  %s  %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++failures;
}

/// Dispatch every live connection until `done()`, for at most 5 s.
template <class F>
bool until(std::initializer_list<Connection*> conns, F done) {
    const auto by = Clock::now() + std::chrono::seconds(5);
    for (auto* c : conns) c->flush();
    while (!done()) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(by - Clock::now()).count();
        if (left <= 0) return false;
        std::vector<pollfd> fds;
        std::vector<Connection*> live;
        for (auto* c : conns)
            if (!c->error()) {
                fds.push_back({c->fd(), POLLIN, 0});
                live.push_back(c);
            }
        if (fds.empty()) return done();
        if (::poll(fds.data(), fds.size(), static_cast<int>(std::min<long long>(left, 100))) <= 0) continue;
        for (std::size_t i = 0; i < fds.size(); ++i)
            if (fds[i].revents != 0 && live[i]->ready() >= 0 && !live[i]->error()) live[i]->flush();
    }
    return true;
}

/// What the application draws: every pixel different from its neighbours
/// and from the same pixel of any other picture `n`.
constexpr std::uint32_t pixel(std::int32_t x, std::int32_t y, std::uint32_t n) {
    return 0xff000000u | ((static_cast<std::uint32_t>(x) * 7u + static_cast<std::uint32_t>(y) * 131u + n * 65537u) & 0xffffffu);
}

struct Frame {
    std::uint32_t node, generation, serial, input;
    std::int32_t width, height;
    std::uint32_t scale;
    O::encoding encoding;
    O::flags flags;
    std::string bytes;
    /// Exactly picture `n`, B,G,R per pixel (the fourth byte of an opaque
    /// frame means nothing).
    [[nodiscard]] bool is(std::uint32_t n) const {
        if (width <= 0 || height <= 0 || bytes.size() != static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4)
            return false;
        for (std::int32_t y = 0; y < height; ++y)
            for (std::int32_t x = 0; x < width; ++x) {
                const auto* p = reinterpret_cast<const unsigned char*>(bytes.data()) +
                                (static_cast<std::size_t>(y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(x)) * 4;
                const auto want = pixel(x, y, n);
                if (p[0] != (want & 0xff) || p[1] != ((want >> 8) & 0xff) || p[2] != ((want >> 16) & 0xff)) return false;
            }
        return true;
    }
};

/// A peer that breaks a rule of i4_output_v1 `how` must be disconnected with `code`.
template <class F>
bool refused(const std::string& peers, O::error code, F how) {
    Error err;
    auto conn = Connection::connect(err, peers.c_str());
    if (!conn) return false;
    auto globals = Registry<Core>::discover(*conn, Proxy<wl_display>{conn.get(), 1});
    auto bound = globals.bind<P, 1>();
    if (!bound) return false;
    auto role = own(*bound);
    auto output = own(role.send<P::requests::create_output>("rude", std::span<const std::byte>{}));
    how(output);
    return until({conn.get()}, [&] { return static_cast<bool>(conn->error()); }) && conn->protocol_error() &&
           conn->protocol_error().code == static_cast<std::uint32_t>(code);
}

}  // namespace

int presenter(const std::string& display) {
    const std::string peers = "i4-peers." + display;
    std::printf("i4-conform --presenter: i4_presenter_v1 on %s\n", peers.c_str());
    failures = 0;

    // -- the application: a window of known pixels, redrawn on every key ------
    Error err;
    auto app = Connection::connect(err, display.c_str());
    if (!app) {
        std::fprintf(stderr, "i4-conform: %s: %s\n", display.c_str(), err.what.c_str());
        return 2;
    }
    auto globals = Registry<Core>::discover(*app, Proxy<wl_display>{app.get(), 1});
    auto compositor = globals.bind<wl_compositor, 4>();
    auto shm = globals.bind<wl_shm, 1>();
    auto wm_base = globals.bind<xdg_wm_base, 1>();
    auto seat_proxy = globals.bind<wl_seat, 5>();
    if (!compositor || !shm || !wm_base || !seat_proxy) {
        std::fprintf(stderr, "i4-conform: the session lacks wl_compositor, wl_shm, xdg_wm_base or wl_seat\n");
        return 2;
    }
    auto base = own(*wm_base);
    base.on<xdg_wm_base::events::ping>([&](std::uint32_t serial) { base.send<xdg_wm_base::requests::pong>(serial); });
    auto surface = own(compositor->send<wl_compositor::requests::create_surface>());
    auto xdg = own(base.send<xdg_wm_base::requests::get_xdg_surface>(surface.proxy()));
    auto toplevel = own(xdg.send<xdg_surface::requests::get_toplevel>());
    toplevel.send<xdg_toplevel::requests::set_app_id>("i4-conform");

    struct Buffer {
        ShmPool mem;
        std::optional<Owned<wl_shm_pool, 1>> pool;
        std::optional<Owned<wl_buffer, 1>> buffer;
    };
    Buffer buffers[2];
    std::int32_t width = 0, height = 0, want_w = 640, want_h = 480;
    std::uint32_t picture = 0;  // the one last drawn
    int turn = 0, callbacks = 0;
    std::vector<Owned<wl_callback, 1>> waiting;
    // Its buffer starts 16 pixels into the pool and its rows are 4 pixels
    // longer than they are wide: a frame copied without minding either
    // would not be these pixels.
    constexpr std::int32_t kLead = 16, kPad = 4;
    const auto paint = [&](bool paced) {
        if (want_w != width || want_h != height) {
            width = want_w;
            height = want_h;
            for (auto& b : buffers) {
                b.buffer.reset();
                b.pool.reset();
                b.mem = ShmPool::create((static_cast<std::size_t>(width + kPad) * static_cast<std::size_t>(height) + kLead) * 4);
                if (!b.mem) return;
                std::fill_n(b.mem.pixels(), b.mem.size() / 4, 0xffffffffu);
                b.pool.emplace(own(shm->send<wl_shm::requests::create_pool>(b.mem.fd(), static_cast<std::int32_t>(b.mem.size()))));
                b.buffer.emplace(own(b.pool->send<wl_shm_pool::requests::create_buffer>(kLead * 4, width, height, (width + kPad) * 4,
                                                                                       wl_shm::format::xrgb8888)));
            }
        }
        auto& b = buffers[turn ^= 1];
        ++picture;
        for (std::int32_t y = 0; y < height; ++y)
            for (std::int32_t x = 0; x < width; ++x)
                b.mem.pixels()[static_cast<std::size_t>(kLead) + static_cast<std::size_t>(y) * static_cast<std::size_t>(width + kPad) +
                               static_cast<std::size_t>(x)] = pixel(x, y, picture);
        if (paced) {
            waiting.push_back(own(surface.send<wl_surface::requests::frame>()));
            waiting.back().on<wl_callback::events::done>([&](std::uint32_t) { ++callbacks; });
        }
        surface.send<wl_surface::requests::attach>(b.buffer->ref(), 0, 0);
        surface.send<wl_surface::requests::damage_buffer>(0, 0, width, height);
        surface.send<wl_surface::requests::commit>();
    };
    toplevel.on<xdg_toplevel::events::configure>([&](std::int32_t w, std::int32_t h, std::span<const std::byte>) {
        if (w > 0 && h > 0) want_w = w, want_h = h;
    });
    xdg.on<xdg_surface::events::configure>([&](std::uint32_t serial) {
        xdg.send<xdg_surface::requests::ack_configure>(serial);
        if (picture == 0 || want_w != width || want_h != height) paint(false);
    });
    auto seat = own(*seat_proxy);
    auto keyboard = own(seat.send<wl_seat::requests::get_keyboard>());
    keyboard.on<wl_keyboard::events::keymap>([](wl_keyboard::keymap_format, BorrowedFd fd, std::uint32_t) {
        if (fd.get() >= 0) ::close(fd.get());
    });
    keyboard.on<wl_keyboard::events::key>([&](std::uint32_t, std::uint32_t, std::uint32_t, wl_keyboard::key_state state) {
        if (state == wl_keyboard::key_state::pressed) paint(true);
    });
    surface.send<wl_surface::requests::commit>();  // "configure me"
    if (!until({app.get()}, [&] { return picture >= 1; }) || !app->roundtrip()) {
        std::fprintf(stderr, "i4-conform: the application was never configured\n");
        return 2;
    }

    // -- what an output may not do ------------------------------------------------
    expect(refused(peers, O::error::no_raw, [](auto& o) { o.template send<O::requests::ready>(); }),
           "ready without the raw encoding is no_raw");
    expect(refused(peers, O::error::not_ready,
                   [](auto& o) {
                       o.template send<O::requests::encoding>(O::encoding::raw, O::chroma::none, 0u, 0u, 0u, 0u);
                       o.template send<O::requests::shown>(1u, 1u, 0u, 0u, 0u, 0u);
                   }),
           "a frame acknowledged before ready is not_ready");

    // -- the presenter ------------------------------------------------------------
    auto peer = Connection::connect(err, peers.c_str());
    if (!peer) {
        std::fprintf(stderr, "i4-conform: %s: %s\n", peers.c_str(), err.what.c_str());
        return 2;
    }
    auto peer_globals = Registry<Core>::discover(*peer, Proxy<wl_display>{peer.get(), 1});
    auto bound = peer_globals.bind<P, 1>();
    auto bound_input = peer_globals.bind<I, 1>();
    expect(bound.has_value() && bound_input.has_value(), "the peers' socket offers i4_presenter_v1");
    if (!bound || !bound_input) return 1;
    auto role = own(*bound);
    auto output = own(role.send<P::requests::create_output>("conform", std::span<const std::byte>{}));

    struct Node {
        std::uint32_t parent = 0, window = 0;
        O::kind kind{};
        std::int32_t x = 0, y = 0, w = 0, h = 0, order = -1;
        std::optional<O::visibility> visibility;
        std::optional<std::uint32_t> border;
    };
    std::vector<std::uint32_t> ids, scenes, removed;
    std::vector<std::size_t> tokens;
    std::map<std::uint32_t, Node> nodes;
    std::vector<Frame> frames;
    output.on<O::events::id>([&](std::uint32_t id) { ids.push_back(id); });
    output.on<O::events::token>([&](std::span<const std::byte> token) { tokens.push_back(token.size()); });
    output.on<O::events::node>([&](std::uint32_t node, std::uint32_t parent, std::uint32_t window, O::kind kind) {
        nodes[node].parent = parent;
        nodes[node].window = window;
        nodes[node].kind = kind;
    });
    output.on<O::events::geometry>(
        [&](std::uint32_t node, std::int32_t x, std::int32_t y, std::int32_t w, std::int32_t h, std::int32_t order) {
            auto& n = nodes[node];
            n.x = x, n.y = y, n.w = w, n.h = h, n.order = order;
        });
    output.on<O::events::visibility>([&](std::uint32_t node, O::visibility v) { nodes[node].visibility = v; });
    output.on<O::events::border>([&](std::uint32_t node, O::edges, std::uint32_t w, std::uint32_t) { nodes[node].border = w; });
    output.on<O::events::remove>([&](std::uint32_t node) {
        removed.push_back(node);
        nodes.erase(node);
    });
    output.on<O::events::scene>([&](std::uint32_t serial) { scenes.push_back(serial); });
    output.on<O::events::frame>([&](std::uint32_t node, std::uint32_t generation, std::uint32_t serial, std::uint32_t input,
                                    std::int32_t w, std::int32_t h, std::uint32_t scale, O::encoding encoding, O::flags flags,
                                    BorrowedFd fd, std::uint32_t size) {
        std::string bytes(size, '\0');
        std::size_t got = 0;
        while (fd.get() >= 0 && got < bytes.size()) {
            const auto n = ::pread(fd.get(), bytes.data() + got, bytes.size() - got, static_cast<off_t>(got));
            if (n <= 0) break;
            got += static_cast<std::size_t>(n);
        }
        if (fd.get() >= 0) ::close(fd.get());
        bytes.resize(got);
        frames.push_back({node, generation, serial, input, w, h, scale, encoding, flags, std::move(bytes)});
    });
    const auto both = {app.get(), peer.get()};

    output.send<O::requests::mode>(800, 600, 120u, 60000u);
    output.send<O::requests::encoding>(O::encoding::raw, O::chroma::none, 0u, 0u, 0u, 0u);
    output.send<O::requests::ready>();
    expect(until(both, [&] { return !ids.empty() && !tokens.empty() && !scenes.empty() && !frames.empty(); }),
           "ready is answered with id, token, the scene and the window's frame");
    expect(ids.size() == 1 && ids[0] != 0 && tokens.size() == 1 && tokens[0] > 0, "the output has an id and a token to come back with");
    expect(scenes == std::vector<std::uint32_t>{1}, "the first arrangement is serial 1");
    const std::uint32_t node = nodes.empty() ? 0 : nodes.begin()->first;
    const Node n = nodes.empty() ? Node{} : nodes.begin()->second;
    expect(nodes.size() == 1 && node != 0 && n.parent == 0 && n.window != 0 && n.kind == O::kind::window,
           "the scene is one node: the window's surface, on the output");
    expect(n.w == width && n.h == height && n.order == 0 && n.x >= 0 && n.y >= 0 && n.visibility == O::visibility::shown &&
               n.border.has_value(),
           "it is where the window manager put it, the size the application was told, shown, with its border");
    const auto raw = [&](const Frame& f) {
        return f.node == node && f.encoding == O::encoding::raw && f.width == width && f.height == height && f.scale == 120 &&
               any(f.flags & O::flags::exact) && any(f.flags & O::flags::alone) && !any(f.flags & O::flags::alpha);
    };
    expect(frames.size() == 1 && raw(frames[0]) && frames[0].generation == 1 && frames[0].serial == 1 && frames[0].input == 0,
           "its frame is raw, whole, exact and opaque, generation 1, of arrangement 1");
    expect(!frames.empty() && frames[0].is(picture), "and is the application's pixels, every one");
    output.send<O::requests::shown>(node, 1u, 0u, 0u, 0u, 0u);

    // A key from this connection's own device: the frame that answers it
    // says so, and the application draws again only once it was shown.
    auto input_role = own(*bound_input);
    auto device = own(input_role.send<I::requests::get_device>(ids.empty() ? 0u : ids[0]));
    device.send<D::requests::key>(41u, 0u, 30u, D::state::pressed);
    device.send<D::requests::key>(42u, 0u, 30u, D::state::released);
    expect(until(both, [&] { return frames.size() >= 2; }), "a key is answered with a frame");
    expect(frames.size() == 2 && raw(frames[1]) && frames[1].generation == 2 && frames[1].is(picture) && picture == 2,
           "generation 2, the pixels drawn for the key");
    // (The release, 42, may have been written to the application with the
    // press: the frame then says 42, and still answers 41.)
    expect(frames.size() == 2 && (frames[1].input == 41 || frames[1].input == 42),
           "which says how far into this connection's input the application had been sent");
    expect(app->roundtrip() && callbacks == 0, "the application's frame callback waits for shown");
    output.send<O::requests::shown>(node, 2u, 0u, 0u, 0u, 0u);
    expect(until(both, [&] { return callbacks == 1; }), "and fires on it");

    // A frame lost: asked for again, the same pixels under the next number.
    output.send<O::requests::refresh>(node, 0u);
    expect(until(both, [&] { return frames.size() >= 3; }) && frames[2].generation == 3 && raw(frames[2]) && frames[2].is(picture),
           "refresh sends the node's frame again, whole");

    // The window goes: so does its node, as the next arrangement.
    toplevel.send<xdg_toplevel::requests::destroy>();
    xdg.send<xdg_surface::requests::destroy>();
    surface.send<wl_surface::requests::destroy>();
    expect(until(both, [&] { return !removed.empty() && scenes.size() >= 2; }), "a closed window's node is removed");
    expect(removed == std::vector<std::uint32_t>{node} && scenes == std::vector<std::uint32_t>{1, 2} && nodes.empty(),
           "once, as arrangement 2");

    std::printf("i4-conform --presenter: %s\n", failures == 0 ? "as the protocol says" : "NOT as the protocol says");
    return failures == 0 ? 0 : 1;
}

}  // namespace i4::conform
