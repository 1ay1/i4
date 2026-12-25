#pragma once
// src/app/peers.hpp — which session a tool means.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "../transport/channel.hpp"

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

/// The pairing key of a session across a network: `named` (hex, or a file),
/// else $I4_KEY, else ~/.config/i4/remote.key. Says so when there is none.
inline std::optional<transport::Key> find_key(const char* tool, std::string named) {
    if (named.empty())
        if (const char* e = std::getenv("I4_KEY"); e && *e) named = e;
    std::optional<transport::Key> key;
    if (!named.empty()) key = transport::parse_key(named);
    if (!key) key = transport::load_key(named.empty() ? transport::default_key_path() : named, false);
    if (!key)
        std::fprintf(stderr,
                     "%s: a network session needs its pairing key: --key HEX (i4d prints it when started for a network), "
                     "or put it in %s\n",
                     tool, transport::default_key_path().c_str());
    return key;
}

}  // namespace i4::app
