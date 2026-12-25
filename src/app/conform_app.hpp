#pragma once
// src/app/conform_app.hpp — an application for i4-conform's peers to act on,
// and the loop that runs it beside them.

#include <poll.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <i4/wl/affine.hpp>
#include <i4/wl/proto/wayland.hpp>
#include <i4/wl/proto/xdg_shell.hpp>
#include <i4/wl/registry.hpp>
#include <i4/wl/shm.hpp>

namespace i4::conform {

struct Core {
    using wl_display = wl::proto::wl_display;
    using wl_registry = wl::proto::wl_registry;
};

/// Dispatch every connection until `done()`, for at most 5 s.
template <class F>
bool until(const std::vector<wl::Connection*>& conns, F done) {
    using Clock = std::chrono::steady_clock;
    const auto by = Clock::now() + std::chrono::seconds(5);
    for (auto* c : conns) c->flush();
    while (!done()) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(by - Clock::now()).count();
        if (left <= 0) return false;
        std::vector<pollfd> fds;
        std::vector<wl::Connection*> live;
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

inline std::string str(std::span<const std::byte> b) { return {reinterpret_cast<const char*>(b.data()), b.size()}; }
inline std::span<const std::byte> bytes(std::string_view s) { return std::as_bytes(std::span{s}); }

/// A window of the application, drawing what it is configured to. Let go, it
/// is destroyed: role first (the members' order), as the protocol wants it.
struct Window {
    using wl_shm = wl::proto::wl_shm;
    using wl_shm_pool = wl::proto::wl_shm_pool;
    using wl_surface = wl::proto::wl_surface;
    using xdg_toplevel = wl::proto::xdg_toplevel;

    wl::Unique<wl_surface, 4> surface;
    wl::Unique<wl::proto::xdg_surface, 1> xdg;
    wl::Unique<xdg_toplevel, 1> toplevel;
    wl::Proxy<wl_shm, 1> shm;
    wl::ShmPool mem{};
    std::optional<wl::Unique<wl_shm_pool, 1>> pool{};
    std::optional<wl::Unique<wl::proto::wl_buffer, 1>> buffer{};
    /// Every size it was configured to, and the states last said.
    std::vector<std::pair<std::int32_t, std::int32_t>> told{};
    std::vector<std::uint32_t> states{};
    bool closed = false;

    void draw(std::int32_t w, std::int32_t h) {
        buffer.reset();
        pool.reset();
        mem = wl::ShmPool::create(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4);
        if (!mem) return;
        pool.emplace(adopt(shm.send<wl_shm::requests::create_pool>(mem.fd(), static_cast<std::int32_t>(mem.size()))));
        buffer.emplace(adopt(pool->send<wl_shm_pool::requests::create_buffer>(0, w, h, w * 4, wl_shm::format::xrgb8888)));
        surface.send<wl_surface::requests::attach>(buffer->ref(), 0, 0);
        surface.send<wl_surface::requests::damage_buffer>(0, 0, w, h);
        surface.send<wl_surface::requests::commit>();
    }
    [[nodiscard]] bool is(xdg_toplevel::state s) const {
        return std::ranges::find(states, static_cast<std::uint32_t>(s)) != states.end();
    }
};

/// `setup(window)`: what else it says of itself before it is first heard of.
template <class Compositor, class Base, class Setup>
std::unique_ptr<Window> window(Compositor& compositor, Base& base, wl::Proxy<wl::proto::wl_shm, 1> shm, const char* name, Setup setup) {
    using namespace wl::proto;
    auto surface = adopt(compositor.template send<wl_compositor::requests::create_surface>());
    auto xdg = adopt(base.template send<xdg_wm_base::requests::get_xdg_surface>(surface.proxy()));
    auto toplevel = adopt(xdg.template send<xdg_surface::requests::get_toplevel>());
    auto made = std::make_unique<Window>(Window{std::move(surface), std::move(xdg), std::move(toplevel), shm});
    auto* w = made.get();
    w->toplevel.on<xdg_toplevel::events::configure>([w](std::int32_t width, std::int32_t height, std::span<const std::byte> states) {
        w->told.emplace_back(width, height);
        w->states.resize(states.size() / 4);
        if (!states.empty()) std::memcpy(w->states.data(), states.data(), w->states.size() * 4);
    });
    w->toplevel.on<xdg_toplevel::events::close>([w] { w->closed = true; });
    w->xdg.on<xdg_surface::events::configure>([w](std::uint32_t serial) {
        w->xdg.send<xdg_surface::requests::ack_configure>(serial);
        const auto [width, height] = w->told.back();
        w->draw(width > 0 ? width : 320, height > 0 ? height : 200);
    });
    w->toplevel.send<xdg_toplevel::requests::set_app_id>(name);
    setup(*w);
    w->surface.send<wl_surface::requests::commit>();
    return made;
}
template <class Compositor, class Base>
std::unique_ptr<Window> window(Compositor& compositor, Base& base, wl::Proxy<wl::proto::wl_shm, 1> shm, const char* name) {
    return window(compositor, base, shm, name, [](Window&) {});
}

}  // namespace i4::conform
