// src/app/conform_manager.cpp — i4-conform's window manager.
//
// The smallest manager there is, as protocols/i4/i4-manager-v1.xml says it:
// it claims the session, puts two windows of an application side by side,
// binds a chord, and answers it by moving the keyboard. A person typing (an
// input device on a connection of its own) and a second manager wanting the
// session are the other peers. The finer rules are tests/test_manager.cpp's;
// here they go through a real i4d, on the wire.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <i4/wl/proto/i4_control_v1.hpp>
#include <i4/wl/proto/i4_input_v1.hpp>
#include <i4/wl/proto/i4_manager_v1.hpp>

#include "conform.hpp"
#include "conform_app.hpp"

namespace i4::conform {

namespace {

using namespace i4::wl;
using namespace i4::wl::proto;
using C = i4_control_v1;
using I = i4_input_v1;
using D = i4_input_device_v1;
using M = i4_manager_v1;
using MO = i4_manager_output_v1;
using W = i4_window_v1;
using Clock = std::chrono::steady_clock;

int failures = 0;

void expect(bool ok, const char* what) {
    std::printf("  %s  %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++failures;
}

constexpr std::uint32_t kKeyA = 30, kKeyJ = 36, kLeft = 0x110;

/// A manager, and all it heard.
struct Manager {
    struct Win {
        Owned<W, 1> object;
        /// placed: 0 until told, as a new window is nowhere.
        std::uint32_t id = 0, placed = 0;
        std::string app_id{};
        std::int32_t width = 0, height = 0;
        std::map<std::string, std::string> properties{};
        int asked_fullscreen = 0, interacted = 0;
        bool closed = false;
    };
    struct Fired {
        std::uint32_t serial, id;
        M::binding_state state;
    };

    std::unique_ptr<Connection> conn;
    std::optional<Owned<M, 1>> role{};
    std::optional<Owned<MO, 1>> output{};
    std::uint32_t output_id = 0;
    std::int32_t width = 0, height = 0;
    std::vector<M::holder> holder{};
    std::vector<std::unique_ptr<Win>> windows{};
    std::map<std::string, std::string> properties{};
    std::vector<std::pair<M::keyboard, std::uint32_t>> keyboard{};
    std::vector<Fired> fired{};
    std::vector<std::uint32_t> settled{};
    std::vector<std::pair<std::string, std::string>> asked{};
    int updates = 0, finished = 0;

    Win* named(std::string_view app_id) {
        for (auto& w : windows)
            if (w->app_id == app_id && !w->closed) return w.get();
        return nullptr;
    }
    [[nodiscard]] bool manages() const { return !holder.empty() && holder.back() == M::holder::you; }
};

std::unique_ptr<Manager> manager(const Peers& peers) {
    auto conn = dial(peers);
    if (!conn) return nullptr;
    auto made = std::make_unique<Manager>(Manager{std::move(conn)});
    auto* m = made.get();
    auto globals = Registry<Core>::discover(*m->conn, Proxy<wl_display>{m->conn.get(), 1});
    auto bound = globals.bind<M, 1>();
    if (!bound) return nullptr;
    auto& role = m->role.emplace(own(*bound));
    role.on<M::events::holder>([m](M::holder h) { m->holder.push_back(h); });
    role.on<M::events::output>([m](Ref<MO> o) {
        auto& out = m->output.emplace(own(Proxy<MO, 1>{m->conn.get(), o.id}));
        out.on<MO::events::id>([m](std::uint32_t id) { m->output_id = id; });
        out.on<MO::events::mode>([m](std::int32_t w, std::int32_t h, std::uint32_t, std::uint32_t) { m->width = w, m->height = h; });
    });
    role.on<M::events::window>([m](Ref<W> o) {
        auto* w = m->windows.emplace_back(std::make_unique<Manager::Win>(Manager::Win{own(Proxy<W, 1>{m->conn.get(), o.id})})).get();
        w->object.on<W::events::id>([w](std::uint32_t id) { w->id = id; });
        w->object.on<W::events::placed>([w](std::uint32_t output) { w->placed = output; });
        w->object.on<W::events::app_id>([w](std::string_view s) { w->app_id = s; });
        w->object.on<W::events::dimensions>([w](std::int32_t x, std::int32_t y) { w->width = x, w->height = y; });
        w->object.on<W::events::property>([w](std::string_view k, std::span<const std::byte> v) { w->properties[std::string(k)] = str(v); });
        w->object.on<W::events::asks>([w](W::ask what, std::uint32_t value) {
            if (what == W::ask::fullscreen && value == 1) ++w->asked_fullscreen;
        });
        w->object.on<W::events::interacted>([w] { ++w->interacted; });
        w->object.on<W::events::closed>([w] { w->closed = true; });
    });
    role.on<M::events::property>([m](std::string_view k, std::span<const std::byte> v) { m->properties[std::string(k)] = str(v); });
    role.on<M::events::update>([m] { ++m->updates; });
    role.on<M::events::binding>([m](std::uint32_t serial, std::uint32_t id, M::binding_state state, std::uint32_t, auto) {
        m->fired.push_back({serial, id, state});
    });
    role.on<M::events::message>([m](std::uint32_t serial, std::string_view name, std::span<const std::byte> body) {
        m->asked.emplace_back(name, str(body));
        m->role->send<M::requests::reply>(serial, bytes("spiral it is"));
    });
    role.on<M::events::settled>([m](std::uint32_t serial) { m->settled.push_back(serial); });
    role.on<M::events::keyboard>([m](M::keyboard who, std::uint32_t w) { m->keyboard.emplace_back(who, w); });
    role.on<M::events::finished>([m] { ++m->finished; });
    return made;
}

}  // namespace

int manage(const std::string& display, const Peers& peers) {
    std::printf("i4-conform --manager: i4_manager_v1 on %s\n", peers.address.c_str());
    failures = 0;

    auto one = manager(peers);
    expect(one != nullptr, "the peers' socket offers i4_manager_v1");
    if (!one) return 1;
    std::vector<Connection*> all{one->conn.get()};
    expect(until(all, [&] { return one->updates > 0; }) && one->holder == std::vector{M::holder::none} && one->output &&
               one->output_id != 0 && one->width > 0 && one->windows.empty(),
           "binding says who manages (nobody), and what there is: an output, no window");
    if (!one->output) return 1;
    auto& role = *one->role;
    role.send<M::requests::claim>(0u);
    expect(until(all, [&] { return one->manages(); }), "claim: it manages");
    const std::int32_t half = one->width / 2, height = one->height;
    role.send<M::requests::expect>(one->output->ref(), half, height);
    role.send<M::requests::commit>(100u);
    expect(until(all, [&] { return !one->settled.empty(); }) && one->settled.back() == 100, "a commit that resizes nothing is settled at once");

    // -- an application opens two windows ------------------------------------------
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
    auto left = window(*compositor, base, *shm, "left"), right = window(*compositor, base, *shm, "right");
    std::vector<std::uint32_t> keys_left, keys_right;
    std::uint32_t on = 0;
    auto seat = own(*seat_proxy);
    auto keyboard = own(seat.send<wl_seat::requests::get_keyboard>());
    keyboard.on<wl_keyboard::events::keymap>([](wl_keyboard::keymap_format, BorrowedFd fd, std::uint32_t) {
        const OwnedFd closes{fd.get()};
    });
    keyboard.on<wl_keyboard::events::enter>([&](std::uint32_t, auto s, std::span<const std::byte>) { on = s.id; });
    keyboard.on<wl_keyboard::events::leave>([&](std::uint32_t, auto) { on = 0; });
    keyboard.on<wl_keyboard::events::key>([&](std::uint32_t, std::uint32_t, std::uint32_t key, wl_keyboard::key_state state) {
        if (state == wl_keyboard::key_state::pressed) (on == right->surface.id() ? keys_right : keys_left).push_back(key);
    });
    all.push_back(app.get());
    expect(until(all, [&] {
               const auto *l = one->named("left"), *r = one->named("right");
               return l && r && l->width == half && r->width == half;
           }),
           "its windows are heard of, by name and by the size they drew");
    expect(left->told == std::vector{std::pair{half, height}} && right->told == left->told,
           "each was configured once, to the size the manager expected it to get");
    auto *l = one->named("left"), *r = one->named("right");
    if (!l || !r) return 1;
    expect(l->placed == 0 && on == 0, "neither is placed, and neither has the keyboard");

    // -- it arranges them ------------------------------------------------------------
    using S = W::states;
    l->object.send<W::requests::place>(one->output->proxy(), 0, 0, half, height);
    l->object.send<W::requests::states>(S::tiled_left | S::tiled_right | S::tiled_top | S::tiled_bottom);
    l->object.send<W::requests::show>();
    r->object.send<W::requests::place>(one->output->proxy(), half, 0, half, height - 100);
    r->object.send<W::requests::show>();
    role.send<M::requests::focus>(l->object.ref());
    role.send<M::requests::bind_key>(7u, M::mods::super, kKeyJ);
    role.send<M::requests::commit>(101u);
    expect(until(all, [&] { return one->settled.back() == 101 && r->height == height - 100; }), "place, show, focus, commit: settled when both have drawn");
    expect(on == left->surface.id() && left->is(xdg_toplevel::state::activated) && !right->is(xdg_toplevel::state::activated),
           "the window it focused has the keyboard and is the active one");
    expect(right->told.back() == std::pair{half, height - 100}, "a window has the size it was placed at");
    expect(one->keyboard.size() == 1, "the manager is not told what it did itself");

    left->toplevel.send<xdg_toplevel::requests::set_fullscreen>(Ref<wl_output>{});
    expect(until(all, [&] { return l->asked_fullscreen == 1; }), "a window asks to be fullscreen: the manager hears it");

    // -- somebody types ----------------------------------------------------------------
    auto hands = dial(peers);
    if (!hands) return 2;
    auto hands_globals = Registry<Core>::discover(*hands, Proxy<wl_display>{hands.get(), 1});
    auto input = hands_globals.bind<I, 1>();
    auto told = hands_globals.bind<C, 1>();
    if (!input || !told) return 1;
    auto input_role = own(*input);
    auto device = own(input_role.send<I::requests::get_device>(0u));
    auto control = own(*told);
    all.push_back(hands.get());
    std::uint32_t serial = 0;
    device.send<D::requests::mods>(D::mods::super);
    device.send<D::requests::key>(++serial, 1u, kKeyJ, D::state::pressed);
    device.send<D::requests::mods>(D::mods{});
    device.send<D::requests::key>(++serial, 2u, kKeyA, D::state::pressed);
    expect(until(all, [&] { return !one->fired.empty(); }) && one->fired[0].id == 7 && one->fired[0].state == M::binding_state::pressed,
           "a bound chord goes to the manager");
    // Long enough for the key after it to have arrived, were it not held.
    (void)until(all, [until_ = Clock::now() + std::chrono::milliseconds(20)] { return Clock::now() > until_; });
    expect(keys_left.empty() && keys_right.empty(), "the key typed after it waits for the answer");
    role.send<M::requests::focus>(r->object.ref());
    role.send<M::requests::commit>(102u);
    role.send<M::requests::handled>(one->fired[0].serial);
    expect(until(all, [&] { return !keys_right.empty(); }) && keys_right == std::vector{kKeyA} && keys_left.empty(),
           "and goes to the window the chord moved the keyboard to; the chord itself to no window");
    device.send<D::requests::key>(++serial, 3u, kKeyA, D::state::released);
    device.send<D::requests::key>(++serial, 4u, kKeyJ, D::state::released);
    expect(until(all, [&] { return one->fired.back().state == M::binding_state::released; }), "the chord's release is the manager's too");
    role.send<M::requests::handled>(one->fired.back().serial);
    device.send<D::requests::motion>(5u, fixed::from_int(10), fixed::from_int(10));
    device.send<D::requests::button>(++serial, 6u, kLeft, D::state::pressed);
    device.send<D::requests::button>(++serial, 7u, kLeft, D::state::released);
    expect(until(all, [&] { return l->interacted == 1; }), "a click in a window is heard by the manager");
    expect(on == right->surface.id(), "and focuses nothing by itself");

    std::string answer;
    control.on<C::events::told>([&](std::uint32_t, std::span<const std::byte> body) { answer = str(body); });
    control.send<C::requests::tell>(1u, "command", bytes("layout spiral"));
    expect(until(all, [&] { return !answer.empty(); }) && answer == "spiral it is" && one->asked.size() == 1 &&
               one->asked[0] == std::pair<std::string, std::string>{"command", "layout spiral"},
           "a control peer's message reaches it, and its reply them");

    // -- another manager takes over ---------------------------------------------------
    role.send<M::requests::set_property>("tree", bytes("H[left right]"));
    l->object.send<W::requests::set_property>("mark", bytes("x"));
    one->conn->flush();
    auto two = manager(peers);
    if (!two) return 1;
    all.push_back(two->conn.get());
    expect(until(all, [&] { return two->updates > 0; }) && two->holder == std::vector{M::holder::other} && two->windows.size() == 2 &&
               two->named("left") && two->named("left")->placed == two->output_id && two->named("left")->id == l->id,
           "a second one hears that it is not the manager, and where every window is");
    two->role->send<M::requests::claim>(0u);
    expect(until(all, [&] { return two->holder.size() == 2; }) && two->holder.back() == M::holder::other && one->manages(),
           "a plain claim does not take the session from the first");
    const auto before = left->told.size() + right->told.size();
    two->role->send<M::requests::claim>(1u);
    expect(until(all, [&] { return two->manages() && one->holder.back() == M::holder::other; }), "claim(replace) does, and the first is told");
    expect(two->properties["tree"] == "H[left right]" && two->named("left") && two->named("left")->properties["mark"] == "x",
           "it finds the properties the first one left");
    r->object.send<W::requests::hide>(W::keep::warm);
    role.send<M::requests::commit>(103u);
    if (auto* w = two->named("left")) w->object.send<W::requests::close>();
    expect(until(all, [&] { return left->closed; }), "the new one can close a window");
    expect(on == right->surface.id() && left->told.size() + right->told.size() == before,
           "nothing moved when it took over, nor by what the first said after");

    // -- leaving -------------------------------------------------------------------------
    role.send<M::requests::stop>();
    expect(until(all, [&] { return one->finished == 1; }), "stop is answered with finished");
    two->role->send<M::requests::commit>(5u);
    two->role->send<M::requests::commit>(5u);
    expect(until(all, [&] { return static_cast<bool>(two->conn->error()); }) && two->conn->protocol_error() &&
               two->conn->protocol_error().code == static_cast<std::uint32_t>(M::error::commit_order),
           "a commit serial that does not rise disconnects its manager");
    answer.clear();
    int untold = 0;
    control.on<C::events::untold>([&](std::uint32_t) { ++untold; });
    control.send<C::requests::tell>(2u, "command", bytes("x"));
    expect(until(all, [&] { return untold == 1; }), "with no manager left a message is untold");
    keys_right.clear();
    device.send<D::requests::key>(++serial, 8u, kKeyA, D::state::pressed);
    expect(until(all, [&] { return !keys_right.empty(); }) && left->told.size() + right->told.size() == before,
           "and the windows are where they were, still typed into");

    std::printf("i4-conform --manager: %s\n", failures == 0 ? "as the protocol says" : "NOT as the protocol says");
    return failures == 0 ? 0 : 1;
}

}  // namespace i4::conform
