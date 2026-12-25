#include "surroundings.hpp"

#include <algorithm>
#include <array>
#include <fstream>
#include <optional>

#if defined(__linux__)
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace i4::server {
namespace {

/// Ways to another display, to the compositor that has it, or to the launch
/// this process came from.
constexpr std::array kElsewhere = {
    std::string_view{"DISPLAY"},      std::string_view{"WAYLAND_DISPLAY"},     std::string_view{"WAYLAND_SOCKET"},
    std::string_view{"SWAYSOCK"},     std::string_view{"I3SOCK"},              std::string_view{"HYPRLAND_INSTANCE_SIGNATURE"},
    std::string_view{"HYPRLAND_CMD"}, std::string_view{"NIRI_SOCKET"},         std::string_view{"XDG_ACTIVATION_TOKEN"},
    std::string_view{"XDG_SESSION_TYPE"}, std::string_view{"XDG_CURRENT_DESKTOP"}, std::string_view{"XDG_SESSION_DESKTOP"},
    std::string_view{"DESKTOP_STARTUP_ID"},
};

std::optional<std::string_view> get(const Environment& env, std::string_view key) {
    for (const auto& [k, v] : env)
        if (k == key) return v;
    return std::nullopt;
}

void set(Environment& env, std::string_view key, std::string value) {
    std::erase_if(env, [&](const auto& kv) { return kv.first == key; });
    env.emplace_back(key, std::move(value));
}

/// The session bus everybody has, but for services there is one of per login:
/// their sockets and mounts are in the runtime directory, which is shared. A
/// second keyring never answers, and a second document portal or
/// accessibility bus takes the place of the desktop's. Refused, a program
/// does without at once.
constexpr std::string_view kBus = R"(<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN"
 "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig>
  <include>/usr/share/dbus-1/session.conf</include>
  <policy context="mandatory">
    <deny send_destination="org.freedesktop.secrets"/>
    <deny send_destination="org.freedesktop.portal.Documents"/>
    <deny send_destination="org.a11y.Bus"/>
  </policy>
</busconfig>
)";

}  // namespace

bool inside_another(const char* const* from, std::string_view display) {
    for (; *from != nullptr; ++from) {
        const std::string_view kv = *from;
        const auto eq = kv.find('=');
        if (eq == std::string_view::npos || eq + 1 == kv.size()) continue;
        const auto key = kv.substr(0, eq);
        if (key == "DISPLAY" || (key == "WAYLAND_DISPLAY" && kv.substr(eq + 1) != display)) return true;
    }
    return false;
}

Environment environment(const char* const* from, std::string_view display) {
    Environment env;
    for (; *from != nullptr; ++from) {
        const std::string_view kv = *from;
        const auto eq = kv.find('=');
        if (eq == std::string_view::npos || std::ranges::contains(kElsewhere, kv.substr(0, eq))) continue;
        env.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
    }
    // DISPLAY stays away: i4 has no Xwayland yet, and a toolkit that fell
    // back to X11 would open on whatever X server the parent knew about.
    env.emplace_back("WAYLAND_DISPLAY", display);
    // Chromium's and Electron's ozone "auto" picks Wayland by this.
    env.emplace_back("XDG_SESSION_TYPE", "wayland");
    env.emplace_back("XDG_CURRENT_DESKTOP", "i4");
    env.emplace_back("XDG_SESSION_DESKTOP", "i4");
    return env;
}

bool start_bus([[maybe_unused]] Environment& env, [[maybe_unused]] const std::string& runtime,
               [[maybe_unused]] const std::string& display, [[maybe_unused]] const std::string& log) {
#if defined(__linux__)
    const std::string path = runtime + "/i4-bus." + display;
    const std::string where = "--address=unix:path=" + path;
    const std::string rules = path + ".conf", config = "--config-file=" + rules;
    if (!(std::ofstream(rules, std::ios::trunc) << kBus << std::flush)) return false;
    ::unlink(path.c_str());  // one that was killed leaves it

    // All of the child's memory is made before it is: it only execs.
    std::vector<std::string> kept;
    for (const auto& [k, v] : env)
        if (k != "DBUS_SESSION_BUS_ADDRESS") kept.push_back(k + "=" + v);
    std::vector<char*> envp;
    for (auto& kv : kept) envp.push_back(kv.data());
    envp.push_back(nullptr);

    int said[2];
    if (::pipe2(said, O_CLOEXEC) != 0) return false;
    const pid_t parent = ::getpid();
    const pid_t pid = ::fork();
    if (pid == 0) {
        ::prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (::getppid() != parent) ::_exit(1);
        if (const int nothing = ::open("/dev/null", O_RDONLY); nothing >= 0) ::dup2(nothing, 0);
        ::dup2(said[1], 1);
        if (const int out = ::open(log.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600); out >= 0) ::dup2(out, 2);
        ::execvpe("dbus-daemon",
                  std::array<char*, 6>{const_cast<char*>("dbus-daemon"), const_cast<char*>(config.c_str()),
                                       const_cast<char*>("--nofork"), const_cast<char*>("--print-address=1"),
                                       const_cast<char*>(where.c_str()), nullptr}
                      .data(),
                  envp.data());
        ::_exit(127);
    }
    ::close(said[1]);
    // It says its address once it listens; it closes the pipe if it cannot.
    char c = 0;
    pollfd p{said[0], POLLIN, 0};
    const bool up = pid > 0 && ::poll(&p, 1, 2000) == 1 && ::read(said[0], &c, 1) == 1;
    ::close(said[0]);
    if (!up) {
        if (pid > 0) ::kill(pid, SIGKILL), ::waitpid(pid, nullptr, 0);
        return false;
    }
    set(env, "DBUS_SESSION_BUS_ADDRESS", "unix:path=" + path);
    return true;
#else
    return false;
#endif
}

void own_profiles(Environment& env, const std::string& display) {
    std::string state{get(env, "XDG_STATE_HOME").value_or("")};
    if (state.empty()) {
        const auto home = get(env, "HOME");
        if (!home) return;
        state = std::string(*home) + "/.local/state";
    }
    set(env, "CHROME_CONFIG_HOME", state + "/i4/" + display);
}

}  // namespace i4::server
