// src/app/wm.cpp — i4-wm: i3, as a window manager peer of a session.
//
//   i4-wm [--peers NAME | --peers tcp:HOST:PORT [--key HEX|FILE]]
//         [--replace] [--super] [--terminal COMMAND]
//
// It manages when nobody does, and waits while somebody else does (an
// i4-head, whose own chords are answered where they are typed); --replace
// takes over at once. When it goes, the windows stay where they are, and the
// next one goes on from the same tree (manager/i3.hpp).
//
// The socket is found as i4-watch finds it. --super: $mod is Super, not Alt.
// --terminal is what $mod+Return starts, on the session's machine, by its
// shell: by default that machine's $TERMINAL, or foot.

#include <poll.h>
#include <signal.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <i4/wl/connection.hpp>

#include "../manager/i3.hpp"
#include "../transport/carrier.hpp"
#include "peers.hpp"

namespace {

using namespace i4;

std::unique_ptr<wl::Connection> dial(const std::string& peers, const std::string& key_arg) {
    if (!transport::Channel::is_tcp(peers)) {
        wl::Error err;
        auto conn = wl::Connection::connect(err, peers.c_str());
        if (!conn) std::fprintf(stderr, "i4-wm: no session at %s: %s\n", peers.c_str(), err.what.c_str());
        return conn;
    }
    std::optional<transport::Key> key;
    if (!key_arg.empty()) key = transport::parse_key(key_arg);
    if (!key) key = transport::load_key(key_arg.empty() ? transport::default_key_path() : key_arg, false);
    if (!key) {
        std::fprintf(stderr, "i4-wm: a session across a network needs its pairing key: --key HEX or --key FILE\n");
        return nullptr;
    }
    auto ch = transport::Channel::connect(peers, &*key);
    if (!ch) {
        std::fprintf(stderr, "i4-wm: no session at %s\n", peers.c_str());
        return nullptr;
    }
    return wl::Connection::adopt(std::make_unique<transport::ChannelCarrier>(std::move(*ch)));
}

}  // namespace

int main(int argc, char** argv) {
    std::string peers, key, terminal = "${TERMINAL:-foot}";
    wm::Mod mod = wm::Mod::alt;
    bool replace = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        if (a == "--replace") replace = true;
        else if (a == "--super") mod = wm::Mod::super;
        else if (a == "--peers" && i + 1 < argc) peers = argv[++i];
        else if (a == "--key" && i + 1 < argc) key = argv[++i];
        else if (a == "--terminal" && i + 1 < argc) terminal = argv[++i];
        else {
            std::fprintf(stderr, "usage: i4-wm [--peers NAME | --peers tcp:HOST:PORT [--key HEX|FILE]] [--replace] [--super] "
                                 "[--terminal COMMAND]\n");
            return 2;
        }
    }
    const char* runtime = std::getenv("XDG_RUNTIME_DIR");
    const auto address = app::find_peers("i4-wm", runtime ? runtime : "/tmp", peers);
    if (!address) return 1;
    ::signal(SIGPIPE, SIG_IGN);
    const auto conn = dial(*address, key);
    if (!conn) return 1;
    const auto wm = manager::I3::attach(*conn, {.bindings = wm::default_bindings(mod, terminal), .replace = replace});
    if (!wm) {
        std::fprintf(stderr, "i4-wm: %s is not an i4 session's (no i4_manager_v1)\n", address->c_str());
        return 1;
    }
    // A carrier has bytes of its own to send late, and says so to nobody:
    // look again soon.
    const int patience = transport::Channel::is_tcp(*address) ? 100 : -1;
    std::optional<bool> said;
    while (true) {
        conn->flush();
        pollfd p{conn->fd(), static_cast<short>(conn->pending_output_bytes() > 0 ? POLLIN | POLLOUT : POLLIN), 0};
        const int n = ::poll(&p, 1, patience);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 || ((p.revents & (POLLIN | POLLHUP | POLLERR)) != 0 && conn->ready() < 0) || conn->error()) break;
        if (const auto now = wm->manages(); now && said != now) {
            said = now;
            std::printf(*now ? "i4-wm: managing %s\n" : "i4-wm: waiting: %s is managed by another\n", address->c_str());
            std::fflush(stdout);
        }
    }
    std::fprintf(stderr, "i4-wm: session gone%s%s\n", conn->error() ? ": " : "", conn->error() ? conn->error().what.c_str() : "");
    return 1;
}
