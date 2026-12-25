// src/app/conform.cpp — i4-conform: does this build keep the link's promises?
//
//   i4-conform --latency [--peers] [--keys N] [--net local,remote,lan,wifi,mobile] [--draw-us N]
//                        [--check] [--i4d PATH] [--keep]
//   i4-conform --encode WxH [--keys N]
//   i4-conform --control [--i4d PATH] [--keep]
//   i4-conform --input [--across] [--i4d PATH] [--keep]
//   i4-conform --presenter [--across] [--i4d PATH] [--keep]
//   i4-conform --manager [--across] [--i4d PATH] [--keep]
//   i4-conform --wm [--across] [--i4d PATH] [--keep]
//   i4-conform --race [--keys N] [--windows N] [--i4d PATH] [--keep]
//
// --across: the peer is not on this machine. It connects to i4d's
// --peers-remote port and speaks in lanes (protocols/i4/README.md).
//
// Starts a real i4d on private sockets, an app that answers every key with
// a frame (conform_echo.cpp), and a head with no screen (conform_head.cpp),
// then types. Each link named by --net is tried in turn: `local` is the
// socket on this machine; `remote` is i4d's network port, directly; the
// others are that port reached through a simulated path (conform_net.cpp).
//
// For every key it reports the time from sending it to holding the frame
// that answers it, and how much of that is i4's: what is left after the
// path's own round trip and the app's drawing time. docs/DESIGN.md promises
// that share is at most 2 ms at the median and one refresh at the 99th
// percentile; --check makes breaking the promise a failure.
//
// It always fails when a frame's `input` is incoherent, or a key goes
// unanswered on a link that loses nothing.
//
// --control starts the same i4d and speaks i4_control_v1 to it as a peer
// (conform_control.cpp): every request, every answer the protocol promises.
// --input does the same for i4_input_v1, with an application beside the
// peer to say what it was told (conform_input.cpp); --presenter for
// i4_presenter_v1, with an application of known pixels (conform_presenter.cpp);
// --manager for i4_manager_v1 (conform_manager.cpp). --wm runs the i4-wm
// beside i4d and checks that it does manage (conform_wm.cpp).
//
// --race asks the same work of i4d and of a headless sway, in turns, and
// fails where sway's median is the lower (conform_race.cpp).

#include <fcntl.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string_view>

#include <i4/wl/connection.hpp>

#include "../remote/tiles.hpp"
#include "../transport/carrier.hpp"
#include "conform.hpp"

