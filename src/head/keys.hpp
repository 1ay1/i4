#pragma once
// src/head/keys.hpp — a mayag key press, as an i3 chord.
//
// mayag reports physical keys (Key::h, Key::n1, Key::enter) on every
// platform it runs on: evdev on Linux, kVK on macOS, scancodes on Windows,
// KeyboardEvent.code in a browser. This maps them to the keysym names the
// wm layer's bindings use, once, so a binding written in a config means the
// same key on every head.
//
// The switch is exhaustive on purpose: a key mayag learns to report is a
// compile error here until it is named (or deliberately left unbound).

#include <mayag/mayag.hpp>

#include <optional>
#include <string_view>

#include "i4/wm/bindings.hpp"

namespace i4::head {

/// i3's name for a physical key; nullopt for keys that are only modifiers
/// or that i3 has no name for.
[[nodiscard]] constexpr std::optional<std::string_view> keysym(mayag::Key k) noexcept {
    using K = mayag::Key;
    switch (k) {
        case K::unknown: return std::nullopt;
        case K::enter: return "Return";
        case K::tab: return "Tab";
        case K::backspace: return "BackSpace";
        case K::del: return "Delete";
        case K::insert: return "Insert";
        case K::escape: return "Escape";
        case K::space: return "space";
        case K::left: return "Left";
        case K::right: return "Right";
        case K::up: return "Up";
        case K::down: return "Down";
        case K::home: return "Home";
        case K::end: return "End";
        case K::page_up: return "Prior";
        case K::page_down: return "Next";
        case K::shift:
        case K::ctrl:
        case K::alt:
        case K::super:
        case K::hyper:
        case K::meta:
        case K::level3_shift:
        case K::level5_shift:
        case K::num_lock:
        case K::caps_lock: return std::nullopt;
        case K::f1: return "F1";
        case K::f2: return "F2";
        case K::f3: return "F3";
        case K::f4: return "F4";
        case K::f5: return "F5";
        case K::f6: return "F6";
        case K::f7: return "F7";
        case K::f8: return "F8";
        case K::f9: return "F9";
        case K::f10: return "F10";
        case K::f11: return "F11";
        case K::f12: return "F12";
        case K::a: return "a";
        case K::b: return "b";
        case K::c: return "c";
        case K::d: return "d";
        case K::e: return "e";
        case K::f: return "f";
        case K::g: return "g";
        case K::h: return "h";
        case K::i: return "i";
        case K::j: return "j";
        case K::k: return "k";
        case K::l: return "l";
        case K::m: return "m";
        case K::n: return "n";
        case K::o: return "o";
        case K::p: return "p";
        case K::q: return "q";
        case K::r: return "r";
        case K::s: return "s";
        case K::t: return "t";
        case K::u: return "u";
        case K::v: return "v";
        case K::w: return "w";
        case K::x: return "x";
        case K::y: return "y";
        case K::z: return "z";
        case K::n0: return "0";
        case K::n1: return "1";
        case K::n2: return "2";
        case K::n3: return "3";
        case K::n4: return "4";
        case K::n5: return "5";
        case K::n6: return "6";
        case K::n7: return "7";
        case K::n8: return "8";
        case K::n9: return "9";
        case K::minus: return "minus";
        case K::equal: return "equal";
        case K::bracket_left: return "bracketleft";
        case K::bracket_right: return "bracketright";
        case K::backslash: return "backslash";
        case K::semicolon: return "semicolon";
        case K::quote: return "apostrophe";
        case K::comma: return "comma";
        case K::period: return "period";
        case K::slash: return "slash";
        case K::grave: return "grave";
        case K::f13: return "F13";
        case K::f14: return "F14";
        case K::f15: return "F15";
        case K::f16: return "F16";
        case K::f17: return "F17";
        case K::f18: return "F18";
        case K::f19: return "F19";
        case K::f20: return "F20";
        case K::f21: return "F21";
        case K::f22: return "F22";
        case K::f23: return "F23";
        case K::f24: return "F24";
        case K::print_screen: return "Print";
        case K::scroll_lock: return "Scroll_Lock";
        case K::pause: return "Pause";
        case K::menu: return "Menu";
        case K::kp_multiply: return "KP_Multiply";
        case K::kp_add: return "KP_Add";
        case K::kp_begin: return "KP_Begin";
        case K::media_play_pause: return "XF86AudioPlay";
        case K::media_stop: return "XF86AudioStop";
        case K::media_next: return "XF86AudioNext";
        case K::media_prev: return "XF86AudioPrev";
        case K::volume_down: return "XF86AudioLowerVolume";
        case K::volume_up: return "XF86AudioRaiseVolume";
        case K::volume_mute: return "XF86AudioMute";
    }
    return std::nullopt;
}

[[nodiscard]] constexpr wm::Mods mods(mayag::Mods m) noexcept {
    wm::Mods out;
    if (m.shift) out |= wm::Mod::shift;
    if (m.ctrl) out |= wm::Mod::ctrl;
    if (m.alt) out |= wm::Mod::alt;
    if (m.super) out |= wm::Mod::super;
    return out;
}

[[nodiscard]] inline std::optional<wm::Chord> chord(const mayag::KeyEvent& k) {
    const auto name = keysym(k.key);
    if (!name) return std::nullopt;
    return wm::Chord{mods(k.mods), std::string(*name)};
}

/// The evdev code for a physical key: what the session's keymap reads.
/// The inverse of mayag's own evdev table (platform/wayland.hpp), and like
/// keysym() exhaustive, so a key mayag learns is a compile error here.
[[nodiscard]] constexpr std::optional<std::uint32_t> evdev(mayag::Key k) noexcept {
    using K = mayag::Key;
    switch (k) {
        case K::unknown: return std::nullopt;
        case K::escape: return 1;
        case K::n1: return 2;
        case K::n2: return 3;
        case K::n3: return 4;
        case K::n4: return 5;
        case K::n5: return 6;
        case K::n6: return 7;
        case K::n7: return 8;
        case K::n8: return 9;
        case K::n9: return 10;
        case K::n0: return 11;
        case K::minus: return 12;
        case K::equal: return 13;
        case K::backspace: return 14;
        case K::tab: return 15;
        case K::q: return 16;
        case K::w: return 17;
        case K::e: return 18;
        case K::r: return 19;
        case K::t: return 20;
        case K::y: return 21;
        case K::u: return 22;
        case K::i: return 23;
        case K::o: return 24;
        case K::p: return 25;
        case K::bracket_left: return 26;
        case K::bracket_right: return 27;
        case K::enter: return 28;
        case K::ctrl: return 29;
        case K::a: return 30;
        case K::s: return 31;
        case K::d: return 32;
        case K::f: return 33;
        case K::g: return 34;
        case K::h: return 35;
        case K::j: return 36;
        case K::k: return 37;
        case K::l: return 38;
        case K::semicolon: return 39;
        case K::quote: return 40;
        case K::grave: return 41;
        case K::shift: return 42;
        case K::backslash: return 43;
        case K::z: return 44;
        case K::x: return 45;
        case K::c: return 46;
        case K::v: return 47;
        case K::b: return 48;
        case K::n: return 49;
        case K::m: return 50;
        case K::comma: return 51;
        case K::period: return 52;
        case K::slash: return 53;
        case K::alt: return 56;
        case K::space: return 57;
        case K::caps_lock: return 58;
        case K::f1: return 59;
        case K::f2: return 60;
        case K::f3: return 61;
        case K::f4: return 62;
        case K::f5: return 63;
        case K::f6: return 64;
        case K::f7: return 65;
        case K::f8: return 66;
        case K::f9: return 67;
        case K::f10: return 68;
        case K::f11: return 87;
        case K::f12: return 88;
        case K::home: return 102;
        case K::up: return 103;
        case K::page_up: return 104;
        case K::left: return 105;
        case K::right: return 106;
        case K::end: return 107;
        case K::down: return 108;
        case K::page_down: return 109;
        case K::insert: return 110;
        case K::del: return 111;
        case K::super: return 125;
        case K::kp_multiply: return 55;
        case K::num_lock: return 69;
        case K::scroll_lock: return 70;
        case K::kp_begin: return 76;
        case K::kp_add: return 78;
        case K::print_screen: return 99;
        case K::volume_mute: return 113;
        case K::volume_down: return 114;
        case K::volume_up: return 115;
        case K::pause: return 119;
        case K::menu: return 127;
        case K::media_next: return 163;
        case K::media_play_pause: return 164;
        case K::media_prev: return 165;
        case K::media_stop: return 166;
        case K::f13: return 183;
        case K::f14: return 184;
        case K::f15: return 185;
        case K::f16: return 186;
        case K::f17: return 187;
        case K::f18: return 188;
        case K::f19: return 189;
        case K::f20: return 190;
        case K::f21: return 191;
        case K::f22: return 192;
        case K::f23: return 193;
        case K::f24: return 194;
        // No key of their own: a layout puts them on another key's code.
        case K::hyper:
        case K::meta:
        case K::level3_shift:
        case K::level5_shift: return std::nullopt;
    }
    return std::nullopt;
}

/// evdev button codes (linux/input-event-codes.h), so the portable layers
/// never include a Linux header.
[[nodiscard]] constexpr std::uint32_t evdev(mayag::MouseButton b) noexcept {
    switch (b) {
        case mayag::MouseButton::left: return 0x110;
        case mayag::MouseButton::right: return 0x111;
        case mayag::MouseButton::middle: return 0x112;
        case mayag::MouseButton::back: return 0x116;
        case mayag::MouseButton::forward: return 0x115;
    }
    return 0x110;
}

}  // namespace i4::head
