// src/app/head.cpp — i4-head: attach a mayag window to a session.
//
//   i4-head [--link PATH | --link tcp:HOST:PORT | --peers [NAME | tcp:HOST:PORT]] [--key HEX|FILE] [--super] [--terminal CMD]
//
// --peers attaches over the four roles (protocols/i4/) to the session on
// this machine named, or the only one, or one on another machine (i4d
// --peers-remote tcp::PORT): i4-head is then its window manager.
//
// --link tcp:HOST:PORT attaches to a session on another machine (i4d
// --remote tcp::PORT); frames arrive as compressed changed tiles.
//
// $mod+d opens the launcher: the session's apps, fuzzy-searched.
//
// --desktop is an ordinary desktop instead of i3 (head/desktop.hpp): title
// bars, a panel, windows that overlap. It is over the four roles, so --peers
// is meant if it is not said; and $mod is Super, for Alt+arrows and the like
// are applications' own there.
//
// $mod is Alt by default, so a head running inside another compositor does
// not fight its Super bindings; --super for a head that owns the screen.

#include <cstdio>
#include <cstdlib>
#include <string>

#include "../head/desktop.hpp"
#include "../head/head.hpp"
#include "../head/host.hpp"
#include "native_mode.hpp"
#include "peers.hpp"

#include <unistd.h>

namespace {

/// $mod+Return's terminal, and what terminal apps from the launcher run in:
/// $TERMINAL, else the first of the usual ones on $PATH. (Both run on the
/// session's machine: across a network its own $TERMINAL is meant instead.)
std::string find_terminal() {
    if (const char* t = std::getenv("TERMINAL"); t && *t) return t;
    const std::string dirs = std::getenv("PATH") ? std::getenv("PATH") : "/usr/bin";
    for (const char* name : {"foot", "kitty", "alacritty", "wezterm", "ghostty", "konsole", "gnome-terminal"})
        for (std::size_t at = 0; at <= dirs.size();) {
            const auto c = dirs.find(':', at);
            const auto dir = dirs.substr(at, c == std::string::npos ? std::string::npos : c - at);
            if (::access((dir + "/" + name).c_str(), X_OK) == 0) return name;
            at = c == std::string::npos ? dirs.size() + 1 : c + 1;
        }
    return "foot";
}

}  // namespace

int main(int argc, char** argv) {
    using namespace i4;
    const char* runtime = std::getenv("XDG_RUNTIME_DIR");
    std::string path = std::string(runtime ? runtime : "/tmp") + "/i4-link";
    std::string key_arg;
    std::optional<std::string> peers;
    // Present each frame the moment it is drawn (no wait for vblank; the
    // host compositor may tear it in): the lowest latency there is. On by
    // default; --vsync or I4_VSYNC=1 for tear-free frames.
    bool vsync = false;
    // Fullscreen + no vsync: the host compositor scans the head's buffer out
    // directly and may flip it mid-frame (Hyprland: an `immediate` window
    // rule); its compositing pass and a whole refresh drop out of the path.
    bool fullscreen = std::getenv("I4_FULLSCREEN") != nullptr;
    // --native (macOS): fullscreen in the panel's native 2x mode, so frames
    // skip WindowServer's scaling composite (one refresh) and are pixel-exact.
    // The default whenever the head is fullscreen; --scaled (I4_SCALED=1)
    // keeps the user's scaled mode (more space, one refresh slower).
    bool native_mode = std::getenv("I4_NATIVE") != nullptr;
    bool scaled = std::getenv("I4_SCALED") != nullptr;
    bool desktop = false;
    if (const char* v = std::getenv("I4_VSYNC"); v && *v) vsync = *v != '0';
    std::string terminal;
    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        if (a == "--super") head::options.mod = wm::Mod::super;
        else if (a == "--desktop") desktop = true;
        else if (a == "--link" && i + 1 < argc) path = argv[++i];
        else if (a == "--peers") peers = i + 1 < argc && argv[i + 1][0] != '-' ? argv[++i] : "";
        else if (a == "--key" && i + 1 < argc) key_arg = argv[++i];
        else if (a == "--terminal" && i + 1 < argc) terminal = argv[++i];
        else if (a == "--vsync") vsync = true;
        else if (a == "--fullscreen") fullscreen = true;
        else if (a == "--native") native_mode = fullscreen = true;
        else if (a == "--scaled") scaled = true;
        else if (a == "--immediate") vsync = false;
    }
    if (desktop) {
        head::options.mod = wm::Mod::super;
        if (!peers) peers = "";
    }

    // Across a network the link is encrypted, with the session's pairing
    // key: --key HEX, or --key FILE, or $I4_KEY, or ~/.config/i4/remote.key.
    std::optional<transport::Key> key;
    const bool remote = transport::Channel::is_tcp(peers ? *peers : path);
    if (remote && !(key = app::find_key("i4-head", key_arg))) return 1;
    head::options.terminal = !terminal.empty() ? terminal : peers && remote ? "${TERMINAL:-foot}" : find_terminal();
    std::unique_ptr<transport::Channel> link;
    std::unique_ptr<head::Peer> peer;
