// src/app/conform_race.cpp — i4-conform's race: i4d and sway, the same work.
//
// One application (this process) with the same windows on both compositors,
// each asked for the same things in its own words, in turns, so whatever
// else the machine is doing falls on both alike. Every time is taken from
// asking to the application having been told, on this side of the sockets:
//
//   wire     wl_display.sync, answered: the event loop and nothing else
//   key      a key from a virtual keyboard, heard by the focused window
//   focus    "focus left", and the next window has the keyboard
//   layout   "layout splitv", and every window has its new size
//   open     a new window's first commit, to it having the keyboard
//   close    a window destroyed, to the next one having the keyboard
//
// and beside each the CPU time the server used for one of them, which a busy
// machine changes much less than it changes the time.
//
// sway runs on wlroots' headless backend with its software renderer, on
// private sockets, and never meets the session this is run in. It draws and
// i4d does not (a head does), so CPU per layout, open and close is not like
// for like: sway's includes its drawing. i4d has a head attached, which
// releases every frame at once. wire and key draw nothing on either side.

#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>

#include <i4/wl/affine.hpp>
#include <i4/wl/proto/i4_control_v1.hpp>
#include <i4/wl/proto/i4_input_v1.hpp>
#include <i4/wl/proto/virtual_keyboard_unstable_v1.hpp>
#include <i4/wl/proto/wayland.hpp>
#include <i4/wl/proto/xdg_shell.hpp>
#include <i4/wl/registry.hpp>
#include <i4/wl/shm.hpp>

#include "conform.hpp"
#include "i4/link/protocol.hpp"
#include "i4/link/wire.hpp"

namespace i4::conform {

namespace {
using namespace i4::wl;
using namespace i4::wl::proto;
using Clock = std::chrono::steady_clock;

struct Core {
    using wl_display = proto::wl_display;
    using wl_registry = proto::wl_registry;
};

constexpr std::uint32_t kKeyA = 30;
constexpr std::int32_t kMaxW = 1920, kMaxH = 1080;

// -- the application -----------------------------------------------------------

struct App {
    struct Window {
        Owned<wl_surface, 4> surface;
        Owned<xdg_surface, 1> xdg;
        Owned<xdg_toplevel, 1> toplevel;
        std::optional<Owned<wl_buffer, 1>> buffer{};
        std::int32_t want_w = 0, want_h = 0, w = 0, h = 0;
    };

    std::unique_ptr<Connection> conn;
    std::optional<Proxy<wl_compositor, 4>> compositor;
    std::optional<Proxy<wl_shm, 1>> shm;
    std::optional<Owned<xdg_wm_base, 1>> base;
    std::optional<Owned<wl_seat, 5>> seat;
    std::optional<Owned<wl_keyboard, 5>> keyboard;
    ShmPool mem;
    std::optional<Owned<wl_shm_pool, 1>> pool;
    std::vector<std::unique_ptr<Window>> windows;
    std::string keymap;
    long keys = 0, enters = 0, resized = 0, synced = 0;

    bool open(const std::string& display) {
        Error err;
        conn = Connection::connect(err, display.c_str());
        if (!conn) return false;
        auto globals = Registry<Core>::discover(*conn, Proxy<wl_display>{conn.get(), 1});
        compositor = globals.bind<wl_compositor, 4>();
        shm = globals.bind<wl_shm, 1>();
        auto wm = globals.bind<xdg_wm_base, 1>();
        auto s = globals.bind<wl_seat, 5>();
        if (!compositor || !shm || !wm || !s) return false;
        base.emplace(own(*wm));
        base->on<xdg_wm_base::events::ping>([this](std::uint32_t serial) { base->send<xdg_wm_base::requests::pong>(serial); });
        // One pool for every buffer, never written: nobody times drawing.
        mem = ShmPool::create(static_cast<std::size_t>(kMaxW) * kMaxH * 4);
        if (!mem) return false;
        pool.emplace(own(shm->send<wl_shm::requests::create_pool>(mem.fd(), static_cast<std::int32_t>(mem.size()))));
        seat.emplace(own(*s));
        keyboard.emplace(own(seat->send<wl_seat::requests::get_keyboard>()));
        keyboard->on<wl_keyboard::events::keymap>([this](wl_keyboard::keymap_format, BorrowedFd fd, std::uint32_t size) {
            if (fd.get() < 0) return;
            keymap.assign(size, '\0');
            const auto n = ::pread(fd.get(), keymap.data(), keymap.size(), 0);
            ::close(fd.get());
            keymap.resize(n > 0 ? static_cast<std::size_t>(n) : 0);
        });
        keyboard->on<wl_keyboard::events::enter>([this](std::uint32_t, auto, std::span<const std::byte>) { ++enters; });
        keyboard->on<wl_keyboard::events::key>([this](std::uint32_t, std::uint32_t, std::uint32_t, wl_keyboard::key_state) { ++keys; });
        return true;
    }

