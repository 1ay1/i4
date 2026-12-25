// src/server/keyboard.cpp — xkbcommon, once.
#include "keyboard.hpp"

#include <algorithm>
#include <cstring>
#include <memory>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>

namespace i4::server {

namespace {

struct ContextFree {
    void operator()(xkb_context* c) const { xkb_context_unref(c); }
};
struct KeymapFree {
    void operator()(xkb_keymap* k) const { xkb_keymap_unref(k); }
};
struct Free {
    void operator()(char* s) const { std::free(s); }
};

std::uint32_t bit(xkb_keymap* k, const char* name) {
    const auto i = xkb_keymap_mod_get_index(k, name);
    return i == XKB_MOD_INVALID ? 0 : std::uint32_t{1} << i;
}

}  // namespace

namespace {

std::unique_ptr<xkb_context, ContextFree> context() {
    return std::unique_ptr<xkb_context, ContextFree>{xkb_context_new(XKB_CONTEXT_NO_FLAGS)};
}

}  // namespace

std::expected<Keymap, std::string> Keymap::share(xkb_keymap* km, std::string_view verbatim) {
    std::unique_ptr<char, Free> serialised;
    if (verbatim.empty()) {
        serialised.reset(xkb_keymap_get_as_string(km, XKB_KEYMAP_FORMAT_TEXT_V1));
        if (!serialised) return std::unexpected("xkb: cannot serialise the keymap");
        verbatim = serialised.get();
    }

    // The NUL is part of what wl_keyboard.keymap promises.
    const auto size = verbatim.size() + 1;
    wl::OwnedFd fd{::memfd_create("i4-keymap", MFD_CLOEXEC | MFD_ALLOW_SEALING)};
    if (!fd) return std::unexpected("memfd_create failed");
    if (::ftruncate(fd.get(), static_cast<off_t>(size)) != 0 ||
        ::pwrite(fd.get(), verbatim.data(), verbatim.size(), 0) != static_cast<ssize_t>(verbatim.size()))
        return std::unexpected("cannot write the keymap");
    ::fcntl(fd.get(), F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL);

    Keymap k;
    k.fd_ = std::move(fd);
    k.size_ = static_cast<std::uint32_t>(size);
    k.text_ = std::string(verbatim);
    k.shift_ = bit(km, XKB_MOD_NAME_SHIFT);
    k.ctrl_ = bit(km, XKB_MOD_NAME_CTRL);
    k.alt_ = bit(km, XKB_MOD_NAME_ALT);
    k.super_ = bit(km, XKB_MOD_NAME_LOGO);
    return k;
}

std::expected<Keymap, std::string> Keymap::compile(const std::string& layout) {
    return compile(Names{{}, {}, layout, {}, {}});
}

std::expected<Keymap, std::string> Keymap::compile(const Names& n) {
    auto ctx = context();
    if (!ctx) return std::unexpected("xkb: no context");
    const auto or_default = [](const std::string& s) { return s.empty() ? nullptr : s.c_str(); };
    const xkb_rule_names names{or_default(n.rules), or_default(n.model), or_default(n.layout), or_default(n.variant),
                               or_default(n.options)};
    std::unique_ptr<xkb_keymap, KeymapFree> km{
        xkb_keymap_new_from_names(ctx.get(), &names, XKB_KEYMAP_COMPILE_NO_FLAGS)};
    if (!km) return std::unexpected("xkb: cannot compile layout '" + n.layout + "'");
    return share(km.get(), {});
}

std::expected<Keymap, std::string> Keymap::from_text(const std::string& text) {
    auto ctx = context();
    if (!ctx) return std::unexpected("xkb: no context");
    std::unique_ptr<xkb_keymap, KeymapFree> km{xkb_keymap_new_from_buffer(
        ctx.get(), text.data(), text.size(), XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS)};
    if (!km) return std::unexpected("xkb: a head sent a keymap that does not compile");
    // Passed through as sent (once xkbcommon has read it): the head's
    // modifier masks index THIS text's modifiers, and a re-serialised map
    // need not number them the same way.
    return share(km.get(), text);
}

std::uint32_t Keymap::mask(wm::Mods m) const {
    return (m.has(wm::Mod::shift) ? shift_ : 0) | (m.has(wm::Mod::ctrl) ? ctrl_ : 0) |
           (m.has(wm::Mod::alt) ? alt_ : 0) | (m.has(wm::Mod::super) ? super_ : 0);
}

std::expected<Keysyms, std::string> Keymap::keysyms(const std::string& text) {
    auto ctx = context();
    if (!ctx) return std::unexpected("xkb: no context");
    std::unique_ptr<xkb_keymap, KeymapFree> km{xkb_keymap_new_from_buffer(
        ctx.get(), text.data(), text.size(), XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS)};
    if (!km) return std::unexpected("xkb: a keymap that does not compile");
    Keysyms out;
    // xkb's keycodes are evdev's plus 8.
    const auto last = xkb_keymap_max_keycode(km.get());
    out.sym.resize(last > 8 ? std::min<std::size_t>(last - 7, 1024) : 0);
    for (std::uint32_t code = 0; code < out.sym.size(); ++code) {
        const xkb_keysym_t* syms = nullptr;
        if (xkb_keymap_key_get_syms_by_level(km.get(), code + 8, 0, 0, &syms) == 1) out.sym[code] = syms[0];
    }
    out.shift = bit(km.get(), XKB_MOD_NAME_SHIFT);
    out.ctrl = bit(km.get(), XKB_MOD_NAME_CTRL);
    out.alt = bit(km.get(), XKB_MOD_NAME_ALT);
    out.super = bit(km.get(), XKB_MOD_NAME_LOGO);
    return out;
}

}  // namespace i4::server
