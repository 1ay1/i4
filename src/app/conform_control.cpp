// src/app/conform_control.cpp — i4-conform's control peer.
//
// A plain Wayland client of the peers' socket, speaking i4_control_v1 as
// protocols/i4/i4-control-v1.xml says it: what a launcher or an i3-msg does.
// Every answer the protocol promises is waited for and checked, and so is
// what must NOT be there: nothing of i4's on the socket applications use.

#include <poll.h>
#include <sys/wait.h>

#include <cstdio>
#include <string>
#include <vector>

#include <i4/wl/affine.hpp>
#include <i4/wl/proto/i4_control_v1.hpp>
#include <i4/wl/proto/wayland.hpp>
#include <i4/wl/registry.hpp>

#include "conform.hpp"

namespace i4::conform {

namespace {
using namespace i4::wl;
using namespace i4::wl::proto;
using C = i4_control_v1;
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

/// Dispatch `c` until `done()`, for at most `patience`.
template <class F>
bool until(Connection& c, F done, std::chrono::milliseconds patience = std::chrono::seconds(5)) {
    const auto by = Clock::now() + patience;
    c.flush();
    while (!done()) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(by - Clock::now()).count();
        if (left <= 0) return false;
        pollfd p{c.fd(), POLLIN, 0};
        if (::poll(&p, 1, static_cast<int>(left)) <= 0) continue;
        if (c.ready() < 0 || c.error()) return done();
        c.flush();
    }
    return true;
}

/// What `command` prints (both streams) and how it exits (-1: not at all).
std::pair<int, std::string> shell(const std::string& command) {
    std::string said;
    FILE* p = ::popen((command + " 2>&1").c_str(), "r");
    if (p == nullptr) return {-1, said};
    char buf[512];
    for (std::size_t n; (n = std::fread(buf, 1, sizeof buf, p)) > 0;) said.append(buf, n);
    const int status = ::pclose(p);
    return {WIFEXITED(status) ? WEXITSTATUS(status) : -1, said};
}

}  // namespace