    /// A window, asked for: it draws whatever size it is told, at once.
    void add() {
        auto surface = own(compositor->send<wl_compositor::requests::create_surface>());
        auto xdg = own(base->send<xdg_wm_base::requests::get_xdg_surface>(surface.proxy()));
        auto toplevel = own(xdg.send<xdg_surface::requests::get_toplevel>());
        auto w = std::make_unique<Window>(Window{std::move(surface), std::move(xdg), std::move(toplevel)});
        auto* p = w.get();
        p->toplevel.send<xdg_toplevel::requests::set_app_id>("i4-race");
        p->toplevel.on<xdg_toplevel::events::configure>([p](std::int32_t width, std::int32_t height, std::span<const std::byte>) {
            p->want_w = std::clamp(width, 0, kMaxW);
            p->want_h = std::clamp(height, 0, kMaxH);
        });
        p->xdg.on<xdg_surface::events::configure>([this, p](std::uint32_t serial) {
            p->xdg.send<xdg_surface::requests::ack_configure>(serial);
            const auto width = p->want_w > 0 ? p->want_w : 640, height = p->want_h > 0 ? p->want_h : 480;
            if (width != p->w || height != p->h) {
                p->w = width;
                p->h = height;
                ++resized;
                p->buffer.reset();
                p->buffer.emplace(own(pool->send<wl_shm_pool::requests::create_buffer>(0, width, height, width * 4, wl_shm::format::xrgb8888)));
                p->surface.send<wl_surface::requests::attach>(p->buffer->ref(), 0, 0);
                p->surface.send<wl_surface::requests::damage_buffer>(0, 0, width, height);
            }
            p->surface.send<wl_surface::requests::commit>();
        });
        p->surface.send<wl_surface::requests::commit>();
        windows.push_back(std::move(w));
    }

    /// The newest window goes, role first, as the protocol wants it.
    void drop() {
        auto w = std::move(windows.back());
        windows.pop_back();
        w->toplevel.send<xdg_toplevel::requests::destroy>();
        w->xdg.send<xdg_surface::requests::destroy>();
        w->surface.send<wl_surface::requests::destroy>();
    }
};

// -- a head that shows everything at once ----------------------------------------

struct Screen {
    std::atomic<bool> stop{false};
    std::thread thread;

    explicit Screen(const std::string& link) {
        thread = std::thread([this, link] {
            auto ch = transport::Channel::connect(link, nullptr);
            if (!ch) return;
            (void)ch->send(link::encode(link::Up{link::up::Hello{link::protocol}}));
            (void)ch->send(link::encode(link::Up{link::up::Caps{}}));
            while (!stop) {
                pollfd p{ch->fd(), static_cast<short>(POLLIN | (ch->wants_write() ? POLLOUT : 0)), 0};
                if (::poll(&p, 1, 50) <= 0) continue;
                if ((p.revents & POLLOUT) != 0) (void)ch->flush();
                auto packets = ch->receive();
                if (!packets) return;
                for (auto& packet : *packets) {
                    auto d = link::decode<link::Down>(packet.bytes);
                    const auto* c = d ? std::get_if<link::down::Content>(&*d) : nullptr;
                    if (c == nullptr) continue;
                    (void)ch->send(link::encode(link::Up{link::up::Released{c->window, c->generation}}));
                    (void)ch->send(link::encode(link::Up{link::up::Shown{c->window, c->generation}}));
                }
            }
        });
    }
    ~Screen() {
        stop = true;
        thread.join();
    }
};

// -- a compositor in the race ------------------------------------------------------

enum Work { wire, key, focus, layout, open_, close_, kWorks };
constexpr const char* kNames[kWorks] = {"wire", "key", "focus", "layout", "open", "close"};

struct Racer {
    std::string name;
    pid_t pid = -1;
    App app;
    std::unique_ptr<Connection> side;                  // where its keys (and i4's commands) are sent
    std::function<void(bool)> press;                   // the key, down or up
    std::function<void(const std::string&)> command;   // in i3's words
    std::function<void()> swallow;                     // read answers to commands
    int answers = -1;                                  // the fd they come on, if not `side`
    std::vector<double> us[kWorks];
    double cpu_us[kWorks] = {};
    long ops[kWorks] = {};

