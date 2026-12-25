// src/app/conform_presenter.cpp — i4-conform's presenter.
//
// The smallest head there is, as protocols/i4/i4-presenter-v1.xml says it:
// an output that takes raw frames, a map of nodes, `shown` for what it
// showed. Then the encodings a real head wants: tiles (what changed, and
// nothing else), hevc (a GPU buffer as lossless video) and buffer (the
// application's own memory, in place).
// Beside it, in the same process, an application whose every pixel is
// known: what the presenter is handed must be those pixels, where the
// window manager put them, and the application must be paced by `shown`
// and given its memory back by `released`.

#include <poll.h>
#include <unistd.h>

#include <array>
#include <cstdio>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <i4/wl/affine.hpp>
#include <i4/wl/proto/i4_input_v1.hpp>
#include <i4/wl/proto/i4_presenter_v1.hpp>
#include <i4/wl/proto/linux_dmabuf_v1.hpp>
#include <i4/wl/proto/wayland.hpp>
#include <i4/wl/proto/xdg_shell.hpp>
#include <i4/wl/registry.hpp>
#include <i4/wl/shm.hpp>

#include "../remote/tiles.hpp"
#include "../remote/video.hpp"
#include "../transport/carrier.hpp"
#include "conform.hpp"

namespace i4::conform {

namespace {
using namespace i4::wl;
using namespace i4::wl::proto;
using P = i4_presenter_v1;
using O = i4_output_v1;
using B = i4_buffer_v1;
using I = i4_input_v1;
using D = i4_input_device_v1;
using Clock = std::chrono::steady_clock;
using Rect = std::array<std::int32_t, 4>;

struct Core {
    using wl_display = proto::wl_display;
    using wl_registry = proto::wl_registry;
};

/// DRM's XRGB8888.
constexpr std::uint32_t kXr24 = 0x34325258;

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

/// Up to `size` bytes of `fd` from `at`, and `fd` closed.
std::string slurp(int fd, std::size_t size, off_t at = 0, bool close = true) {
    std::string bytes(size, '\0');
    std::size_t got = 0;
    while (fd >= 0 && got < bytes.size()) {
        const auto n = ::pread(fd, bytes.data() + got, bytes.size() - got, at + static_cast<off_t>(got));
        if (n <= 0) break;
        got += static_cast<std::size_t>(n);
    }
    if (close && fd >= 0) ::close(fd);
    bytes.resize(got);
    return bytes;
}

struct Frame {
    std::uint32_t node, generation, serial, input;
    std::int32_t width, height;
    std::uint32_t scale;
    O::encoding encoding;
    O::flags flags;
    /// The node's pixels once this frame is applied: B,G,R,A, rows tight.
    std::string bytes = {};
    /// The damage events that came before it.
    std::vector<Rect> damage = {};
    /// How many bytes travelled (raw, tiles); the tiles listed, and their side.
    std::size_t carried = 0;
    std::vector<std::uint32_t> tiles = {};
    std::uint32_t tile = 0;
    /// buffer: the i4_buffer_v1 it named.
    std::uint32_t buffer = 0;