namespace {

using namespace i4;
using namespace i4::conform;
using Clock = std::chrono::steady_clock;

/// The links a head meets. Delay and jitter are one way. `remote` is i4d's
/// network port with no path at all: what the network code itself costs, and
/// (against `lan`) what the simulated path costs beyond its set delay.
const Net kNets[] = {
    {"local", 0, 0, 0},
    {"remote", 0, 0, 0},
    {"lan", 0.25, 0.1, 0},
    {"wifi", 2, 3, 0.01},
    {"mobile", 30, 15, 0.02},
};

constexpr double kMedianBudget = 2.0;   // ms i4 may add at the median
constexpr double kRefresh = 1000.0 / 60;  // ms: one refresh, the budget at the 99th percentile

struct Child {
    pid_t pid = -1;
    ~Child() {
        if (pid <= 0) return;
        ::kill(pid, SIGTERM);
        for (int i = 0; i < 200; ++i) {
            if (::waitpid(pid, nullptr, WNOHANG) != 0) return;
            ::usleep(5000);
        }
        ::kill(pid, SIGKILL);
        ::waitpid(pid, nullptr, 0);
    }
    [[nodiscard]] bool running() const { return pid > 0 && ::waitpid(pid, nullptr, WNOHANG) == 0; }
};

/// In the child: die with the parent, and say everything to `log`.
void child_setup(const std::string& log) {
    ::prctl(PR_SET_PDEATHSIG, SIGKILL);
    const int fd = ::open(log.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd >= 0) {
        ::dup2(fd, 1);
        ::dup2(fd, 2);
    }
    const int null = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (null >= 0) ::dup2(null, 0);
}

void print_file(const std::string& path) {
    if (std::FILE* f = std::fopen(path.c_str(), "r")) {
        char line[512];
        while (std::fgets(line, sizeof(line), f) != nullptr) std::fprintf(stderr, "    %s", line);
        std::fclose(f);
    }
}

bool is_socket(const std::string& path) {
    struct stat st{};
    return ::stat(path.c_str(), &st) == 0 && S_ISSOCK(st.st_mode);
}

std::string beside_me(const char* name) {
    std::error_code ec;
    const auto self = std::filesystem::read_symlink("/proc/self/exe", ec);
    return ec ? std::string(name) : (self.parent_path() / name).string();
}

double at(const std::vector<double>& sorted, double q) {
    if (sorted.empty()) return 0;
    return sorted[std::min(sorted.size() - 1, static_cast<std::size_t>(q * static_cast<double>(sorted.size())))];
}

/// --encode: what one typed letter costs the encoder for a head across a
/// network, in CPU time (so a busy machine does not change the answer): a
/// WxH window of which one 64x64 tile changed. Twice: told what the client
/// damaged (what i4d does), and not told (every row read).
int encode_cost(int width, int height, int frames) {
    const auto cpu = [] {
        timespec t{};
        ::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
        return static_cast<double>(t.tv_sec) * 1e6 + static_cast<double>(t.tv_nsec) / 1e3;
    };
    std::vector<std::byte> frame(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4);
    // Not a flat colour: text on a background, roughly (every row differs).
    std::uint32_t x = 1;
    for (auto& b : frame) b = static_cast<std::byte>((x = x * 1664525u + 1013904223u) >> 28);
    const auto side = std::min({64, width, height});
    const std::vector<remote::Rect> letter = {{0, 0, side, side}};
    for (const bool told : {true, false}) {
        remote::Canvas shadow;
        remote::Source src{frame, width, height, 0, width * 4, false};
        if (!remote::encode(shadow, src)) return 2;
        if (told) src.damage = letter;
        std::vector<double> us;
        std::size_t bytes = 0;
        for (int i = 0; i < frames; ++i) {
            for (int y = 0; y < side; ++y)
                for (int k = 0; k < side * 4; ++k)
                    frame[static_cast<std::size_t>(y) * static_cast<std::size_t>(width) * 4 + static_cast<std::size_t>(k)] =
                        static_cast<std::byte>((x = x * 1664525u + 1013904223u) >> 24);
            const auto t0 = cpu();
            const auto e = remote::encode(shadow, src);
            us.push_back(cpu() - t0);
            if (!e || e->tiles.size() != 1) {
                std::fprintf(stderr, "i4-conform: the encoder sent %zu tiles for one changed tile\n", e ? e->tiles.size() : 0);
                return 1;
            }
            bytes += e->data.size();
        }
        std::ranges::sort(us);
        std::printf("i4-conform --encode: %dx%d, one tile changed, %s: %.0f us of CPU at p50, %.0f at p99; %zu bytes a frame\n",
                    width, height, told ? "damage known" : "every row read", at(us, 0.5), at(us, 0.99),
                    bytes / static_cast<std::size_t>(frames));
    }
    return 0;
}

/// A real i4d on private sockets, in a directory of its own (which is this
/// process's XDG_RUNTIME_DIR from then on). Its machine has one launchable
/// application, whatever this one has installed.
struct Daemon {
    struct Tidy {
        std::string dir;
        bool keep = false;
        ~Tidy() {
            std::error_code ec;
            if (!keep) std::filesystem::remove_all(dir, ec);
        }
    } tidy;  // first: removed last, after i4d is gone
    std::string dir, link, remote, key_path;
    std::uint16_t port = 0;
    std::string peers_remote;
    transport::Key key{};
    Child server;

