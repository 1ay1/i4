#pragma once
// i4/server/surroundings.hpp — what the programs a session starts are told
// about where they are: in this session, and nowhere else.
//
// WAYLAND_DISPLAY alone does not keep a program here. When i4d runs inside
// another desktop, a program of which that desktop has a copy open asks the
// copy to open the window, and it opens over there. They find each other in
// two ways, and each needs its own answer:
//
//   * by name on the D-Bus session bus (GTK, KDE, anything DBusActivatable):
//     the session has a bus of its own, and what that bus starts starts here
//   * by a lock in the profile (Chrome, Chromium): two copies cannot share
//     one, so the browser has a profile of its own here, and keeps it

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace i4::server {

using Environment = std::vector<std::pair<std::string, std::string>>;

/// Whether `from` is the environment of a desktop other than `display`.
[[nodiscard]] bool inside_another(const char* const* from, std::string_view display);

/// `from`, for a program on `display`: no other display, compositor or
/// launch is in it.
[[nodiscard]] Environment environment(const char* const* from, std::string_view display);

/// Start a session bus for `display`, with `env` for what it starts, and put
/// it into `env`. It ends when this process does. False if there is none to
/// start (`env` is then as it was); its output goes to `log`.
bool start_bus(Environment& env, const std::string& runtime, const std::string& display, const std::string& log);

/// Put a place for browsers' profiles into `env`, which is `display`'s alone.
void own_profiles(Environment& env, const std::string& display);

}  // namespace i4::server