    /// Exactly the pixels `want(x, y)`, B,G,R per pixel (the fourth byte of
    /// an opaque frame means nothing).
    template <class F>
    [[nodiscard]] bool shows(F want) const {
        if (width <= 0 || height <= 0 || bytes.size() != static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4)
            return false;
        for (std::int32_t y = 0; y < height; ++y)
            for (std::int32_t x = 0; x < width; ++x) {
                const auto* p = reinterpret_cast<const unsigned char*>(bytes.data()) +
                                (static_cast<std::size_t>(y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(x)) * 4;
                const std::uint32_t w = want(x, y);
                if (p[0] != (w & 0xff) || p[1] != ((w >> 8) & 0xff) || p[2] != ((w >> 16) & 0xff)) return false;
            }
        return true;
    }
    [[nodiscard]] bool is(std::uint32_t n) const {
        return shows([n](std::int32_t x, std::int32_t y) { return pixel(x, y, n); });
    }
};

struct Node {
    std::uint32_t parent = 0, window = 0;
    O::kind kind{};
    std::int32_t x = 0, y = 0, w = 0, h = 0, order = -1;
    std::optional<O::visibility> visibility;
    std::optional<std::uint32_t> border;
};

/// An i4_buffer_v1, as it was described.
struct Described {
    Owned<B, 1> object;
    bool shm = false, dmabuf = false, done = false;
    int gone = 0;
    int fd = -1;  // shm: the pool; dmabuf: plane 0
    std::int32_t offset = 0, width = 0, height = 0, stride = 0;
    B::shm_format format{};
    std::uint32_t fourcc = 0;
    std::uint64_t modifier = 0;
    std::vector<std::uint32_t> planes = {};  // the indices, as they came
};

/// Everything one i4_output_v1 was told.
struct Screen {
    Connection* conn = nullptr;
    std::vector<std::uint32_t> ids = {}, scenes = {}, removed = {};
    std::vector<std::size_t> tokens = {};
    std::map<std::uint32_t, Node> nodes = {};
    std::vector<Frame> frames = {};
    std::vector<Rect> damage = {};  // since the last frame
    std::map<std::uint32_t, remote::Canvas> canvases = {};
    std::map<std::uint32_t, std::unique_ptr<remote::Decoder>> decoders = {};
    std::map<std::uint32_t, std::unique_ptr<Described>> buffers = {};
    int described = 0;
};

/// Hear `output` into `s`, which must stay where it is.
void watch(Owned<O, 1>& output, Screen& s) {
    output.on<O::events::id>([&s](std::uint32_t id) { s.ids.push_back(id); });
    output.on<O::events::token>([&s](std::span<const std::byte> token) { s.tokens.push_back(token.size()); });
    output.on<O::events::node>([&s](std::uint32_t node, std::uint32_t parent, std::uint32_t window, O::kind kind) {
        s.nodes[node].parent = parent;
        s.nodes[node].window = window;
        s.nodes[node].kind = kind;
    });
    output.on<O::events::geometry>(
        [&s](std::uint32_t node, std::int32_t x, std::int32_t y, std::int32_t w, std::int32_t h, std::int32_t order) {
            auto& n = s.nodes[node];
            n.x = x, n.y = y, n.w = w, n.h = h, n.order = order;
        });
    output.on<O::events::visibility>([&s](std::uint32_t node, O::visibility v) { s.nodes[node].visibility = v; });
    output.on<O::events::border>([&s](std::uint32_t node, O::edges, std::uint32_t w, std::uint32_t) { s.nodes[node].border = w; });
    output.on<O::events::remove>([&s](std::uint32_t node) {
        s.removed.push_back(node);
        s.nodes.erase(node);
    });
    output.on<O::events::scene>([&s](std::uint32_t serial) { s.scenes.push_back(serial); });
    output.on<O::events::damage>([&s](std::uint32_t, std::int32_t x, std::int32_t y, std::int32_t w, std::int32_t h) {
        s.damage.push_back({x, y, w, h});
    });
    output.on<O::events::frame>([&s](std::uint32_t node, std::uint32_t generation, std::uint32_t serial, std::uint32_t input,
                                     std::int32_t w, std::int32_t h, std::uint32_t scale, O::encoding encoding, O::flags flags,
                                     BorrowedFd fd, std::uint32_t size) {
        auto bytes = slurp(fd.get(), size);
        Frame f{node, generation, serial, input, w, h, scale, encoding, flags};
        f.carried = bytes.size();
        f.damage = std::exchange(s.damage, {});
        if (encoding == O::encoding::tiles) {
            // What changed, onto what this screen holds of the node.
            const auto e = remote::from_bytes(std::as_bytes(std::span{bytes}), any(flags & O::flags::alpha), any(flags & O::flags::alone));
            auto& canvas = s.canvases[node];
            if (e && remote::apply(canvas, w, h, *e)) {
                f.tile = e->tile;
                f.tiles = e->tiles;
                f.bytes.assign(reinterpret_cast<const char*>(canvas.pixels.data()), canvas.pixels.size());
            }
        } else if (encoding == O::encoding::hevc) {
            // A whole picture, and what the next tiles go onto.
            auto& decoder = s.decoders[node];
            if (!decoder) decoder = std::make_unique<remote::Decoder>();
            if (auto p = decoder->decode({link::down::Codec::hevc, any(flags & O::flags::alone), std::move(bytes)}, w, h)) {
                for (std::size_t i = 0; i + 3 < p->rgba.size(); i += 4) std::swap(p->rgba[i], p->rgba[i + 2]);
                f.bytes.assign(reinterpret_cast<const char*>(p->rgba.data()), p->rgba.size());
                const auto px = std::as_bytes(std::span{f.bytes});
                s.canvases[node] = {w, h, {px.begin(), px.end()}};
            }
        } else if (any(flags & O::flags::zstd)) {
            const auto px = remote::unsqueeze(std::as_bytes(std::span{bytes}), static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4);
            if (px) f.bytes.assign(reinterpret_cast<const char*>(px->data()), px->size());
        } else {
            f.bytes = std::move(bytes);
        }
        s.frames.push_back(std::move(f));
    });
    output.on<O::events::buffer>([&s](Ref<B> made) {
        ++s.described;
        auto d = std::make_unique<Described>(Described{own(Proxy<B, 1>{s.conn, made.id})});
        auto* b = d.get();
        b->object.on<B::events::shm>(
            [b](BorrowedFd fd, std::int32_t offset, std::int32_t w, std::int32_t h, std::int32_t stride, B::shm_format format) {
                b->shm = true, b->fd = fd.get(), b->offset = offset, b->width = w, b->height = h, b->stride = stride, b->format = format;
            });
        b->object.on<B::events::dmabuf>([b](std::int32_t w, std::int32_t h, std::uint32_t fourcc, std::uint32_t hi, std::uint32_t lo) {
            b->dmabuf = true, b->width = w, b->height = h, b->fourcc = fourcc, b->modifier = (std::uint64_t{hi} << 32) | lo;
        });
        b->object.on<B::events::plane>([b](BorrowedFd fd, std::uint32_t index, std::uint32_t offset, std::uint32_t stride) {
            b->planes.push_back(index);
            if (index == 0)
                b->fd = fd.get(), b->offset = static_cast<std::int32_t>(offset), b->stride = static_cast<std::int32_t>(stride);
            else if (fd.get() >= 0)
                ::close(fd.get());
        });
        b->object.on<B::events::done>([b] { b->done = true; });
        b->object.on<B::events::gone>([b] { ++b->gone; });
        s.buffers[made.id] = std::move(d);
    });
    output.on<O::events::frame_buffer>([&s](std::uint32_t node, std::uint32_t generation, std::uint32_t serial, std::uint32_t input,
                                            std::uint32_t scale, O::flags flags, Ref<B> buffer) {
        Frame f{node, generation, serial, input, 0, 0, scale, O::encoding::buffer, flags};
        f.buffer = buffer.id;
        f.damage = std::exchange(s.damage, {});
        // The pixels are in the application's memory, now: read them there.
        if (const auto it = s.buffers.find(f.buffer); it != s.buffers.end() && it->second->done && it->second->fd >= 0) {
            const auto& b = *it->second;
            f.width = b.width, f.height = b.height;
            const auto row = static_cast<std::size_t>(b.width) * 4;
            for (std::int32_t y = 0; y < b.height; ++y)
                f.bytes += slurp(b.fd, row, static_cast<off_t>(b.offset) + static_cast<off_t>(y) * b.stride, false);
        }
        s.frames.push_back(std::move(f));
    });
}

/// A peer that breaks a rule of i4_output_v1 `how` must be disconnected with `code`.
template <class F>
bool refused(const Peers& peers, O::error code, F how) {
    auto conn = dial(peers);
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

int presenter(const std::string& display, const Peers& peers) {
    std::printf("i4-conform --presenter: i4_presenter_v1 on %s\n", peers.address.c_str());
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
        int released = 0;  // wl_buffer.release, counted
    };
    Buffer buffers[2];
    std::int32_t width = 0, height = 0, want_w = 640, want_h = 480;
    // What the window shows: picture `picture`, but for kPatch of it, which
    // is of picture `patched` when that is not 0.
    constexpr Rect kPatch{70, 10, 30, 12};
    std::uint32_t picture = 0, patched = 0;
    const auto shows = [&](std::int32_t x, std::int32_t y) {
        const bool in = x >= kPatch[0] && x < kPatch[0] + kPatch[2] && y >= kPatch[1] && y < kPatch[1] + kPatch[3];
        return pixel(x, y, in && patched != 0 ? patched : picture);
    };
    int turn = 0, callbacks = 0;
    std::vector<Owned<wl_callback, 1>> waiting;
    // Its buffer starts 16 pixels into the pool and its rows are 4 pixels
    // longer than they are wide: a frame copied without minding either
    // would not be these pixels.
    constexpr std::int32_t kLead = 16, kPad = 4;
    // Draw the next picture, or (patch) only kPatch of it, saying so.
    const auto paint = [&](bool paced, bool patch = false) {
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
                b.buffer->on<wl_buffer::events::release>([&b] { ++b.released; });
            }
        }
        auto& b = buffers[turn ^= 1];
        if (patch)
            patched = patched != 0 ? patched + 1 : picture + 1000;
        else
            ++picture, patched = 0;
        for (std::int32_t y = 0; y < height; ++y)
            for (std::int32_t x = 0; x < width; ++x)
                b.mem.pixels()[static_cast<std::size_t>(kLead) + static_cast<std::size_t>(y) * static_cast<std::size_t>(width + kPad) +
                               static_cast<std::size_t>(x)] = shows(x, y);
        if (paced) {
            waiting.push_back(own(surface.send<wl_surface::requests::frame>()));
            waiting.back().on<wl_callback::events::done>([&](std::uint32_t) { ++callbacks; });
        }
        surface.send<wl_surface::requests::attach>(b.buffer->ref(), 0, 0);
        if (patch)
            surface.send<wl_surface::requests::damage_buffer>(kPatch[0], kPatch[1], kPatch[2], kPatch[3]);
        else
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
    expect(refused(peers, O::error::no_raw,
                   [](auto& o) {
                       o.template send<O::requests::encoding>(O::encoding::tiles, O::chroma::none, 0u, 0u, 0u, 0u);
                       o.template send<O::requests::ready>();
                   }),
           "ready without the raw encoding is no_raw");
    expect(refused(peers, O::error::not_ready,
                   [](auto& o) {
                       o.template send<O::requests::encoding>(O::encoding::raw, O::chroma::none, 0u, 0u, 0u, 0u);
                       o.template send<O::requests::shown>(1u, 1u, 0u, 0u, 0u, 0u);
                   }),
           "a frame acknowledged before ready is not_ready");