    [[nodiscard]] Peers peers(bool across) const;
};

constexpr const char* kDisplay = "wayland-conform";

Peers Daemon::peers(bool across) const {
    return across ? Peers{peers_remote, &key} : Peers{std::string{"i4-peers."} + kDisplay};
}

/// `local`: no head or peer can come over a network (it loads what they need).
std::unique_ptr<Daemon> start(const std::string& i4d, bool keep, bool local = false) {
    char tmpl[] = "/tmp/i4-conform-XXXXXX";
    const char* made = ::mkdtemp(tmpl);
    if (made == nullptr) {
        std::fprintf(stderr, "i4-conform: cannot make a directory in /tmp\n");
        return nullptr;
    }
    auto d = std::make_unique<Daemon>();
    d->tidy.dir = made;
    d->tidy.keep = keep;
    d->dir = made;
    const auto& dir = d->dir;
    ::setenv("XDG_RUNTIME_DIR", dir.c_str(), 1);
    ::setenv("WAYLAND_DISPLAY", kDisplay, 1);
    ::unsetenv("WAYLAND_SOCKET");
    // What can be launched there: exactly this.
    std::error_code ec;
    std::filesystem::create_directories(dir + "/data/applications", ec);
    std::filesystem::create_directories(dir + "/none", ec);
    std::ofstream(dir + "/data/applications/org.i4.conform.desktop")
        << "[Desktop Entry]\nType=Application\nName=Conform\nComment=A program for i4-conform\nExec=true %U\n";
    ::setenv("XDG_DATA_HOME", (dir + "/data").c_str(), 1);
    ::setenv("XDG_DATA_DIRS", (dir + "/none").c_str(), 1);

    d->link = dir + "/link";
    d->key_path = dir + "/key";
    d->port = free_port();
    if (d->port == 0) {
        std::fprintf(stderr, "i4-conform: no free port on 127.0.0.1\n");
        return nullptr;
    }
    d->remote = "tcp:127.0.0.1:" + std::to_string(d->port);
    std::uint16_t peers_port = free_port();
    for (int i = 0; i < 20 && peers_port == d->port; ++i) peers_port = free_port();
    d->peers_remote = "tcp:127.0.0.1:" + std::to_string(peers_port);

    d->server.pid = ::fork();
    if (d->server.pid == 0) {
        child_setup(dir + "/i4d.log");
        if (local)
            ::execl(i4d.c_str(), "i4d", "--socket", kDisplay, "--link", d->link.c_str(), "--output", "1920x1080",
                    static_cast<char*>(nullptr));
        else
            ::execl(i4d.c_str(), "i4d", "--socket", kDisplay, "--link", d->link.c_str(), "--remote", d->remote.c_str(),
                    "--peers-remote", d->peers_remote.c_str(), "--key", d->key_path.c_str(), "--output", "800x600",
                    static_cast<char*>(nullptr));
        std::perror(i4d.c_str());
        std::_Exit(127);
    }
    const auto up_by = Clock::now() + std::chrono::seconds(10);
    while (!(is_socket(d->link) && is_socket(dir + "/" + kDisplay) && is_socket(dir + "/i4-peers." + kDisplay) &&
             (local || transport::load_key(d->key_path, false)))) {
        if (!d->server.running() || Clock::now() > up_by) {
            std::fprintf(stderr, "i4-conform: %s did not start:\n", i4d.c_str());
            print_file(dir + "/i4d.log");
            return nullptr;
        }
        ::usleep(2000);
    }
    if (!local) d->key = *transport::load_key(d->key_path, false);
    return d;
}

int latency(int keys, const std::string& which, std::chrono::microseconds draw, bool check, bool peers, const std::string& i4d, bool keep) {
    const auto daemon = start(i4d, keep);
    if (!daemon) return 2;
    const auto& dir = daemon->dir;
    const auto& link = daemon->link;
    const auto& remote = daemon->remote;
    const auto& key = daemon->key;
    const auto& server = daemon->server;
    const auto port = peers ? static_cast<std::uint16_t>(std::stoi(daemon->peers_remote.substr(daemon->peers_remote.rfind(':') + 1))) : daemon->port;

    Child app;
    app.pid = ::fork();
    if (app.pid == 0) {
        child_setup(dir + "/echo.log");
        echo_client(draw);
    }

    Typing typing;
    typing.keys = keys;
    const double draw_ms = static_cast<double>(draw.count()) / 1000.0;
    std::printf("i4-conform --latency%s: %d keys a link, the app draws in %.2f ms\n"
                "a key sent to the frame that answers it (ms); \"i4\" is what is left after the path and the app\n\n"
                "%-7s %6s %6s %5s | %7s %7s %7s %7s | %7s %7s | %s\n",
                peers ? " --peers" : "", keys, draw_ms, "link", "delay", "jitter", "loss", "p50", "p90", "p99", "max", "i4 p50", "i4 p99", "");
    int failed = 0;
    for (const auto& net : kNets) {
        if (which.find(net.name) == std::string::npos) continue;
        Measured m;
        std::uint64_t datagrams = 0, dropped = 0;
        if (net.name == "local") {
            m = peers ? measure(daemon->peers(false), typing) : measure(link, nullptr, typing);
        } else if (net.name == "remote") {
            m = peers ? measure(daemon->peers(true), typing) : measure(remote, &key, typing);
        } else {
            Netsim sim{port, net};
            if (!sim.ok()) {
                std::fprintf(stderr, "i4-conform: cannot simulate %s: no port\n", net.name.c_str());
                return 2;
            }
            const auto by = "tcp:127.0.0.1:" + std::to_string(sim.port());
            m = peers ? measure(Peers{by, &key}, typing) : measure(by, &key, typing);
            datagrams = sim.datagrams();
            dropped = sim.dropped();
        }
        if (!m.error.empty() || m.ms.empty()) {
            std::printf("%-7s %s\n", net.name.c_str(), m.error.empty() ? "no key was answered" : m.error.c_str());
            ++failed;
            if (!server.running()) {
                std::fprintf(stderr, "i4-conform: i4d died:\n");
                print_file(dir + "/i4d.log");
                return 1;
            }
            continue;
        }
        auto v = m.ms;
        std::ranges::sort(v);
        const double p50 = at(v, 0.5), p90 = at(v, 0.9), p99 = at(v, 0.99);
        const double own50 = p50 - net.round_trip_p50() - draw_ms, own99 = p99 - net.round_trip_p99() - draw_ms;
        std::string notes;
        const auto note = [&](const std::string& s) { notes += (notes.empty() ? "" : ", ") + s; };
        if (m.by_datagram > 0) note(std::to_string(m.by_datagram) + " frames by datagram");
        if (dropped > 0) note(std::to_string(dropped) + " of " + std::to_string(datagrams) + " datagrams lost");
        if (m.refreshes > 0) note(std::to_string(m.refreshes) + " refresh asked");
        bool bad = false;
        if (m.incoherent > 0) {
            note(std::to_string(m.incoherent) + " frames with incoherent input: FAIL");
            bad = true;
        }
        if (m.unanswered > 0) {
            note(std::to_string(m.unanswered) + " keys unanswered" + (net.loss == 0 ? ": FAIL" : ""));
            bad = bad || net.loss == 0;
        }
        if (check && own50 > kMedianBudget) {
            note("median over budget: FAIL");
            bad = true;
        }
        if (check && own99 > kRefresh) {
            note("99th percentile over a refresh: FAIL");
            bad = true;
        }
        if (bad) ++failed;
        std::printf("%-7s %6.2f %6.2f %4.0f%% | %7.2f %7.2f %7.2f %7.2f | %+7.2f %+7.2f | %s\n", net.name.c_str(), net.delay_ms,
                    net.jitter_ms, net.loss * 100, p50, p90, p99, v.back(), own50, own99, notes.c_str());
        std::fflush(stdout);
    }
    std::printf("\nbudget for i4: %.1f ms at p50, %.1f ms (one refresh) at p99%s\n"
                "the path is counted as one packet each way; below zero, the second copy of a key or a frame beat it\n",
                kMedianBudget, kRefresh, check ? "" : "; not enforced (--check)");
    if (keep) std::printf("logs kept in %s\n", dir.c_str());
    return failed == 0 ? 0 : 1;
}

}  // namespace

