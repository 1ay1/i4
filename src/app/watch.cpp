// src/app/watch.cpp — i4-watch: attach to a session as a head, or tell it.
//
//   i4-watch [--link PATH]                 print the tree on every change
//   i4-watch [--peers NAME] --run "CMDS"   i4-msg: run i3 commands, exit
//   i4-watch [--link PATH] --key CODE      type an evdev key into the focus
//
// The smallest real head: it says Hello, keeps a link::Replica of the
// session, and prints the workspaces in i3 notation each time the window
// manager changes. It acknowledges every frame it is sent (so the session's
// clients keep drawing) without drawing anything.
//
// --run is no head at all: it is a control peer (i4_control_v1, on the
// peers' socket), as any script or launcher is. It parses the commands HERE
// (a typo never reaches the session), tells them to the window manager,
// and prints what that says was wrong, or the tree once they are done.
// The socket is --peers, or the session's own if run inside one
// (i4-peers.$WAYLAND_DISPLAY), or the only i4-peers.* there is.
//
// A jaal program on a jaal host, like everything else in i4: the host owns
// the socket and turns packets into events; the program is pure.

#include <jaal/jaal.hpp>

#include <poll.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include <i4/wl/affine.hpp>
#include <i4/wl/proto/i4_control_v1.hpp>
#include <i4/wl/proto/wayland.hpp>
#include <i4/wl/registry.hpp>

#include "../transport/channel.hpp"
#include "../transport/sendable.hpp"
#include "i4/base/match.hpp"
#include "i4/link/predict.hpp"
#include "i4/link/protocol.hpp"
#include "i4/wm/arrange.hpp"

namespace {

using namespace i4;

// -- what the host and program say ------------------------------------------------

struct Heard { link::Down message; };
struct Lost {};
using Event = std::variant<Heard, Lost>;

struct Say { link::Up message; };
using do_say = jaal::pure_fx<Say, "watch.say">;
struct Print { std::string line; };
using do_print = jaal::pure_fx<Print, "watch.print">;

std::vector<std::uint32_t> g_keys;

// -- the program --------------------------------------------------------------------

struct Watch {
    struct Model {
        link::Replica replica;
        std::string last;
        /// --key: evdev codes to type into the focused window.
        std::vector<std::uint32_t> keys;
    };
    using Msg = Event;
    using Cmd = jaal::Cmd<Msg, do_say, do_print>;

    static Cmd init(Model& m) {
        m.keys = std::move(g_keys);
        return Say{link::Replica::hello()};
    }

    static Cmd update(Model& m, Heard h) {
        std::vector<Cmd> out;
        if (const auto* c = std::get_if<link::down::Content>(&h.message)) {
            // It reads no pixels: the buffer is the client's again at once.
            out.push_back(Say{link::up::Released{c->window, c->generation}});
            out.push_back(Say{link::up::Shown{c->window, c->generation}});
        }
        if (auto ok = m.replica.receive(h.message); !ok) {
            out.push_back(Print{"i4-watch: the session refused this head (another build?)"});
            out.push_back(Cmd::quit(1));
            return Cmd::batch(std::move(out));
        }
        if (!m.keys.empty() && m.replica.ready()) {
            // To the focused client, exactly as a head's keyboard would.
            for (auto code : m.keys) {
                out.push_back(Say{link::up::Key{code, true, {}}});
                out.push_back(Say{link::up::Key{code, false, {}}});
            }
            m.keys.clear();
            out.push_back(Cmd::quit(0));
            return Cmd::batch(std::move(out));
        }
        const auto& s = m.replica.shown();
        std::string line;
        for (const auto& [id, w] : s.workspaces) {
            const bool focused = s.focus && s.cons.at(*s.focus).workspace == id;
            line += (focused ? "[" : " ") + w.name + (focused ? "]" : " ") + " " + wm::shape(s, id) + "   ";
        }
        if (line != m.last) {
            m.last = line;
            out.push_back(Print{line});
        }
        return out.empty() ? Cmd::none() : Cmd::batch(std::move(out));
    }
    static Cmd update(Model&, Lost) {
        return Cmd::batch(Cmd{Print{"i4-watch: session gone"}}, Cmd::quit(0));
    }

    template <class E>
        requires requires(Model& m, E e) { update(m, std::move(e)); }
    static std::optional<Msg> on(const Model&, const E& e) {
        return Msg{e};
    }
};

// -- the host ---------------------------------------------------------------------------

class Host {
public:
    using event_type = Event;
    explicit Host(transport::Channel ch) : ch_(std::move(ch)) {}

    template <class Cx>
    void attach(Cx& cx) {
        if (auto r = cx.watch(ch_.fd(), jaal::interest::read, 1)) reg_.emplace(std::move(*r));
    }
    template <class Cx>
    void on_ready(Cx& cx, const jaal::readiness& r) {
        if (r.writable) (void)ch_.flush();
        auto packets = ch_.receive();
        if (!packets) {
            (void)cx.emit(Event{Lost{}});
            return;
        }
        for (auto& p : *packets)
            if (auto d = link::decode<link::Down>(p.bytes)) (void)cx.emit(Event{Heard{std::move(*d)}});
    }
    template <class K>
    void present(K&) {
        const bool want = ch_.wants_write();
        if (reg_ && want != writing_ && reg_->modify(want ? jaal::interest::read_write : jaal::interest::read))
            writing_ = want;
    }
    void release() { reg_.reset(); }