    // -- the presenter ------------------------------------------------------------
    transport::NetworkCarrier* link = nullptr;
    auto peer = dial(peers, &link);
    if (!peer) return 2;
    auto peer_globals = Registry<Core>::discover(*peer, Proxy<wl_display>{peer.get(), 1});
    auto bound = peer_globals.bind<P, 1>();
    auto bound_input = peer_globals.bind<I, 1>();
    expect(bound.has_value() && bound_input.has_value(), "the peers' socket offers i4_presenter_v1");
    if (!bound || !bound_input) return 1;
    auto role = own(*bound);
    const auto both = {app.get(), peer.get()};
    const Rect all{0, 0, width, height};

    // -- a screen that takes only raw ---------------------------------------------
    Screen plain{peer.get()};
    auto output = own(role.send<P::requests::create_output>("conform", std::span<const std::byte>{}));
    watch(output, plain);
    auto& frames = plain.frames;
    output.send<O::requests::mode>(800, 600, 120u, 60000u);
    output.send<O::requests::encoding>(O::encoding::raw, O::chroma::none, 0u, 0u, 0u, 0u);
    output.send<O::requests::ready>();
    expect(until(both, [&] { return !plain.ids.empty() && !plain.tokens.empty() && !plain.scenes.empty() && !frames.empty(); }),
           "ready is answered with id, token, the scene and the window's frame");
    expect(plain.ids.size() == 1 && plain.ids[0] != 0 && plain.tokens.size() == 1 && plain.tokens[0] > 0,
           "the output has an id and a token to come back with");
    expect(plain.scenes == std::vector<std::uint32_t>{1}, "the first arrangement is serial 1");
    const std::uint32_t node = plain.nodes.empty() ? 0 : plain.nodes.begin()->first;
    const Node n = plain.nodes.empty() ? Node{} : plain.nodes.begin()->second;
    expect(plain.nodes.size() == 1 && node != 0 && n.parent == 0 && n.window != 0 && n.kind == O::kind::window,
           "the scene is one node: the window's surface, on the output");
    expect(n.w == width && n.h == height && n.order == 0 && n.x >= 0 && n.y >= 0 && n.visibility == O::visibility::shown &&
               n.border.has_value(),
           "it is where the window manager put it, the size the application was told, shown, with its border");
    const auto raw = [&](const Frame& f) {
        return f.node == node && f.encoding == O::encoding::raw && f.width == width && f.height == height && f.scale == 120 &&
               any(f.flags & O::flags::exact) && any(f.flags & O::flags::alone) && !any(f.flags & O::flags::alpha) &&
               any(f.flags & O::flags::zstd) == peers.across();
    };
    expect(frames.size() == 1 && raw(frames[0]) && frames[0].generation == 1 && frames[0].serial == 1 && frames[0].input == 0,
           "its frame is raw, whole, exact and opaque, generation 1, of arrangement 1");
    expect(!frames.empty() && frames[0].is(picture), "and is the application's pixels, every one");
    expect(!frames.empty() && frames[0].damage.empty(), "a first frame comes with no damage: it is all new");
    output.send<O::requests::shown>(node, 1u, 0u, 0u, 0u, 0u);

