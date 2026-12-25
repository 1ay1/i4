// src/app/conform_input.cpp — i4-conform's input peer.
//
// Two Wayland clients in one process: an application with a window, on the
// socket applications use, and an input peer on the peers' socket speaking
// i4_input_v1 as protocols/i4/i4-input-v1.xml says it. What the peer types
// and points, the application must be told, exactly and in order; and when
// the peer goes, nothing it held may stay held.

#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstdio>
#include <string>
#include <vector>

#include <i4/wl/affine.hpp>
#include <i4/wl/proto/i4_input_v1.hpp>
#include <i4/wl/proto/wayland.hpp>
#include <i4/wl/proto/xdg_shell.hpp>
#include <i4/wl/registry.hpp>
#include <i4/wl/shm.hpp>

#include "conform.hpp"

namespace i4::conform {

namespace {
using namespace i4::wl;
using namespace i4::wl::proto;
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

/// Dispatch every connection until `done()`, for at most 5 s. A connection
/// that died (the test of serials kills one) is left alone.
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

/// A sealed file holding `text` and its NUL, as wl_keyboard.keymap's is.
OwnedFd file_of(const std::string& text) {
    OwnedFd fd{::memfd_create("conform-keymap", MFD_CLOEXEC)};
    if (fd && ::pwrite(fd.get(), text.c_str(), text.size() + 1, 0) != static_cast<ssize_t>(text.size() + 1)) fd = OwnedFd{};
    return fd;
}

constexpr std::uint32_t kKeyA = 30, kKeyB = 48, kLeft = 0x110;

}  // namespace

int input(const std::string& display) {
    const std::string peers = "i4-peers." + display;
    std::printf("i4-conform --input: i4_input_v1 on %s\n", peers.c_str());
    failures = 0;

    // -- the application: one window, and everything its seat tells it ---------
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

    ShmPool mem;
    std::optional<Owned<wl_shm_pool, 1>> pool;
    std::optional<Owned<wl_buffer, 1>> buffer;
    std::int32_t want_w = 640, want_h = 480;
    toplevel.on<xdg_toplevel::events::configure>([&](std::int32_t w, std::int32_t h, std::span<const std::byte>) {
        if (w > 0 && h > 0) want_w = w, want_h = h;
    });
    xdg.on<xdg_surface::events::configure>([&](std::uint32_t serial) {
        xdg.send<xdg_surface::requests::ack_configure>(serial);
        buffer.reset();
        pool.reset();
        mem = ShmPool::create(static_cast<std::size_t>(want_w) * static_cast<std::size_t>(want_h) * 4);
        if (!mem) return;
        pool.emplace(own(shm->send<wl_shm::requests::create_pool>(mem.fd(), static_cast<std::int32_t>(mem.size()))));
        buffer.emplace(own(pool->send<wl_shm_pool::requests::create_buffer>(0, want_w, want_h, want_w * 4, wl_shm::format::xrgb8888)));
        surface.send<wl_surface::requests::attach>(buffer->ref(), 0, 0);
        surface.send<wl_surface::requests::damage_buffer>(0, 0, want_w, want_h);
        surface.send<wl_surface::requests::commit>();
    });

    struct Heard {
        std::vector<std::string> keymaps;
        std::vector<std::pair<std::int32_t, std::int32_t>> repeats;
        int focused = 0;
        std::vector<std::pair<std::uint32_t, bool>> keys;
        struct Mods {
            std::uint32_t depressed, latched, locked, group;
            bool operator==(const Mods&) const = default;
        };
        std::vector<Mods> mods;
        int over = 0;
        std::vector<std::pair<double, double>> at;  // enter, then every motion
        std::vector<std::pair<std::uint32_t, bool>> buttons;
        std::vector<double> scrolled;       // vertical, in pixels
        std::vector<std::int32_t> detents;  // vertical, in 120ths
    } heard;

    auto seat = own(*seat_proxy);
    auto keyboard = own(seat.send<wl_seat::requests::get_keyboard>());
    keyboard.on<wl_keyboard::events::keymap>([&](wl_keyboard::keymap_format, BorrowedFd fd, std::uint32_t size) {
        std::string text(size, '\0');
        const auto n = fd.get() >= 0 ? ::pread(fd.get(), text.data(), text.size(), 0) : 0;
        if (fd.get() >= 0) ::close(fd.get());
        text.resize(n > 0 ? static_cast<std::size_t>(n) : 0);
        if (!text.empty() && text.back() == '\0') text.pop_back();
        heard.keymaps.push_back(std::move(text));
    });
    keyboard.on<wl_keyboard::events::repeat_info>([&](std::int32_t rate, std::int32_t delay) { heard.repeats.emplace_back(rate, delay); });
    keyboard.on<wl_keyboard::events::enter>([&](std::uint32_t, auto, std::span<const std::byte>) { ++heard.focused; });
    keyboard.on<wl_keyboard::events::key>([&](std::uint32_t, std::uint32_t, std::uint32_t key, wl_keyboard::key_state state) {
        heard.keys.emplace_back(key, state == wl_keyboard::key_state::pressed);
    });
    keyboard.on<wl_keyboard::events::modifiers>(
        [&](std::uint32_t, std::uint32_t depressed, std::uint32_t latched, std::uint32_t locked, std::uint32_t group) {
            heard.mods.push_back({depressed, latched, locked, group});
        });
    auto pointer = own(seat.send<wl_seat::requests::get_pointer>());
    pointer.on<wl_pointer::events::enter>([&](std::uint32_t, auto, fixed x, fixed y) {
        ++heard.over;
        heard.at.emplace_back(x.to_double(), y.to_double());
    });
    pointer.on<wl_pointer::events::motion>([&](std::uint32_t, fixed x, fixed y) { heard.at.emplace_back(x.to_double(), y.to_double()); });
    pointer.on<wl_pointer::events::button>([&](std::uint32_t, std::uint32_t, std::uint32_t button, wl_pointer::button_state state) {
        heard.buttons.emplace_back(button, state == wl_pointer::button_state::pressed);
    });
    pointer.on<wl_pointer::events::axis>([&](std::uint32_t, wl_pointer::axis axis, fixed value) {
        if (axis == wl_pointer::axis::vertical_scroll) heard.scrolled.push_back(value.to_double());
    });
    pointer.on<wl_pointer::events::axis_discrete>([&](wl_pointer::axis axis, std::int32_t steps) {
        if (axis == wl_pointer::axis::vertical_scroll) heard.detents.push_back(steps * 120);
    });
    surface.send<wl_surface::requests::commit>();  // "configure me"

    // -- the input peer ---------------------------------------------------------
    auto peer = Connection::connect(err, peers.c_str());
    if (!peer) {
        std::fprintf(stderr, "i4-conform: %s: %s\n", peers.c_str(), err.what.c_str());
        return 2;
    }
    auto peer_globals = Registry<Core>::discover(*peer, Proxy<wl_display>{peer.get(), 1});
    auto bound = peer_globals.bind<I, 1>();
    expect(bound.has_value(), "the peers' socket offers i4_input_v1");
    if (!bound) return 1;
    auto role = own(*bound);
    auto device = own(role.send<I::requests::get_device>(0u));
    std::vector<std::uint32_t> shapes;
    device.on<D::events::cursor_shape>([&](std::uint32_t shape) { shapes.push_back(shape); });
    const auto both = {app.get(), peer.get()};

    expect(until(both, [&] { return heard.focused > 0 && !heard.keymaps.empty() && !shapes.empty(); }),
           "the window has the keyboard, and a new device is told how the pointer looks");
    const std::string first = heard.keymaps.empty() ? std::string{} : heard.keymaps.front();
    std::uint32_t serial = 100;  // the device chooses where its serials start

    // keymap_names: the server builds the layout, and `mods` are its masks.
    device.send<D::requests::repeat>(40, 300);
    device.send<D::requests::keymap_names>("", "", "de", "", "");
    expect(until(both, [&] { return heard.keymaps.size() >= 2 && !heard.repeats.empty() && heard.repeats.back() == std::pair{40, 300}; }),
           "keymap_names and repeat: the application gets a keymap and that rate");
    // The key right of P is u-umlaut in German and a bracket in us;
    // xkbcommon writes a keysym by name or by number, as it was built.
    const auto umlaut = [](const std::string& keymap) {
        const auto at = keymap.find("key <AD11>");
        if (at == std::string::npos) return false;
        const auto line = keymap.substr(at, keymap.find('\n', at) - at);
        return line.find("udiaeresis") != std::string::npos || line.find("0xfc") != std::string::npos;
    };
    expect(heard.keymaps.size() >= 2 && !umlaut(first) && umlaut(heard.keymaps.back()), "the keymap is the layout named");
    heard.mods.clear();
    device.send<D::requests::mods>(D::mods::shift);
    device.send<D::requests::key>(++serial, 1u, kKeyA, D::state::pressed);
    device.send<D::requests::key>(++serial, 2u, kKeyA, D::state::released);
    device.send<D::requests::mods>(D::mods{});
    expect(until(both, [&] { return heard.keys.size() >= 2 && heard.mods.size() >= 2; }), "mods and keys reach the application");
    expect(heard.keys == std::vector<std::pair<std::uint32_t, bool>>{{kKeyA, true}, {kKeyA, false}},
           "a key is pressed once and released once, as sent");
    expect(heard.mods.size() == 2 && heard.mods[0] == Heard::Mods{1, 0, 0, 0} && heard.mods[1] == Heard::Mods{0, 0, 0, 0},
           "mods become the masks of the keymap the server built (Shift is 1)");

    // keymap: the device's own, handed on byte for byte; modifiers unchanged.
    const auto before = heard.keymaps.size();
    heard.mods.clear();
    if (const auto fd = file_of(first)) {
        device.send<D::requests::keymap>(D::keymap_format::xkb_v1, BorrowedFd{fd.get()}, static_cast<std::uint32_t>(first.size() + 1));
        device.send<D::requests::modifiers>(4u, 0u, 2u, 1u);
    }
    expect(until(both, [&] { return heard.keymaps.size() > before && !heard.mods.empty() && heard.mods.back() == Heard::Mods{4, 0, 2, 1}; }),
           "keymap by descriptor, then modifiers: both reach the application");
    expect(!first.empty() && heard.keymaps.back() == first, "the application is handed the device's keymap exactly");

    // The pointer: positions on the output, told to whatever is under them.
    device.send<D::requests::motion>(3u, fixed::from_int(100), fixed::from_int(100));
    device.send<D::requests::motion>(4u, fixed::from_int(150), fixed::from_int(120));
    device.send<D::requests::button>(++serial, 5u, kLeft, D::state::pressed);
    device.send<D::requests::axis>(++serial, 6u, 0u, fixed::from_int(0), fixed::from_int(15), 0, 120, D::axis_stop{});
    expect(until(both, [&] { return heard.at.size() >= 2 && !heard.buttons.empty() && !heard.scrolled.empty(); }),
           "motion, button and axis reach the window under the pointer");
    expect(heard.over == 1 && heard.at.size() == 2 && heard.at[1].first - heard.at[0].first == 50 &&
               heard.at[1].second - heard.at[0].second == 20,
           "the pointer enters once and then moves by what the device moved");
    expect(heard.buttons == std::vector<std::pair<std::uint32_t, bool>>{{kLeft, true}}, "the button is pressed, as sent");
    expect(heard.scrolled == std::vector<double>{15.0} && heard.detents == std::vector<std::int32_t>{120},
           "a wheel step scrolls by its pixels and its 120ths");

    // The device goes with a key and a button down: both are let go.
    heard.keys.clear();
    heard.buttons.clear();
    device.send<D::requests::key>(++serial, 7u, kKeyB, D::state::pressed);
    device.send<D::requests::destroy>();
    expect(until(both, [&] { return heard.keys.size() >= 2 && !heard.buttons.empty(); }),
           "a destroyed device's key and button are released");
    expect(heard.keys == std::vector<std::pair<std::uint32_t, bool>>{{kKeyB, true}, {kKeyB, false}} &&
               heard.buttons == std::vector<std::pair<std::uint32_t, bool>>{{kLeft, false}},
           "each exactly once");

    // An edge out of order is the peer's last: it is told why, and what it
    // held is let go as if it had left.
    heard.keys.clear();
    {
        auto rude = Connection::connect(err, peers.c_str());
        if (!rude) return 2;
        auto rude_globals = Registry<Core>::discover(*rude, Proxy<wl_display>{rude.get(), 1});
        auto rude_bound = rude_globals.bind<I, 1>();
        if (!rude_bound) return 1;
        auto rude_role = own(*rude_bound);
        auto rude_device = own(rude_role.send<I::requests::get_device>(0u));
        rude_device.send<D::requests::key>(7u, 0u, kKeyA, D::state::pressed);
        rude_device.send<D::requests::key>(9u, 0u, kKeyB, D::state::pressed);
        expect(until({app.get(), rude.get()}, [&] { return static_cast<bool>(rude->error()) && heard.keys.size() >= 2; }),
               "a serial that skips disconnects the peer");
        expect(rude->protocol_error() && rude->protocol_error().code == static_cast<std::uint32_t>(D::error::serial_order),
               "with i4_input_device_v1.error.serial_order");
        expect(heard.keys == std::vector<std::pair<std::uint32_t, bool>>{{kKeyA, true}, {kKeyA, false}},
               "the edge out of order reached nobody, and the key before it was let go");
        // Its handles would send destructors down a dead connection: fine.
    }

    std::printf("i4-conform --input: %s\n", failures == 0 ? "as the protocol says" : "NOT as the protocol says");
    return failures == 0 ? 0 : 1;
}

}  // namespace i4::conform
