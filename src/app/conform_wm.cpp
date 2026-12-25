// src/app/conform_wm.cpp — i4-wm under a real i4d.
//
// An application opens windows and somebody types chords; i4-wm, a process of
// its own, is what arranges them. Then it is killed and another started, which
// must go on from the same tree with no window hearing of it. What the
// arrangements should be is the wm layer's (tests/); here, that they arrive.

#include <algorithm>
#include <cstdio>
#include <filesystem>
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

int failures = 0;

void expect(bool ok, const char* what) {
    std::printf("  %s  %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++failures;
}

constexpr std::uint32_t kKeyA = 30, kKeyH = 35, kKeyQ = 16, kKeyV = 47;
using Size2 = std::pair<std::int32_t, std::int32_t>;

}  // namespace

int run_wm(const std::string& display, const Peers& peers, const std::string& dir, const std::function<std::shared_ptr<void>()>& start_wm) {
    std::printf("i4-conform --wm: i4-wm on %s\n", peers.address.c_str());
    failures = 0;

    // Somebody at the session: types, tells it things, and hears who manages.
    auto person = dial(peers);
    if (!person) return 2;
    auto roles = Registry<Core>::discover(*person, Proxy<wl_display>{person.get(), 1});
    auto manager = roles.bind<M, 1>();
    auto input = roles.bind<I, 1>();
    auto told = roles.bind<C, 1>();
    if (!manager || !input || !told) return 1;
    auto watch = own(*manager);
    M::holder holder = M::holder::none;
    watch.on<M::events::holder>([&](M::holder h) { holder = h; });
    auto input_role = own(*input);
    auto device = own(input_role.send<I::requests::get_device>(0u));
    auto control = own(*told);
    std::uint32_t asked = 0, answered = 0, serial = 0;
    std::string answer;
    control.on<C::events::told>([&](std::uint32_t s, std::span<const std::byte> body) { answered = s, answer = str(body); });
    control.on<C::events::untold>([&](std::uint32_t s) { answered = s, answer = "untold"; });
    std::vector<Connection*> all{person.get()};
    const auto say = [&](std::string_view name, std::string_view body) {
        control.send<C::requests::tell>(++asked, name, bytes(body));
        return until(all, [&] { return answered == asked; }) ? answer : std::string{"no answer"};
    };
    const auto tree = [&] {
        auto t = say("get_tree", "");
        while (t.ends_with(' ')) t.pop_back();
        return t;
    };
    const auto key = [&](std::uint32_t code, D::mods mods) {
        device.send<D::requests::mods>(mods);
        device.send<D::requests::key>(++serial, serial, code, D::state::pressed);
        device.send<D::requests::key>(++serial, serial, code, D::state::released);
        device.send<D::requests::mods>(D::mods{});
    };

    auto wm = start_wm();
    expect(until(all, [&] { return holder == M::holder::other; }), "i4-wm claims a session nobody manages");
    if (failures != 0) return 1;
    // Its answer comes after its first commit, so with that in force.
    expect(tree().starts_with("[1]"), "and arranges it: there is a workspace");

    // -- an application, 800x600, a line of 2 around every window ----------------------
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
    if (!compositor || !shm || !wm_base || !seat_proxy) return 2;
    auto base = own(*wm_base);
    base.on<xdg_wm_base::events::ping>([&](std::uint32_t s) { base.send<xdg_wm_base::requests::pong>(s); });
    auto seat = own(*seat_proxy);
    auto keyboard = own(seat.send<wl_seat::requests::get_keyboard>());
    std::uint32_t on = 0, typed_into = 0;
    keyboard.on<wl_keyboard::events::keymap>([](wl_keyboard::keymap_format, BorrowedFd fd, std::uint32_t) {
        const OwnedFd closes{fd.get()};
    });
    keyboard.on<wl_keyboard::events::enter>([&](std::uint32_t, auto s, std::span<const std::byte>) { on = s.id; });
    keyboard.on<wl_keyboard::events::leave>([&](std::uint32_t, auto) { on = 0; });
    keyboard.on<wl_keyboard::events::key>([&](std::uint32_t, std::uint32_t, std::uint32_t, wl_keyboard::key_state state) {
        if (state == wl_keyboard::key_state::pressed) typed_into = on;
    });
    all.push_back(app.get());
    const auto has = [&](const std::unique_ptr<Window>& w) { return on == w->surface.id(); };

    auto one = window(*compositor, base, *shm, "one");
    expect(until(all, [&] { return has(one); }) && one->told.front() == Size2{796, 596}, "the first window fills the screen and has the keyboard");
    if (failures != 0) {
        std::printf("        on=%u, and told", on);
        for (const auto& [w, h] : one->told) std::printf(" %dx%d", w, h);
        std::printf("; the tree is '%s'\n", tree().c_str());
        return 1;
    }
    auto two = window(*compositor, base, *shm, "two");
    expect(until(all, [&] { return has(two) && one->told.back() == Size2{396, 596}; }), "a second takes half of it");
    expect(std::ranges::all_of(two->told, [](const auto& s) { return s == Size2{396, 596}; }), "and was asked for no other size: it was expected");
    expect(tree() == "[1] H[one two*]", "get_tree says so");

    key(kKeyH, D::mods::alt);
    key(kKeyA, D::mods{});
    expect(until(all, [&] { return typed_into != 0; }) && typed_into == one->surface.id(),
           "$mod+h moves the keyboard, and the key typed right after goes there");
    key(kKeyV, D::mods::alt);
    expect(tree() == "[1] H[V[one*] two]", "$mod+v splits");
    auto three = window(*compositor, base, *shm, "three");
    expect(until(all, [&] { return has(three) && one->told.back() == Size2{396, 296}; }) && three->told.front() == Size2{396, 296},
           "a window opens under it, again at its size at once");

    auto dialog = window(*compositor, base, *shm, "dialog", [&](Window& w) {
        w.toplevel.send<xdg_toplevel::requests::set_parent>(three->toplevel.ref());
    });
    expect(until(all, [&] { return has(dialog); }) && dialog->told.front() == Size2{0, 0} && dialog->told.back() == Size2{320, 200},
           "a dialog picks its own size and floats");
    expect(tree() == "[1] H[V[one three] two] | dialog*", "over the others");

    // -- commands ------------------------------------------------------------------------
    expect(say("command", "focus sideways").starts_with("at "), "a typo is answered with where it is");
    expect(say("command", "exec touch " + dir + "/ran").empty() && until(all, [&] {
               std::error_code ec;
               return std::filesystem::exists(dir + "/ran", ec);
           }),
           "exec starts a program");

    // -- one goes, another comes ------------------------------------------------------------
    const std::vector<Window*> windows{one.get(), two.get(), three.get(), dialog.get()};
    std::vector<Size2> sizes;
    std::vector<std::size_t> heard;
    const auto before = tree();
    for (const auto* w : windows) sizes.push_back(w->told.back()), heard.push_back(w->told.size());
    wm.reset();
    expect(until(all, [&] { return holder == M::holder::none; }), "killed, it leaves the session to nobody");
    typed_into = 0;
    key(kKeyA, D::mods{});
    expect(until(all, [&] { return typed_into != 0; }) && typed_into == dialog->surface.id(), "the windows are still there, and typed into");
    wm = start_wm();
    expect(until(all, [&] { return holder == M::holder::other; }) && tree() == before, "the next one goes on from the same tree");
    bool still = true;
    for (std::size_t i = 0; i < windows.size(); ++i)
        still = still && std::all_of(windows[i]->told.begin() + static_cast<std::ptrdiff_t>(heard[i]), windows[i]->told.end(),
                                     [&](const auto& s) { return s == sizes[i]; });
    expect(still, "and no window was asked for another size");

    key(kKeyQ, D::mods::alt | D::mods::shift);
    expect(until(all, [&] { return dialog->closed; }), "$mod+Shift+q asks the dialog to close");
    dialog.reset();
    expect(until(all, [&] { return has(three); }) && tree() == "[1] H[V[one three*] two]", "and the window behind it has the keyboard");

    using St = xdg_toplevel::state;
    three->toplevel.send<xdg_toplevel::requests::set_fullscreen>(Ref<wl_output>{});
    expect(until(all, [&] { return three->told.back() == Size2{800, 600} && three->is(St::fullscreen); }), "a window that asks is fullscreen");
    three->toplevel.send<xdg_toplevel::requests::unset_fullscreen>();
    expect(until(all, [&] { return three->told.back() == Size2{396, 296} && !three->is(St::fullscreen); }), "and tiled again");

    std::printf("i4-conform --wm: %s\n", failures == 0 ? "as it should be" : "NOT as it should be");
    return failures == 0 ? 0 : 1;
}

}  // namespace i4::conform