    // A key from this connection's own device: the frame that answers it
    // says so, and the application draws again only once it was shown.
    auto input_role = own(*bound_input);
    auto device = own(input_role.send<I::requests::get_device>(plain.ids.empty() ? 0u : plain.ids[0]));
    device.send<D::requests::key>(41u, 0u, 30u, D::state::pressed);
    device.send<D::requests::key>(42u, 0u, 30u, D::state::released);
    expect(until(both, [&] { return frames.size() >= 2; }), "a key is answered with a frame");
    expect(frames.size() == 2 && raw(frames[1]) && frames[1].generation == 2 && frames[1].is(picture) && picture == 2,
           "generation 2, the pixels drawn for the key");
    expect(frames.size() == 2 && frames[1].damage == std::vector<Rect>{all}, "after the damage the application said: here, all of it");
    // (The release, 42, may have been written to the application with the
    // press: the frame then says 42, and still answers 41.)
    expect(frames.size() == 2 && (frames[1].input == 41 || frames[1].input == 42),
           "which says how far into this connection's input the application had been sent");
    if (peers.across()) {
        expect(until(both, [&] { return callbacks == 1; }), "the application may draw again though the far screen has said nothing");
        output.send<O::requests::shown>(node, 2u, 0u, 0u, 0u, 0u);
    } else {
        expect(app->roundtrip() && callbacks == 0, "the application's frame callback waits for shown");
        output.send<O::requests::shown>(node, 2u, 0u, 0u, 0u, 0u);
        expect(until(both, [&] { return callbacks == 1; }), "and fires on it");
    }

    // A frame lost: asked for again, the same pixels under the next number.
    output.send<O::requests::refresh>(node, 0u);
    expect(until(both, [&] { return frames.size() >= 3; }) && frames[2].generation == 3 && raw(frames[2]) && frames[2].is(picture) &&
               frames[2].damage.empty(),
           "refresh sends the node's frame again, whole");