    /// Dispatch until `done()`. False after 3 s.
    template <class F>
    bool until(F done) {
        const auto by = Clock::now() + std::chrono::seconds(3);
        app.conn->flush();
        if (side) side->flush();
        while (!done()) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(by - Clock::now()).count();
            if (left <= 0) return false;
            pump(static_cast<int>(left));
        }
        return true;
    }
    bool pump(int timeout_ms) {
        pollfd fds[3] = {{app.conn->fd(), POLLIN, 0}, {side ? side->fd() : -1, POLLIN, 0}, {answers, POLLIN, 0}};
        if (::poll(fds, 3, timeout_ms) <= 0) return false;
        if (fds[0].revents != 0 && app.conn->ready() >= 0) app.conn->flush();
        if (fds[1].revents != 0 && side->ready() >= 0) side->flush();
        if (fds[2].revents != 0) swallow();
        return true;
    }
    /// Until it has nothing more to say: 3 ms of quiet.
    void settle() {
        app.conn->flush();
        if (side) side->flush();
        while (pump(3)) {}
    }

    /// CPU time every thread of the server has used, in microseconds.
    [[nodiscard]] double cpu() const {
        double ns = 0;
        std::error_code ec;
        for (const auto& t : std::filesystem::directory_iterator("/proc/" + std::to_string(pid) + "/task", ec)) {
            std::ifstream in(t.path() / "schedstat");
            double ran = 0;
            if (in >> ran) ns += ran;
        }
        return ns / 1000;
    }

    template <class Act, class Done>
    bool time(Work w, Act act, Done done) {
        const auto t0 = Clock::now();
        act();
        if (!until(done)) {
            std::fprintf(stderr, "i4-conform: %s did not answer a %s within 3 s (%s)\n", name.c_str(), kNames[w],
                         app.conn->error() ? app.conn->error().what.c_str() : "connected");
            return false;
        }
        us[w].push_back(std::chrono::duration<double, std::micro>(Clock::now() - t0).count());
        ++ops[w];
        return true;
    }

    bool open_window() {
        const auto was = app.enters;
        app.add();
        const bool ok = until([&] { return app.enters > was; });
        settle();
        return ok;
    }

