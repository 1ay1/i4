// src/app/conform_echo.cpp — i4-conform's app: one window, a frame per key.
//
// The smallest client that behaves like a terminal under a typist: it waits
// for a key, changes a little of its window, commits. It is a client of i4d
// through i4's own Wayland layer, with nothing else between: what the head
// measures is i4 and the link, not a toolkit.

#include <poll.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <span>

#include <i4/wl/affine.hpp>
#include <i4/wl/proto/wayland.hpp>
#include <i4/wl/proto/xdg_shell.hpp>
#include <i4/wl/registry.hpp>
#include <i4/wl/shm.hpp>

#include "conform.hpp"

namespace i4::conform {

namespace {
using namespace i4::wl;
using namespace i4::wl::proto;

struct Core {
    using wl_display = proto::wl_display;
    using wl_registry = proto::wl_registry;
};

[[noreturn]] void die(const char* why) {
    std::fprintf(stderr, "i4-conform: echo: %s\n", why);
    std::_Exit(3);
}
}  // namespace

void echo_client(std::chrono::microseconds draw) {
    Error err;
    auto conn = Connection::connect(err);
    if (!conn) die(err.what.c_str());
    Proxy<wl_display> display{conn.get(), 1};
    auto registry = Registry<Core>::discover(*conn, display);
    auto compositor = registry.bind<wl_compositor, 4>();
    auto shm = registry.bind<wl_shm, 1>();
    auto wm_base = registry.bind<xdg_wm_base, 1>();
    auto seat_proxy = registry.bind<wl_seat, 5>();
    if (!compositor || !shm || !wm_base || !seat_proxy) die("the session lacks wl_compositor, wl_shm, xdg_wm_base or wl_seat");

    auto base = own(*wm_base);
    base.on<xdg_wm_base::events::ping>([&](std::uint32_t serial) { base.send<xdg_wm_base::requests::pong>(serial); });

    auto surface = own(compositor->send<wl_compositor::requests::create_surface>());
    auto xdg = own(base.send<xdg_wm_base::requests::get_xdg_surface>(surface.proxy()));
    auto toplevel = own(xdg.send<xdg_surface::requests::get_toplevel>());
    toplevel.send<xdg_toplevel::requests::set_title>("i4-conform echo");
    toplevel.send<xdg_toplevel::requests::set_app_id>("i4-conform");

    // Two buffers, drawn in turn: the one a head may still be reading is
    // never the one being written.
    struct Frame {
        ShmPool mem;
        std::optional<Owned<wl_shm_pool, 1>> pool;
        std::optional<Owned<wl_buffer, 1>> buffer;
    };
    Frame frames[2];
    std::int32_t width = 0, height = 0, want_w = 640, want_h = 480;
    std::uint32_t colour = 0;
    int turn = 0;
    bool configured = false;

    auto paint = [&] {
        if (want_w != width || want_h != height) {
            width = want_w;
            height = want_h;
            for (auto& f : frames) {
                f.buffer.reset();
                f.pool.reset();
                f.mem = ShmPool::create(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4);
                if (!f.mem) die("no memory for a buffer");
                f.pool.emplace(own(shm->send<wl_shm::requests::create_pool>(f.mem.fd(), static_cast<std::int32_t>(f.mem.size()))));
                f.buffer.emplace(own(f.pool->send<wl_shm_pool::requests::create_buffer>(0, width, height, width * 4,
                                                                                       wl_shm::format::xrgb8888)));
                std::fill_n(f.mem.pixels(), static_cast<std::size_t>(width) * static_cast<std::size_t>(height), 0xff202020u);
            }
        }
        auto& f = frames[turn ^= 1];
        // One tile: what a typed letter changes. A colour never repeated, so
        // a head across a network is always sent something.
        colour = colour * 2654435761u + 0x9e3779b9u;
        const auto side = std::min({std::int32_t{64}, width, height});
        for (std::int32_t y = 0; y < side; ++y)
            std::fill_n(f.mem.pixels() + static_cast<std::size_t>(y) * static_cast<std::size_t>(width), side, 0xff000000u | colour);
        surface.send<wl_surface::requests::attach>(f.buffer->ref(), 0, 0);
        surface.send<wl_surface::requests::damage_buffer>(0, 0, side, side);
        surface.send<wl_surface::requests::commit>();
    };

    toplevel.on<xdg_toplevel::events::configure>([&](std::int32_t w, std::int32_t h, std::span<const std::byte>) {
        if (w > 0 && h > 0) {
            want_w = w;
            want_h = h;
        }
    });
    toplevel.on<xdg_toplevel::events::close>([] { std::_Exit(0); });
    xdg.on<xdg_surface::events::configure>([&](std::uint32_t serial) {
        xdg.send<xdg_surface::requests::ack_configure>(serial);
        configured = true;
        paint();
    });

    auto seat = own(*seat_proxy);
    auto keyboard = own(seat.send<wl_seat::requests::get_keyboard>());
    keyboard.on<wl_keyboard::events::keymap>([](wl_keyboard::keymap_format, BorrowedFd fd, std::uint32_t) {
        if (fd.get() >= 0) ::close(fd.get());
    });
    keyboard.on<wl_keyboard::events::key>(
        [&](std::uint32_t, std::uint32_t, std::uint32_t, wl_keyboard::key_state state) {
            if (state != wl_keyboard::key_state::pressed || !configured) return;
            if (draw.count() > 0) ::usleep(static_cast<useconds_t>(draw.count()));
            paint();
        });

    // The first commit, with no buffer: "configure me".
    surface.send<wl_surface::requests::commit>();
    conn->flush();
    for (;;) {
        pollfd p{conn->fd(), POLLIN, 0};
        if (::poll(&p, 1, -1) < 0) continue;
        if ((p.revents & (POLLHUP | POLLERR)) != 0 || conn->ready() < 0 || conn->error()) std::_Exit(0);
        conn->flush();
    }
}

}  // namespace i4::conform