    // -- a screen that takes tiles ----------------------------------------------------
    {
        Screen tiled{peer.get()};
        auto out = own(role.send<P::requests::create_output>("conform-tiles", std::span<const std::byte>{}));
        watch(out, tiled);
        out.send<O::requests::mode>(800, 600, 120u, 60000u);
        out.send<O::requests::encoding>(O::encoding::tiles, O::chroma::none, 0u, 0u, 0u, 0u);
        out.send<O::requests::encoding>(O::encoding::raw, O::chroma::none, 0u, 0u, 0u, 0u);
        out.send<O::requests::ready>();
        const auto& tf = tiled.frames;
        const auto tiles = [&](const Frame& f) {
            return f.node == node && f.encoding == O::encoding::tiles && f.width == width && f.height == height && f.tile >= 8 &&
                   any(f.flags & O::flags::exact) && !any(f.flags & O::flags::alpha);
        };
        const auto every = [&](const Frame& f) {
            return f.tile != 0 && f.tiles.size() == static_cast<std::size_t>((width + static_cast<std::int32_t>(f.tile) - 1) /
                                                                             static_cast<std::int32_t>(f.tile)) *
                                                        static_cast<std::size_t>((height + static_cast<std::int32_t>(f.tile) - 1) /
                                                                                 static_cast<std::int32_t>(f.tile));
        };
        expect(until(both, [&] { return !tf.empty(); }) && tiles(tf[0]) && any(tf[0].flags & O::flags::alone) && every(tf[0]),
               "an output that asks for tiles first is sent tiles: the first frame alone, every tile");
        expect(!tf.empty() && tf[0].shows(shows), "which decode to the application's pixels, every one");

        // The application changes a few pixels and says which.
        const auto before = frames.size();
        paint(false, true);
        expect(until(both, [&] { return tf.size() >= 2 && frames.size() > before; }) && tiles(tf[1]) &&
                   !any(tf[1].flags & O::flags::alone) && tf[1].damage == std::vector<Rect>{kPatch},
               "a small change is a frame that needs the last one, after the application's damage");
        // (These pixels do not compress: what travels is about what the
        // tile holds, and a small part of what the whole frame was.)
        expect(tf.size() >= 2 && tf[1].tile != 0 &&
                   tf[1].tiles == std::vector<std::uint32_t>{static_cast<std::uint32_t>(kPatch[0]) / tf[1].tile} &&
                   tf[1].carried <= static_cast<std::size_t>(tf[1].tile) * tf[1].tile * 4 + 64 && tf[1].carried * 8 < tf[0].carried,
               "carrying the one tile that changed and nothing else");
        expect(tf.size() >= 2 && tf[1].shows(shows) && patched != 0, "onto the last frame, it is the application's pixels again");
        expect(frames.size() > before && raw(frames.back()) && frames.back().shows(shows) &&
                   frames.back().damage == std::vector<Rect>{kPatch},
               "the raw screen is sent every pixel, and the same damage");

        // Lost: the next stands alone again.
        out.send<O::requests::refresh>(node, 0u);
        expect(until(both, [&] { return tf.size() >= 3; }) && tiles(tf[2]) && any(tf[2].flags & O::flags::alone) && every(tf[2]) &&
                   tf[2].damage.empty() && tf[2].shows(shows),
               "refresh is answered with a frame that stands alone");
        if (link) {
            // A small change, and none of its datagrams arrive.
            const auto fine = link->by_datagram();
            paint(false, true);
            const auto t = tf.size();
            expect(until(both, [&] { return tf.size() > t && tf.back().shows(shows); }) && link->by_datagram() > fine,
                   "across a network a small change comes by datagram");
            (void)link->lost();
            const auto seen = tf.size();
            std::vector<remote::DatagramLane::Lost> lost;
            link->deafen(true);
            paint(false, true);
            const auto of_tiles = [&] {
                for (const auto& l : link->lost()) lost.push_back(l);
                return std::ranges::find(lost, remote::DatagramLane::Lost{out.id(), node}) != lost.end();
            };
            expect(until(both, of_tiles) && tf.size() == seen, "one whose every datagram is lost is known to be, and by which node");
            // The next builds on it, and arrives: it must not be drawn.
            link->deafen(false);
            paint(false, true);
            expect(app->roundtrip() && peer->roundtrip() && peer->roundtrip() && tf.size() == seen, "what builds on it is held back");
            expect(until(both, [&] { return frames.back().shows(shows); }), "and a screen of whole frames has gone on without it");
            out.send<O::requests::refresh>(node, 0u);
            expect(until(both, [&] { return tf.size() > seen; }) && any(tf.back().flags & O::flags::alone) && tf.back().shows(shows),
                   "until a refresh brings the application's pixels again");
        }

        // This end stops reading while the application draws on: more than a
        // link holds. What it then reads is not all of it, and ends with now.
        if (peers.across()) {
            constexpr std::size_t kDrawn = 24;
            const auto had_tiles = tf.size(), had_raw = frames.size();
            for (std::size_t i = 0; i < kDrawn; ++i) {
                paint(false, i % 4 == 3);
                if (!app->roundtrip()) break;
            }
            expect(until(both, [&] { return tf.size() > had_tiles && tf.back().shows(shows) && frames.back().shows(shows); }),
                   "a screen that fell behind catches up with the application's pixels");
            std::printf("        (%zu drawn; %zu came as tiles, %zu raw)\n", kDrawn, tf.size() - had_tiles, frames.size() - had_raw);
            expect(tf.size() - had_tiles < kDrawn && frames.size() - had_raw < kDrawn, "and is not sent every frame it missed");
        }
        out.send<O::requests::destroy>();
        (void)peer->roundtrip();
    }