    /// `n` of each kind of work.
    bool round(int n) {
        const auto spend = [&](Work w, auto body) {
            settle();
            const auto before = cpu();
            for (int i = 0; i < n; ++i)
                if (!body(i)) return false;
            settle();
            cpu_us[w] += cpu() - before;
            return true;
        };
        const auto count = static_cast<long>(app.windows.size());
        return spend(wire,
                     [&](int) {
                         auto cb = own(Proxy<wl_display>{app.conn.get(), 1}.send<wl_display::requests::sync>());
                         bool back = false;
                         cb.on<wl_callback::events::done>([&](std::uint32_t) { back = true; });
                         const bool ok = time(wire, [] {}, [&] { return back; });
                         return ok;
                     }) &&
               spend(key,
                     [&](int i) {
                         const auto was = app.keys;
                         return time(key, [&] { press(i % 2 == 0); }, [&] { return app.keys > was; });
                     }) &&
               spend(focus,
                     [&](int i) {
                         const auto was = app.enters;
                         return time(focus, [&] { command(i % 2 == 0 ? "focus left" : "focus right"); }, [&] { return app.enters > was; });
                     }) &&
               spend(layout,
                     [&](int i) {
                         const auto was = app.resized;
                         const bool ok = time(layout, [&] { command(i % 2 == 0 ? "layout splitv" : "layout splith"); },
                                              [&] { return app.resized >= was + count; });
                         settle();
                         return ok;
                     }) &&
               spend(open_,
                     [&](int) {
                         auto was = app.enters;
                         if (!time(open_, [&] { app.add(); }, [&] { return app.enters > was; })) return false;
                         settle();
                         const auto before = cpu();
                         was = app.enters;
                         const bool ok = time(close_, [&] { app.drop(); }, [&] { return app.enters > was; });
                         settle();
                         const auto closing = cpu() - before;
                         cpu_us[close_] += closing;
                         cpu_us[open_] -= closing;
                         return ok;
                     });
    }
};

// -- i4d ------------------------------------------------------------------------------

bool enter_i4(Racer& r, const std::string& display, const Peers& peers) {
    r.side = dial(peers);
    if (!r.side) return false;
    auto globals = Registry<Core>::discover(*r.side, Proxy<wl_display>{r.side.get(), 1});
    auto control = globals.bind<i4_control_v1, 1>();
    auto input = globals.bind<i4_input_v1, 1>();
    if (!control || !input) return false;
    auto c = std::make_shared<Owned<i4_control_v1, 1>>(own(*control));
    auto role = own(*input);
    auto device = std::make_shared<Owned<i4_input_device_v1, 1>>(own(role.send<i4_input_v1::requests::get_device>(0u)));
    r.command = [&r, c](const std::string& words) {
        c->send<i4_control_v1::requests::tell>(0u, "command", std::as_bytes(std::span{words}));
        r.side->flush();
    };
    r.press = [&r, device, serial = 0u](bool down) mutable {
        using S = i4_input_device_v1::state;
        device->send<i4_input_device_v1::requests::key>(++serial, 0u, kKeyA, down ? S::pressed : S::released);
        r.side->flush();
    };
    return r.app.open(display);
}

// -- sway -----------------------------------------------------------------------------

/// Start one on the headless backend. Its log is `dir`/sway.log.
pid_t start_sway(const std::string& dir) {
    std::ofstream(dir + "/sway.conf") << "xwayland disable\n"
                                         "output HEADLESS-1 resolution "
                                      << kMaxW << "x" << kMaxH << "\nfocus_follows_mouse no\n";
    const auto pid = ::fork();
    if (pid != 0) return pid;
    ::prctl(PR_SET_PDEATHSIG, SIGKILL);
    const int log = ::open((dir + "/sway.log").c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    const int null = ::open("/dev/null", O_RDONLY);
    if (null >= 0) ::dup2(null, 0);
    if (log >= 0) ::dup2(log, 1), ::dup2(log, 2);
    // Nothing of the session this runs in: no display to nest on, no seat.
    for (const char* v : {"WAYLAND_DISPLAY", "WAYLAND_SOCKET", "DISPLAY", "I3SOCK"}) ::unsetenv(v);
    ::setenv("WLR_BACKENDS", "headless", 1);
    ::setenv("WLR_RENDERER", "pixman", 1);
    ::setenv("WLR_LIBINPUT_NO_DEVICES", "1", 1);
    ::setenv("SWAYSOCK", (dir + "/sway.ipc").c_str(), 1);
    ::execlp("sway", "sway", "--unsupported-gpu", "-c", (dir + "/sway.conf").c_str(), static_cast<char*>(nullptr));
    std::_Exit(127);
}

bool enter_sway(Racer& r, const std::string& dir, const std::string& keymap) {
    // Its display is the first free wayland-N in this private directory.
    std::string display;
    std::error_code ec;
    const auto by = Clock::now() + std::chrono::seconds(10);
    while (display.empty() || !std::filesystem::exists(dir + "/sway.ipc", ec)) {
        if (Clock::now() > by || ::waitpid(r.pid, nullptr, WNOHANG) != 0) return false;
        for (int n = 0; n < 10 && display.empty(); ++n)
            if (auto d = "wayland-" + std::to_string(n); std::filesystem::is_socket(dir + "/" + d, ec)) display = d;
        ::usleep(2000);
    }

    Error err;
    r.side = Connection::connect(err, display.c_str());
    if (!r.side) return false;
    auto globals = Registry<Core>::discover(*r.side, Proxy<wl_display>{r.side.get(), 1});
    auto manager = globals.bind<zwp_virtual_keyboard_manager_v1, 1>();
    auto seat = globals.bind<wl_seat, 5>();
    if (!manager || !seat) return false;
    auto kb = std::make_shared<Owned<zwp_virtual_keyboard_v1, 1>>(
        own(manager->send<zwp_virtual_keyboard_manager_v1::requests::create_virtual_keyboard>(*seat)));
    OwnedFd fd{::memfd_create("race-keymap", MFD_CLOEXEC)};
    if (!fd || ::pwrite(fd.get(), keymap.data(), keymap.size(), 0) != static_cast<ssize_t>(keymap.size())) return false;
    kb->send<zwp_virtual_keyboard_v1::requests::keymap>(1u, BorrowedFd{fd.get()}, static_cast<std::uint32_t>(keymap.size()));
    r.side->roundtrip();
    r.press = [&r, kb](bool down) {
        kb->send<zwp_virtual_keyboard_v1::requests::key>(0u, kKeyA, down ? 1u : 0u);
        r.side->flush();
    };

    const int ipc = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_un at{};
    at.sun_family = AF_UNIX;
    std::snprintf(at.sun_path, sizeof at.sun_path, "%s/sway.ipc", dir.c_str());
    if (ipc < 0 || ::connect(ipc, reinterpret_cast<const sockaddr*>(&at), sizeof at) != 0) return false;
    r.answers = ipc;
    r.command = [ipc](const std::string& words) {
        const std::uint32_t head[2] = {static_cast<std::uint32_t>(words.size()), 0};  // RUN_COMMAND
        std::string m = "i3-ipc";
        m.append(reinterpret_cast<const char*>(head), sizeof head);
        m += words;
        (void)!::write(ipc, m.data(), m.size());
    };
    r.swallow = [ipc] {
        char buf[4096];
        (void)!::recv(ipc, buf, sizeof buf, MSG_DONTWAIT);
    };
    return r.app.open(display);
}

// -- the result --------------------------------------------------------------------------

double at(std::vector<double> v, double q) {
    if (v.empty()) return 0;
    std::ranges::sort(v);
    return v[std::min(v.size() - 1, static_cast<std::size_t>(q * static_cast<double>(v.size())))];
}

/// Resident memory, in MiB, and how the kernel schedules it.
std::string standing(pid_t pid) {
    std::ifstream in("/proc/" + std::to_string(pid) + "/status");
    double mib = 0;
    for (std::string line; std::getline(in, line);)
        if (line.starts_with("VmRSS:")) mib = std::atof(line.c_str() + 6) / 1024;
    const int policy = ::sched_getscheduler(pid) & ~SCHED_RESET_ON_FORK;
    char out[96];
    std::snprintf(out, sizeof out, "%.0f MiB resident, %s", mib,
                  policy == SCHED_RR || policy == SCHED_FIFO ? "realtime priority" : "ordinary priority");
    return out;
}

}  // namespace

int race(const std::string& display, const Peers& peers, pid_t i4d, const std::string& link, const std::string& dir, int times,
         int windows) {
    Racer i4, sway;
    i4.name = "i4d";
    i4.pid = i4d;
    sway.name = "sway";
    Screen screen{link};
    if (!enter_i4(i4, display, peers) || !i4.open_window()) {
        std::fprintf(stderr, "i4-conform: i4d did not take a window\n");
        return 2;
    }
    sway.pid = start_sway(dir);
    struct Reap {
        pid_t pid;
        ~Reap() {
            ::kill(pid, SIGKILL);
            ::waitpid(pid, nullptr, 0);
        }
    } reap{sway.pid};
    const bool rival = enter_sway(sway, dir, i4.app.keymap) && sway.open_window();
    if (!rival) std::printf("i4-conform --race: no sway to race (not installed, or it did not start: --keep, sway.log); i4d alone\n");

    std::vector<Racer*> racers = {&i4};
    if (rival) racers.push_back(&sway);
    for (auto* r : racers)
        while (static_cast<int>(r->app.windows.size()) < windows)
            if (!r->open_window()) return 2;

    // In turns, a little at a time: a compile starting beside this slows
    // both. The first round warms everything up and is not counted.
    constexpr int kRound = 10;
    for (int done = -kRound; done < times; done += kRound) {
        for (auto* r : racers)
            if (!r->round(kRound)) return 1;
        if (done < 0)
            for (auto* r : racers)
                for (int w = 0; w < kWorks; ++w) r->us[w].clear(), r->cpu_us[w] = 0, r->ops[w] = 0;
    }

    std::printf("i4-conform --race: %d windows, %d of each, in turns; microseconds\n", windows, times);
    for (auto* r : racers) std::printf("  %-5s %s\n", r->name.c_str(), standing(r->pid).c_str());
    std::printf("\n%-7s |", "");
    for (auto* r : racers) std::printf(" %8s %8s %8s |", (r->name + " p50").c_str(), "p99", "cpu");
    std::printf("%s\n", rival ? "  p50  cpu" : "");
    int lost = 0;
    for (int w = 0; w < kWorks; ++w) {
        std::printf("%-7s |", kNames[w]);
        const auto cpu = [&](const Racer& r) { return r.cpu_us[w] / static_cast<double>(std::max(1L, r.ops[w])); };
        for (auto* r : racers) std::printf(" %8.0f %8.0f %8.1f |", at(r->us[w], 0.5), at(r->us[w], 0.99), cpu(*r));
        if (rival) {
            const auto faster = at(sway.us[w], 0.5) / std::max(1.0, at(i4.us[w], 0.5));
            std::printf(" %4.1fx %4.1fx%s", faster, cpu(sway) / std::max(0.1, cpu(i4)), faster < 1 ? "  i4d is slower" : "");
            if (faster < 1) ++lost;
        }
        std::printf("\n");
    }
    if (rival) std::printf("\nthe last columns: how many times sway's median, and its CPU, is i4d's\n");
    return lost == 0 ? 0 : 1;
}

}  // namespace i4::conform