#if defined(I4_HEAD_PEERS)
    if (peers) {
        const auto address = app::find_peers("i4-head", runtime ? runtime : "/tmp", *peers);
        if (!address) return 1;
        peer = head::Peer::connect(*address, key ? &*key : nullptr);
        if (!peer) {
            std::fprintf(stderr, "i4-head: no session at %s%s\n", address->c_str(), remote ? ", or it refused this key" : "");
            return 1;
        }
    }
#else
    if (peers) {
        std::fprintf(stderr, "i4-head: --peers is for a session on this machine, and this system has none\n");
        return 1;
    }
#endif
    if (!peer) {
        auto made = transport::Channel::connect(path, key ? &*key : nullptr);
        if (!made) {
            if (key && made.error() == transport::ChannelError::io)
                std::fprintf(stderr, "i4-head: the session at %s refused this key (wrong pairing key?)\n", path.c_str());
            else
                std::fprintf(stderr, "i4-head: no session at %s (start i4d first)\n", path.c_str());
            return 1;
        }
        link = std::make_unique<transport::Channel>(std::move(*made));
    }

    mayag::AppConfig cfg;
#if defined(__APPLE__)
    if ((native_mode || fullscreen) && !scaled) {
        fullscreen = true;
        (void)app::use_native_display_mode();
    }
#else
    (void)native_mode;
    (void)scaled;
#endif
    cfg.title = "i4";
    cfg.size = {1280, 800};
    cfg.vsync = vsync;
    auto opened = mayag::platform::Native::open(mayag::detail::window_config(cfg));
    if (!opened) {
        std::fprintf(stderr, "i4-head: could not open a window\n");
        return 1;
    }
    auto window = std::move(*opened);
    if (fullscreen) {
        // Through a template, so the check is on the type (not every
        // platform's window can go fullscreen).
        const bool ok = [](auto& w) {
            if constexpr (requires { w.set_fullscreen(true); }) {
                w.set_fullscreen(true);
                return true;
            } else {
                return false;
            }
        }(window);
        if (!ok) std::fprintf(stderr, "i4-head: this platform's window cannot go fullscreen yet\n");
    }
    if (cfg.fonts == nullptr) cfg.fonts = mayag::typo::system::default_stack();

    jaal::run_options opt;
    opt.kernel = mayag::detail::kernel_options(cfg);
    head::options.peers = !link;
    if (remote) remote::warm_up();
    // I4_NO_DMABUF=1 forces the shm path (for comparison). Across a network
    // nothing can be imported: clients render to shm, i4d sends tiles.
    head::options.zero_copy = std::getenv("I4_NO_DMABUF") == nullptr && !remote;
    head::options.remote = remote;
    if (desktop) {
        head::Host<head::Desktop, mayag::platform::Native> host{window, std::move(cfg), std::move(peer)};
        return jaal::run<head::Desktop>(host, std::move(opt));
    }
    using Host = head::Host<head::Head, mayag::platform::Native>;
    auto host = peer ? Host{window, std::move(cfg), std::move(peer)} : Host{window, std::move(cfg), std::move(*link)};
    // Across a network, frames come by datagram (UDP, the same port): a lost
    // packet never stalls the next frame. I4_TCP_ONLY=1 keeps them on TCP.
    if (link && key && std::getenv("I4_TCP_ONLY") == nullptr)
        if (auto u = transport::DatagramSocket::connect(path)) host.use_datagrams(std::move(*u));
    return jaal::run<head::Head>(host, std::move(opt));
}