    // -- an application on the GPU, and a screen that takes video ----------------
    if (Gpu gpu_app; const auto probe = gpu_app.buffer(64, 64, std::vector<std::uint32_t>(64 * 64, 0xff000000u))) {
        // This session has the GPU encoder (or the screens so far, which
        // sample nothing, would not have it offer linux-dmabuf).
        (void)app->roundtrip();
        auto again = Registry<Core>::discover(*app, Proxy<wl_display>{app.get(), 1});
        if (const auto dmabuf = again.bind<zwp_linux_dmabuf_v1, 3>()) {
            Screen film{peer.get()}, soft{peer.get()};
            const auto screen = [&](Screen& s, const char* name, std::uint32_t hardware) {
                auto out = own(role.send<P::requests::create_output>(name, std::span<const std::byte>{}));
                watch(out, s);
                out.send<O::requests::mode>(800, 600, 120u, 60000u);
                out.send<O::requests::encoding>(O::encoding::hevc, O::chroma::yuv444, 8u, 8192u, 8192u, hardware);
                out.send<O::requests::encoding>(O::encoding::tiles, O::chroma::none, 0u, 0u, 0u, 0u);
                out.send<O::requests::encoding>(O::encoding::raw, O::chroma::none, 0u, 0u, 0u, 0u);
                out.send<O::requests::ready>();
                return out;
            };
            auto out = screen(film, "conform-video", 1u);
            auto slow = screen(soft, "conform-software", 0u);
            const auto& vf = film.frames;
            const auto& sf = soft.frames;
            expect(until(both, [&] { return !vf.empty() && !sf.empty(); }) && vf[0].encoding == O::encoding::tiles && vf[0].shows(shows),
                   "a frame in the application's shared memory goes to a screen that prefers video as tiles");

            // Its buffers are as wide as the window, in the driver's layout.
            std::vector<std::unique_ptr<GpuBuffer>> memory;
            std::vector<Owned<wl_buffer, 1>> gpu_buffers;
            const auto show_gpu = [&](Rect damage) {
                std::vector<std::uint32_t> px(static_cast<std::size_t>(width) * static_cast<std::size_t>(height));
                for (std::int32_t y = 0; y < height; ++y)
                    for (std::int32_t x = 0; x < width; ++x)
                        px[static_cast<std::size_t>(y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(x)] = shows(x, y);
                auto made = gpu_app.buffer(width, height, px);
                if (!made) return false;
                using Params = zwp_linux_buffer_params_v1;
                auto params = own(dmabuf->send<zwp_linux_dmabuf_v1::requests::create_params>());
                for (std::uint32_t i = 0; i < made->planes.size(); ++i)
                    params.send<Params::requests::add>(BorrowedFd{made->planes[i].fd}, i, made->planes[i].offset, made->planes[i].stride,
                                                       static_cast<std::uint32_t>(made->modifier >> 32),
                                                       static_cast<std::uint32_t>(made->modifier));
                gpu_buffers.push_back(
                    own(params.send<Params::requests::create_immed>(width, height, made->fourcc, static_cast<Params::flags>(0))));
                memory.push_back(std::move(made));
                surface.send<wl_surface::requests::attach>(gpu_buffers.back().ref(), 0, 0);
                surface.send<wl_surface::requests::damage_buffer>(damage[0], damage[1], damage[2], damage[3]);
                surface.send<wl_surface::requests::commit>();
                params.send<Params::requests::destroy>();
                return true;
            };
            const auto next = [&](Rect damage) {
                const auto v = vf.size(), s = sf.size(), r = frames.size();
                return show_gpu(damage) && until(both, [&] { return vf.size() > v && sf.size() > s && frames.size() > r; });
            };
            const auto is = [&](const Frame& f, O::encoding e, bool alone, bool alpha = false) {
                return f.node == node && f.encoding == e && f.width == width && f.height == height && any(f.flags & O::flags::exact) &&
                       any(f.flags & O::flags::alone) == alone && any(f.flags & O::flags::alpha) == alpha;
            };

            // The layout has an alpha byte; the application says it means nothing.
            auto region = own(compositor->send<wl_compositor::requests::create_region>());
            region.send<wl_region::requests::add>(0, 0, width, height);
            surface.send<wl_surface::requests::set_opaque_region>(region.ref());
            ++picture, patched = 0;
            expect(next(all) && is(vf.back(), O::encoding::hevc, true), "an opaque window's GPU buffer is sent as video, alone");
            expect(vf.back().shows(shows), "which decodes to the application's pixels, every one");
            std::printf("        (%zu bytes, of %zu)\n", vf.back().carried, vf.back().bytes.size());
            expect(raw(frames.back()) && frames.back().shows(shows), "a screen that takes only raw is sent the same pixels, read off the GPU");
            expect(is(sf.back(), O::encoding::tiles, true) && sf.back().shows(shows),
                   "and one that decodes video in software is sent them as tiles");

            patched = picture + 1000;
            expect(next(kPatch) && is(vf.back(), O::encoding::tiles, false) && vf.back().damage == std::vector<Rect>{kPatch} &&
                       vf.back().tiles.size() == 1 && vf.back().shows(shows),
                   "a small change is one tile, onto the picture the video left");
            expect(is(sf.back(), O::encoding::tiles, false) && sf.back().tiles.size() == 1 && sf.back().shows(shows),
                   "on the other screen too");
            ++picture, patched = 0;
            expect(next(all) && is(vf.back(), O::encoding::hevc, false) && vf.back().shows(shows),
                   "a new picture is video again, from the last video frame, and exact");
            const auto v = vf.size();
            out.send<O::requests::refresh>(node, 0u);
            expect(until(both, [&] { return vf.size() > v; }) && is(vf.back(), O::encoding::hevc, true) && vf.back().shows(shows),
                   "refresh is answered with video that stands alone");

            // The whole window may be seen through again: video has no alpha.
            surface.send<wl_surface::requests::set_opaque_region>(Ref<wl_region>{});
            ++picture;
            expect(next(all) && is(vf.back(), O::encoding::tiles, true, true) && vf.back().shows(shows),
                   "a window that may be seen through is sent as tiles, with its alpha");

            // Back to shared memory, for the screens that follow.
            paint(false);
            expect(until(both, [&] { return vf.back().shows(shows) && frames.back().shows(shows); }) &&
                       is(vf.back(), O::encoding::tiles, true),
                   "an application that leaves the GPU is sent as tiles, which stand alone");
            out.send<O::requests::destroy>();
            slow.send<O::requests::destroy>();
            (void)peer->roundtrip();
        } else {
            std::printf("  skip  video: this session has no GPU encoder\n");
        }
    } else {
        std::printf("  skip  video: no GPU here that can export a texture\n");
    }

    // -- a screen that takes the application's memory in place -------------------
    Screen placed{peer.get()};
    auto direct = own(role.send<P::requests::create_output>("conform-buffer", std::span<const std::byte>{}));
    watch(direct, placed);
    direct.send<O::requests::mode>(800, 600, 120u, 60000u);
    direct.send<O::requests::encoding>(O::encoding::buffer, O::chroma::none, 0u, 0u, 0u, 0u);
    direct.send<O::requests::encoding>(O::encoding::raw, O::chroma::none, 0u, 0u, 0u, 0u);
    direct.send<O::requests::format>(kXr24, 0u, 0u);
    direct.send<O::requests::ready>();
    const auto& pf = placed.frames;
    // What the application's last buffer is made of: kept to the end.
    ShmPool gpu;
    std::optional<Owned<wl_buffer, 1>> gpu_buffer;
    if (peers.across()) {
        expect(until(both, [&] { return !pf.empty(); }) && raw(pf[0]) && pf[0].shows(shows) && placed.described == 0,
               "memory is not shared across a network: an output that asks for buffers is sent the next encoding it named");
    } else {
    const auto described = [&](const Frame& f) -> const Described* {
        const auto it = placed.buffers.find(f.buffer);
        return it == placed.buffers.end() ? nullptr : it->second.get();
    };
    const auto in_place = [&](const Frame& f) {
        return f.node == node && f.encoding == O::encoding::buffer && f.buffer != 0 && f.scale == 120 && any(f.flags & O::flags::exact) &&
               any(f.flags & O::flags::alone) && !any(f.flags & O::flags::alpha);
    };
    expect(until(both, [&] { return !pf.empty(); }) && in_place(pf[0]) && placed.described == 1,
           "an output that asks for buffers first is sent the window's frame in a buffer, described once");
    {
        const auto* d = pf.empty() ? nullptr : described(pf[0]);
        expect(d && d->shm && !d->dmabuf && d->done && d->offset == kLead * 4 && d->width == width && d->height == height &&
                   d->stride == (width + kPad) * 4 && d->format == B::shm_format::xrgb8888,
               "as the application made it: its pool, where the pixels start in it, and its stride");
        expect(!pf.empty() && pf[0].shows(shows), "and the pixels there are the application's, every one");
    }
    // The application draws into its other buffer. The first stays the
    // output's to read until the output says otherwise.
    const int first = turn;
    const int had = buffers[first].released;
    paint(false);
    expect(until(both, [&] { return pf.size() >= 2; }) && in_place(pf[1]) && placed.described == 2 && pf[1].buffer != pf[0].buffer &&
               pf[1].shows(shows),
           "the application's other buffer is described too, and holds the next picture");
    expect(app->roundtrip() && buffers[first].released == had, "the application is not given back a buffer this output still reads");
    if (!pf.empty()) direct.send<O::requests::released>(node, pf[0].generation);
    expect(until(both, [&] { return buffers[first].released == had + 1; }), "and is, once the output has released that frame");
    paint(false);
    expect(until(both, [&] { return pf.size() >= 3; }) && in_place(pf[2]) && placed.described == 2 && pf[2].buffer == pf[0].buffer &&
               pf[2].shows(shows),
           "a buffer used again is named, not described again, and holds the new picture");

    // With the raw screen gone, every screen left samples GPU buffers:
    // applications are offered the layout it named. (The session never
    // reads such a buffer, so memory that only claims to be one will do.)
    output.send<O::requests::destroy>();
    std::optional<Proxy<zwp_linux_dmabuf_v1, 3>> dmabuf;
    for (const auto by = Clock::now() + std::chrono::seconds(5); !dmabuf && Clock::now() < by;) {
        if (!peer->roundtrip()) break;
        auto again = Registry<Core>::discover(*app, Proxy<wl_display>{app.get(), 1});
        if (auto found = again.bind<zwp_linux_dmabuf_v1, 3>()) dmabuf = *found;
        else ::poll(nullptr, 0, 5);
    }
    expect(dmabuf.has_value(), "with only that screen left, applications are offered linux-dmabuf");
    gpu = ShmPool::create(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4);
    if (dmabuf && gpu) {
        ++picture, patched = 0;
        for (std::int32_t y = 0; y < height; ++y)
            for (std::int32_t x = 0; x < width; ++x)
                gpu.pixels()[static_cast<std::size_t>(y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(x)] = shows(x, y);
        using Params = zwp_linux_buffer_params_v1;
        auto params = own(dmabuf->send<zwp_linux_dmabuf_v1::requests::create_params>());
        params.send<Params::requests::add>(gpu.fd(), 0u, 0u, static_cast<std::uint32_t>(width) * 4u, 0u, 0u);
        gpu_buffer.emplace(own(params.send<Params::requests::create_immed>(width, height, kXr24, static_cast<Params::flags>(0))));
        surface.send<wl_surface::requests::attach>(gpu_buffer->ref(), 0, 0);
        surface.send<wl_surface::requests::damage_buffer>(0, 0, width, height);
        surface.send<wl_surface::requests::commit>();
        expect(until(both, [&] { return pf.size() >= 4; }) && in_place(pf[3]) && placed.described == 3,
               "a GPU buffer goes in place too, described once");
        const auto* d = pf.size() >= 4 ? described(pf[3]) : nullptr;
        expect(d && d->dmabuf && !d->shm && d->done && d->width == width && d->height == height && d->fourcc == kXr24 &&
                   d->modifier == 0 && d->planes == std::vector<std::uint32_t>{0} && d->offset == 0 && d->stride == width * 4,
               "by its layout and its planes");
        expect(pf.size() >= 4 && pf[3].shows(shows), "and what its plane holds is the application's pixels");
    }
    // The application throws its first two buffers away.
    for (auto& b : buffers)
        if (b.buffer) b.buffer->send<wl_buffer::requests::destroy>();
    const auto gone = [&] {
        int count = 0;
        for (const auto& [id, d] : placed.buffers) count += d->shm ? d->gone : 0;
        return count;
    };
    const auto* last = pf.size() >= 4 ? described(pf[3]) : nullptr;
    expect(until(both, [&] { return gone() >= 2; }) && gone() == 2 && (!last || last->gone == 0),
           "a buffer the application destroys is gone from the screen that was shown it");

    // The screen changes size: a mode, and ready again.
    direct.send<O::requests::mode>(640, 480, 120u, 60000u);
    direct.send<O::requests::ready>();
    expect(until(both, [&] { return placed.nodes[node].w == 636 && placed.nodes[node].h == 476; }) && placed.scenes.size() == 2,
           "a later mode resizes the session's output, and the window on it, as arrangement 2");
    }

    // -- a screen far away: it says shown 100 ms after a frame came -----------------
    if (peers.across()) {
        using namespace std::chrono_literals;
        Screen far{peer.get()};
        auto out = own(role.send<P::requests::create_output>("conform-far", std::span<const std::byte>{}));
        watch(out, far);
        out.send<O::requests::mode>(800, 600, 120u, 60000u);
        out.send<O::requests::encoding>(O::encoding::tiles, O::chroma::none, 0u, 0u, 0u, 0u);
        out.send<O::requests::encoding>(O::encoding::raw, O::chroma::none, 0u, 0u, 0u, 0u);
        out.send<O::requests::ready>();
        const auto& ff = far.frames;
        expect(until(both, [&] { return !ff.empty(); }), "a screen far away has the window's frame");
        std::vector<std::pair<Clock::time_point, std::uint32_t>> due;
        std::size_t heard = 0, said = 0;
        // The application draws whenever it may. How many frames came.
        const auto animate = [&](std::chrono::milliseconds time, bool patch, bool says) {
            const auto before = ff.size();
            const auto end = Clock::now() + time;
            auto drawn = callbacks;
            paint(true, patch);
            (void)until(both, [&] {
                const auto now = Clock::now();
                for (; heard < ff.size(); ++heard) due.emplace_back(now + 100ms, ff[heard].generation);
                for (; says && said < due.size() && due[said].first <= now; ++said)
                    out.send<O::requests::shown>(node, due[said].second, 0u, 0u, 0u, 0u);
                peer->flush();
                if (callbacks != drawn) {
                    drawn = callbacks;
                    paint(true, patch);
                    app->flush();
                }
                return now >= end;
            });
            return ff.size() - before;
        };
        const auto frames_a_second = animate(1000ms, true, true);
        std::printf("        %zu frames in a second, 100 ms from shown\n", frames_a_second);
        expect(frames_a_second >= 40 && frames_a_second <= 63, "it is sent a frame a refresh, not one a round trip");
        const auto unheard = animate(600ms, false, false);
        std::printf("        %zu whole pictures in 600 ms, none said to be shown\n", unheard);
        expect(unheard >= 1 && unheard <= 6, "one that says nothing is not sent frame after frame");
        (void)animate(600ms, true, true);
        expect(until(both, [&] { return ff.back().shows(shows); }), "and once it does, it has the newest");
        out.send<O::requests::destroy>();
        (void)peer->roundtrip();
    }

    // The window goes: so does its node, as the next arrangement.
    const auto shown = placed.scenes.size();
    toplevel.send<xdg_toplevel::requests::destroy>();
    xdg.send<xdg_surface::requests::destroy>();
    surface.send<wl_surface::requests::destroy>();
    expect(until(both, [&] { return !placed.removed.empty() && placed.scenes.size() > shown; }), "a closed window's node is removed");
    expect(placed.removed == std::vector<std::uint32_t>{node} && placed.scenes.size() == shown + 1 &&
               placed.scenes.back() == shown + 1 && placed.nodes.empty(),
           "once, as the next arrangement");
    for (const auto& [id, d] : placed.buffers)
        if (d->fd >= 0) ::close(d->fd);

    std::printf("i4-conform --presenter: %s\n", failures == 0 ? "as the protocol says" : "NOT as the protocol says");
    return failures == 0 ? 0 : 1;
}

}  // namespace i4::conform