std::unique_ptr<wl::Connection> i4::conform::dial(const Peers& peers, transport::NetworkCarrier** link) {
    if (!peers.across()) {
        wl::Error err;
        auto conn = wl::Connection::connect(err, peers.address.c_str());
        if (!conn) std::fprintf(stderr, "i4-conform: %s: %s\n", peers.address.c_str(), err.what.c_str());
        return conn;
    }
    auto carrier = transport::NetworkCarrier::connect(peers.address, *peers.key);
    if (!carrier) {
        std::fprintf(stderr, "i4-conform: %s: cannot connect\n", peers.address.c_str());
        return nullptr;
    }
    if (link) *link = carrier->get();
    return wl::Connection::adopt(std::move(*carrier));
}

int main(int argc, char** argv) {
    bool want_latency = false, want_control = false, want_input = false, want_presenter = false, want_manager = false, want_wm = false, want_race = false, across = false,
         check = false, keep = false, over_peers = false;
    int keys = 200, enc_w = 0, enc_h = 0, windows = 8;
    long draw_us = 0;
    std::string which = "local,remote,lan,wifi,mobile", i4d = beside_me("i4d");
    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        if (a == "--latency") want_latency = true;
        else if (a == "--peers") over_peers = true;
        else if (a == "--control") want_control = true;
        else if (a == "--input") want_input = true;
        else if (a == "--presenter") want_presenter = true;
        else if (a == "--manager") want_manager = true;
        else if (a == "--wm") want_wm = true;
        else if (a == "--race") want_race = true;
        else if (a == "--across") across = true;
        else if (a == "--check") check = true;
        else if (a == "--keep") keep = true;
        else if (a == "--keys" && i + 1 < argc) keys = std::max(1, std::atoi(argv[++i]));
        else if (a == "--windows" && i + 1 < argc) windows = std::max(2, std::atoi(argv[++i]));
        else if (a == "--net" && i + 1 < argc) which = argv[++i];
        else if (a == "--draw-us" && i + 1 < argc) draw_us = std::max(0L, std::atol(argv[++i]));
        else if (a == "--i4d" && i + 1 < argc) i4d = argv[++i];
        else if (a == "--encode" && i + 1 < argc) std::sscanf(argv[++i], "%dx%d", &enc_w, &enc_h);
    }
    if (enc_w > 0 && enc_h > 0) return encode_cost(enc_w, enc_h, std::min(keys, 500));
    if (!want_latency && !want_control && !want_input && !want_presenter && !want_manager && !want_wm && !want_race) {
        std::fprintf(stderr, "usage: i4-conform --latency [--peers] [--keys N] [--net local,remote,lan,wifi,mobile] [--draw-us N] [--check] "
                             "[--i4d PATH] [--keep]\n       i4-conform --encode WxH [--keys N]\n"
                             "       i4-conform --control [--i4d PATH] [--keep]\n       i4-conform --input [--across] [--i4d PATH] [--keep]\n"
                             "       i4-conform --presenter [--across] [--i4d PATH] [--keep]\n"
                             "       i4-conform --manager [--across] [--i4d PATH] [--keep]\n"
                             "       i4-conform --wm [--across] [--i4d PATH] [--keep]\n"
                             "       i4-conform --race [--keys N] [--windows N] [--i4d PATH] [--keep]\n");
        return 2;
    }
    ::signal(SIGPIPE, SIG_IGN);
    if (want_control) {
        const auto daemon = start(i4d, keep);
        if (!daemon) return 2;
        // i4-watch, where i4d is (a build tree, or an install).
        std::error_code ec;
        auto watch = (std::filesystem::path(i4d).parent_path() / "i4-watch").string();
        if (!std::filesystem::exists(watch, ec)) watch.clear();
        const int r = control(kDisplay, watch);
        if (r != 0) print_file(daemon->dir + "/i4d.log");
        if (keep) std::printf("logs kept in %s\n", daemon->dir.c_str());
        if (r != 0) return r;
    }
    if (want_input) {
        const auto daemon = start(i4d, keep);
        if (!daemon) return 2;
        const int r = input(kDisplay, daemon->peers(across));
        if (r != 0) print_file(daemon->dir + "/i4d.log");
        if (keep) std::printf("logs kept in %s\n", daemon->dir.c_str());
        if (r != 0) return r;
    }
    if (want_presenter) {
        const auto daemon = start(i4d, keep);
        if (!daemon) return 2;
        const int r = presenter(kDisplay, daemon->peers(across));
        if (r != 0) print_file(daemon->dir + "/i4d.log");
        if (keep) std::printf("logs kept in %s\n", daemon->dir.c_str());
        if (r != 0) return r;
    }
    if (want_manager) {
        const auto daemon = start(i4d, keep);
        if (!daemon) return 2;
        const int r = manage(kDisplay, daemon->peers(across));
        if (r != 0) print_file(daemon->dir + "/i4d.log");
        if (keep) std::printf("logs kept in %s\n", daemon->dir.c_str());
        if (r != 0) return r;
    }
    if (want_wm) {
        const auto daemon = start(i4d, keep);
        if (!daemon) return 2;
        const auto peers = daemon->peers(across);
        const auto program = (std::filesystem::path(i4d).parent_path() / "i4-wm").string();
        const int r = run_wm(kDisplay, peers, daemon->dir, [&]() -> std::shared_ptr<void> {
            auto child = std::make_shared<Child>();
            child->pid = ::fork();
            if (child->pid == 0) {
                child_setup(daemon->dir + "/i4-wm.log");
                ::execl(program.c_str(), "i4-wm", "--peers", peers.address.c_str(), "--key", daemon->key_path.c_str(),
                        static_cast<char*>(nullptr));
                std::perror(program.c_str());
                std::_Exit(127);
            }
            return child;
        });
        if (r != 0) {
            print_file(daemon->dir + "/i4d.log");
            print_file(daemon->dir + "/i4-wm.log");
        }
        if (keep) std::printf("logs kept in %s\n", daemon->dir.c_str());
        if (r != 0) return r;
    }
    if (want_race) {
        const auto daemon = start(i4d, keep, true);
        if (!daemon) return 2;
        const int r = race(kDisplay, daemon->peers(false), daemon->server.pid, daemon->link, daemon->dir, keys, windows);
        if (keep) std::printf("logs kept in %s\n", daemon->dir.c_str());
        if (r != 0) return r;
    }
    if (!want_latency) return 0;
    return latency(keys, which, std::chrono::microseconds(draw_us), check, over_peers, i4d, keep);
}