    void handle(const Say& s) { (void)ch_.send(link::encode(s.message)); }
    void handle(const Print& p) {
        std::printf("%s\n", p.line.c_str());
        std::fflush(stdout);
    }

private:
    transport::Channel ch_;
    std::optional<jaal::platform::native_reactor::registration> reg_;
    bool writing_ = false;
};

// -- --run: a control peer ---------------------------------------------------------------

/// The peers' socket to talk to: the one named, else this session's own
/// (when run by something the session started), else the only one there is.
std::optional<std::string> find_peers(const std::string& runtime, std::string named) {
    if (!named.empty()) return named;
    std::error_code ec;
    if (const char* d = std::getenv("WAYLAND_DISPLAY"); d && *d) {
        named = std::string("i4-peers.") + d;
        if (std::filesystem::is_socket(runtime + "/" + named, ec)) return named;
    }
    std::vector<std::string> found;
    for (const auto& e : std::filesystem::directory_iterator(runtime, ec)) {
        const auto name = e.path().filename().string();
        if (name.starts_with("i4-peers.") && !name.ends_with(".lock") && e.is_socket(ec)) found.push_back(name);
    }
    if (found.size() == 1) return found.front();
    std::fprintf(stderr, found.empty() ? "i4-watch: no session in %s\n" : "i4-watch: several sessions in %s: say which with --peers\n",
                 runtime.c_str());
    for (const auto& f : found) std::fprintf(stderr, "  --peers %s\n", f.c_str());
    return std::nullopt;
}

int run(const std::string& peers, std::string_view commands) {
    using namespace i4::wl;
    using C = proto::i4_control_v1;
    struct Core {
        using wl_display = proto::wl_display;
        using wl_registry = proto::wl_registry;
    };
    Error err;
    auto conn = Connection::connect(err, peers.c_str());
    if (!conn) {
        std::fprintf(stderr, "i4-watch: no session at %s: %s\n", peers.c_str(), err.what.c_str());
        return 1;
    }
    auto registry = Registry<Core>::discover(*conn, Proxy<proto::wl_display>{conn.get(), 1});
    auto bound = registry.bind<C, 1>();
    if (!bound) {
        std::fprintf(stderr, "i4-watch: %s is not an i4 session's (no i4_control_v1)\n", peers.c_str());
        return 1;
    }
    auto control = own(*bound);
    // 1: the commands. 2: the tree they left.
    std::optional<std::string> wrong, tree;
    bool untold = false;
    control.on<C::events::told>([&](std::uint32_t serial, std::span<const std::byte> body) {
        (serial == 1 ? wrong : tree) = std::string(reinterpret_cast<const char*>(body.data()), body.size());
    });
    control.on<C::events::untold>([&](std::uint32_t) { untold = true; });
    control.send<C::requests::tell>(1u, 0u, "command", std::as_bytes(std::span{commands}));
    control.send<C::requests::tell>(2u, 0u, "get_tree", std::span<const std::byte>{});
    conn->flush();
    const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!(wrong && tree) && !untold) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(by - std::chrono::steady_clock::now()).count();
        pollfd p{conn->fd(), POLLIN, 0};
        if (left <= 0 || ::poll(&p, 1, static_cast<int>(left)) <= 0 || conn->ready() < 0 || conn->error()) {
            std::fprintf(stderr, "i4-watch: the session did not answer\n");
            return 1;
        }
    }
    if (untold) {
        std::fprintf(stderr, "i4-watch: the session has no window manager to tell\n");
        return 1;
    }
    if (!wrong->empty()) {
        std::fprintf(stderr, "i4-watch: %s\n", wrong->c_str());
        return 1;
    }
    std::printf("%s\n", tree->c_str());
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    const char* runtime = std::getenv("XDG_RUNTIME_DIR");
    std::string path = std::string(runtime ? runtime : "/tmp") + "/i4-link", peers;
    std::optional<std::string> commands;
    for (int i = 1; i + 1 < argc; ++i) {
        const std::string_view a = argv[i];
        if (a == "--link") {
            path = argv[++i];
        } else if (a == "--peers") {
            peers = argv[++i];
        } else if (a == "--run") {
            commands = argv[++i];
            if (auto s = i4::wm::parse(*commands); !s) {
                std::fprintf(stderr, "i4-watch: at %zu: %s\n", s.error().offset, s.error().message.c_str());
                return 2;
            }
        } else if (a == "--key") {
            g_keys.push_back(static_cast<std::uint32_t>(std::strtoul(argv[++i], nullptr, 10)));
        }
    }
    if (commands) {
        const auto name = find_peers(runtime ? runtime : "/tmp", peers);
        return name ? run(*name, *commands) : 1;
    }
    auto ch = i4::transport::Channel::connect(path);
    if (!ch) {
        std::fprintf(stderr, "i4-watch: no session at %s\n", path.c_str());
        return 1;
    }
    Host host{std::move(*ch)};
    return jaal::run<Watch>(host);
}
