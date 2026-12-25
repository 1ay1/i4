#pragma once
// src/app/peers.hpp — which session a tool means.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace i4::app {

/// The peers' socket to talk to: the one named, else this session's own
/// (when run by something the session started), else the only one there is.
/// Says why on stderr, as `tool`, when there is none to choose.
inline std::optional<std::string> find_peers(const char* tool, const std::string& runtime, std::string named) {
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
    std::fprintf(stderr, found.empty() ? "%s: no session in %s\n" : "%s: several sessions in %s: say which with --peers\n", tool,
                 runtime.c_str());
    for (const auto& f : found) std::fprintf(stderr, "  --peers %s\n", f.c_str());
    return std::nullopt;
}

}  // namespace i4::app
