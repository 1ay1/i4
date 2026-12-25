// src/app/i4d.cpp — the session server: Session (the program) on Host (the shell).
//
//   i4d [--socket wayland-i4] [--peers NAME] [--link PATH] [--remote tcp:HOST:PORT] [--peers-remote tcp:HOST:PORT]
//       [--key FILE] [--output WxH] [--layout us]
//
// --peers names a second Wayland socket, which applications are never told
// of: i4's own protocols (protocols/i4) are served there, to scripts,
// launchers and (in time) window managers and heads. Mode 0600. Unless
// given it is i4-peers.<socket>, so whatever runs in the session finds it
// at $XDG_RUNTIME_DIR/i4-peers.$WAYLAND_DISPLAY.
//
// --remote also accepts heads over the network, directly (tcp::7400 = every
// address, port 7400). Every such link is encrypted and authenticated with a
// pairing key: i4d creates one on first use (~/.config/i4/remote.key, 0600)
// and prints it; give it to each head (i4-head --key ...). A head without it
// cannot read a frame, send a key, or even get past the handshake.
//
// --peers-remote is the same for i4's own protocols: what --peers serves on
// this machine, served across a network (protocols/i4/README.md, "Across a
// network"), sealed with the same key. Whoever has it may start programs here.
//
// Until heads report their outputs, the session's one output is given here.
// Everything the session launches runs with WAYLAND_DISPLAY=<socket> and no
// DISPLAY. Started inside another desktop, i4d also gives them a D-Bus session
// bus and browser profiles of their own (server/surroundings.hpp): what is
// opened here opens here, though the other desktop has the same program open.

#include <jaal/jaal.hpp>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>

#if defined(__linux__)
#include <sys/resource.h>
#include <sys/syscall.h>
#endif
#include <sys/stat.h>
#include <unistd.h>

#include "../server/host.hpp"
#include "../server/session.hpp"
#include "../server/surroundings.hpp"

extern char** environ;

namespace {

/// Whoever is typing waits for this loop, and it runs for microseconds at a
/// time: ask for a short slice, which the scheduler starts sooner (Linux
/// 6.12; an older one ignores it). Its share of a busy machine is the same,
/// so nothing else pays. Measured against realtime priority with
/// `i4-conform --race` beside a compile: keys as quick at the 99th
/// percentile, and layouts and new windows nearly twice as quick at the
/// median. Programs i4d starts, and its worker threads, do not inherit it.
void run_soon() {
#if defined(__linux__) && defined(SYS_sched_setattr)
    // <sched.h> has this from glibc 2.41 on.
    struct {
        std::uint32_t size = 48, policy = 0;  // SCHED_OTHER
        std::uint64_t flags = 0x01;           // SCHED_FLAG_RESET_ON_FORK
        std::int32_t nice = 0;
        std::uint32_t priority = 0;
        std::uint64_t runtime = 100'000, deadline = 0, period = 0;  // the slice, in ns: the shortest there is
    } attr;
    attr.nice = ::getpriority(PRIO_PROCESS, 0);
    (void)::syscall(SYS_sched_setattr, 0, &attr, 0);
#endif
}

}  // namespace

int main(int argc, char** argv) {
    using namespace i4;
    const char* runtime = std::getenv("XDG_RUNTIME_DIR");
    if (runtime == nullptr) {
        std::fprintf(stderr, "i4d: XDG_RUNTIME_DIR is not set\n");
        return 1;
    }
    std::string socket = "wayland-i4", peers, link = std::string(runtime) + "/i4-link", layout = "us", remote, peers_remote,
                key_path = transport::default_key_path();
    int width = 1920, height = 1080;
    for (int i = 1; i + 1 < argc; ++i) {
        const std::string_view a = argv[i];
        if (a == "--socket") socket = argv[++i];
        else if (a == "--peers") peers = argv[++i];
        else if (a == "--link") link = argv[++i];
        else if (a == "--remote") remote = argv[++i];
        else if (a == "--peers-remote") peers_remote = argv[++i];
        else if (a == "--key") key_path = argv[++i];
        else if (a == "--layout") layout = argv[++i];
        else if (a == "--output") std::sscanf(argv[++i], "%dx%d", &width, &height);
    }
    if (peers.empty()) peers = "i4-peers." + socket;

    transport::Key key{};
    if (!remote.empty() || !peers_remote.empty()) {
        auto k = transport::load_key(key_path, true);
        if (!k) {
            std::fprintf(stderr, "i4d: cannot read or create the pairing key %s\n", key_path.c_str());
            return 1;
        }
        key = *k;
    }

    auto listener = transport::Channel::listen(link);
    if (!listener) {
        std::fprintf(stderr, "i4d: cannot listen on %s\n", link.c_str());
        return 1;
    }
    const std::string app_log = std::string(runtime) + "/i4-apps.log";
    auto environment = server::environment(environ, socket);
    if (server::inside_another(environ, socket)) {
        server::own_profiles(environment, socket);
        if (!server::start_bus(environment, runtime, socket, app_log))
            std::fprintf(stderr, "i4d: no D-Bus session bus of its own (is dbus-daemon installed?): "
                                 "programs the desktop has open may open there\n");
    }
    server::Host host({.keyboard_layout = layout,
                       .output = wm::OutputInfo{"i4-0", {0, 0, width, height}},
                       .environment = std::move(environment),
                       .app_log = app_log,
                       .remote = remote,
                       .peers_remote = peers_remote,
                       .remote_key = key},
                      std::move(*listener));
    if (!host.display().add_socket(socket)) {
        std::fprintf(stderr, "i4d: cannot listen on %s\n", socket.c_str());
        return 1;
    }
    // The mode is the check: whoever may open it may start programs here.
    if (!host.peers().add_socket(peers) || ::chmod((std::string(runtime) + "/" + peers).c_str(), 0600) != 0) {
        std::fprintf(stderr, "i4d: cannot listen on %s\n", peers.c_str());
        return 1;
    }
    std::printf("i4d: WAYLAND_DISPLAY=%s  peers %s  link %s%s%s  output %dx%d\n     apps log to %s/i4-apps.log\n", socket.c_str(),
                peers.c_str(), link.c_str(), remote.empty() ? "" : "  remote ", remote.c_str(), width, height, runtime);
    if (!remote.empty())
        std::printf("     remote heads need the pairing key (%s):\n       i4-head --link tcp:THIS-HOST:PORT --key %s\n",
                    key_path.c_str(), transport::key_hex(key).c_str());
    if (!peers_remote.empty())
        std::printf("     peers across a network: %s, with the pairing key in %s\n", peers_remote.c_str(), key_path.c_str());
    std::fflush(stdout);
    run_soon();
    return jaal::run<server::Session>(host);
}