int control(const std::string& display, const std::string& watch) {
    const std::string peers = "i4-peers." + display;
    std::printf("i4-conform --control: i4_control_v1 on %s\n", peers.c_str());
    failures = 0;

    // An application sees none of it.
    {
        Error err;
        auto conn = Connection::connect(err, display.c_str());
        if (!conn) {
            std::fprintf(stderr, "i4-conform: %s: %s\n", display.c_str(), err.what.c_str());
            return 2;
        }
        auto registry = Registry<Core>::discover(*conn, Proxy<wl_display>{conn.get(), 1});
        bool leaked = false;
        for (const auto& [name, g] : registry.globals()) leaked = leaked || name.starts_with("i4_");
        expect(!registry.globals().empty() && !leaked, "the applications' socket offers nothing of i4's");
    }

    Error err;
    auto conn = Connection::connect(err, peers.c_str());
    if (!conn) {
        std::fprintf(stderr, "i4-conform: %s: %s\n", peers.c_str(), err.what.c_str());
        return 2;
    }
    auto registry = Registry<Core>::discover(*conn, Proxy<wl_display>{conn.get(), 1});
    bool app_globals = false;
    for (const char* name : {"wl_compositor", "wl_shm", "xdg_wm_base", "wl_seat", "wl_data_device_manager"})
        app_globals = app_globals || registry.globals().contains(name);
    expect(!app_globals, "the peers' socket offers nothing an application draws or types with");
    auto bound = registry.bind<C, 1>();
    expect(bound.has_value(), "the peers' socket offers i4_control_v1");
    if (!bound) return 1;
    auto control = own(*bound);

    struct App {
        std::string id, name, comment, command;
        std::uint32_t terminal;
    };
    std::vector<App> apps;
    int lists = 0;
    std::vector<std::pair<std::uint32_t, std::int32_t>> spawned;
    std::vector<std::pair<std::uint32_t, std::string>> failed;
    std::vector<std::uint32_t> untold;
    std::vector<std::pair<std::uint32_t, std::string>> told;
    std::vector<std::string> notices;
    control.on<C::events::app>([&](std::string_view id, std::string_view name, std::string_view comment,
                                   std::string_view command, std::uint32_t terminal) {
        apps.push_back({std::string(id), std::string(name), std::string(comment), std::string(command), terminal});
    });
    control.on<C::events::apps_done>([&] { ++lists; });
    control.on<C::events::spawned>([&](std::uint32_t serial, std::int32_t pid) { spawned.emplace_back(serial, pid); });
    control.on<C::events::failed>(
        [&](std::uint32_t serial, std::string_view why) { failed.emplace_back(serial, std::string(why)); });
    control.on<C::events::told>([&](std::uint32_t serial, std::span<const std::byte> body) {
        told.emplace_back(serial, std::string(reinterpret_cast<const char*>(body.data()), body.size()));
    });
    control.on<C::events::untold>([&](std::uint32_t serial) { untold.push_back(serial); });
    control.on<C::events::notice>([&](std::string_view text) { notices.emplace_back(text); });

    // The list: the one application this session's machine has (conform.cpp
    // wrote its desktop file), its Exec ready to spawn.
    control.send<C::requests::watch_apps>();
    expect(until(*conn, [&] { return lists > 0; }), "watch_apps is answered by the list and apps_done");
    expect(lists == 1 && apps.size() == 1 && apps[0].id == "org.i4.conform" && apps[0].name == "Conform" &&
               apps[0].comment == "A program for i4-conform" && apps[0].command == "true" && apps[0].terminal == 0,
           "an app is its desktop file's id, name, comment and command, field codes removed");

    // spawn: answered with the serial it came with, and a process.
    control.send<C::requests::spawn>(41u, apps.empty() ? std::string_view{"true"} : std::string_view{apps[0].command}, 0u);
    control.send<C::requests::spawn>(42u, "  ", 0u);
    // tell: to the window manager, in its words (i3-msg's), answered in
    // the order asked. An output nobody manages has nobody to tell.
    const auto bytes = [](std::string_view s) { return std::as_bytes(std::span{s}); };
    control.send<C::requests::tell>(43u, 7u, "command", bytes("workspace 3"));
    control.send<C::requests::tell>(44u, 0u, "command", bytes("workspace 3"));
    control.send<C::requests::tell>(45u, 0u, "get_tree", bytes(""));
    control.send<C::requests::tell>(46u, 0u, "command", bytes("workspace 3; frobnicate"));
    expect(until(*conn, [&] { return !spawned.empty() && !failed.empty() && !untold.empty() && told.size() >= 3; }),
           "spawn and tell are each answered");
    expect(spawned.size() == 1 && spawned[0].first == 41 && spawned[0].second > 0, "spawned carries the serial and a pid");
    expect(failed.size() == 1 && failed[0].first == 42 && !failed[0].second.empty(), "an empty command is failed, with a reason");
    expect(untold.size() == 1 && untold[0] == 43, "tell for an output with no manager is untold");
    expect(told.size() == 3 && told[0] == std::pair{44u, std::string{}}, "a command the manager ran is told, with nothing wrong");
    expect(told.size() == 3 && told[1].first == 45 && told[1].second.find("[3]") != std::string::npos,
           "get_tree shows what the command did");
    expect(told.size() == 3 && told[2].first == 46 && told[2].second.starts_with("at "), "a typo is told where it is");

    // The program ran and opened no window: the person is told, once.
    expect(until(*conn, [&] { return !notices.empty(); }), "a program that opens nothing is a notice");
    expect(notices.size() == 1 && notices[0].find("true") != std::string::npos, "the notice names the program");

    // i4-msg: i4-watch --run is a control peer and nothing more. It finds
    // the socket as anything the session starts would (WAYLAND_DISPLAY).
    if (!watch.empty()) {
        const auto ran = shell("'" + watch + "' --run 'workspace 5'");
        expect(ran.first == 0 && ran.second.find("[5]") != std::string::npos,
               "i4-watch --run tells the commands and prints the tree they left");
        const auto refused = shell("'" + watch + "' --run 'focus parent'");
        expect(refused.first == 1 && refused.second.find("1: ") != std::string::npos,
               "i4-watch --run says what the window manager would not do, and fails");
        const auto typo = shell("'" + watch + "' --run 'frobnicate'");
        expect(typo.first == 2 && typo.second.find("at 0") != std::string::npos, "a typo never leaves i4-watch");
    }

    std::printf("i4-conform --control: %s\n", failures == 0 ? "as the protocol says" : "NOT as the protocol says");
    return failures == 0 ? 0 : 1;
}

}  // namespace i4::conform
