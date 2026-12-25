// src/server/host_input.cpp — i4_input_v1 on the peers' socket.
//
// An input device is a keyboard and a pointer at an output, on the Wayland
// wire (protocols/i4/i4-input-v1.xml): what a head's own, an on-screen
// keyboard, or a test types with. To the session it is a head that never
// says Hello (ev::HeadJoined, then its input as ev::HeadSaid), so it is
// shown nothing and what it types is routed exactly as a head's is.
//
// Not yet as the XML says, each because the thing it needs is not built:
//   * stamp is accepted and waits for nothing: on one connection a commit
//     and the input stamped with it already arrive in order
//   * touch, text, preedit and delete_surrounding are counted (their
//     serials) and reach nobody: i4d has no wl_touch or text-input yet
//   * every device is at the session's one output, whatever it names
//   * text_field is never sent
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>

#include <i4/wl/proto/i4_input_v1.hpp>

#include "host.hpp"
#include "i4/base/match.hpp"

namespace i4::server {

namespace {

using I = wl::proto::i4_input_v1;
using D = wl::proto::i4_input_device_v1;
using Dev = srv::Resource<D, 1>;

/// A keymap is tens of kilobytes; nothing sane is past this.
constexpr std::uint32_t kKeymap = 1u << 20;

/// `size` bytes of `fd`, up to the first NUL. Read, not mapped: a peer that
/// shrinks the file meanwhile costs a short read, not a SIGBUS.
std::string text_of(int fd, std::uint32_t size) {
    std::string s(size, '\0');
    std::size_t got = 0;
    while (got < s.size()) {
        const auto n = ::pread(fd, s.data() + got, s.size() - got, static_cast<off_t>(got));
        if (n <= 0) break;
        got += static_cast<std::size_t>(n);
    }
    s.resize(got);
    if (const auto nul = s.find('\0'); nul != std::string::npos) s.resize(nul);
    return s;
}

}  // namespace

void Host::bind_input(srv::Client& client, std::uint32_t version, id_t id) {
    auto l = std::make_shared<srv::RequestListener<I>>();
    l->on<I::requests::destroy>([] {});
    l->on<I::requests::get_device>([this, &client](srv::NewObject<D> made, std::uint32_t) {
        const Key device{&client, made.id()};
        const auto head = next_head_;
        next_head_ = next_head_.next();
        // The device, looked up afresh each time: a request may find it gone.
        const auto dev = [this, device]() -> Device* {
            const auto it = devices_.find(device);
            return it == devices_.end() ? nullptr : &it->second;
        };
        const auto say = [this, head, dev](link::Up m, std::uint32_t time = 0) {
            emit(ev::HeadSaid{head, std::move(m), time, dev() ? dev()->mods : wm::Mods{}});
        };

        auto dl = std::make_shared<srv::RequestListener<D>>();
        dl->on<D::requests::destroy>([this, device] { drop_device(device); });

        dl->on<D::requests::keymap>([dev, say](D::keymap_format format, wl::BorrowedFd fd, std::uint32_t size) {
            // It came by SCM_RIGHTS and is ours to close.
            const wl::OwnedFd owned{fd.get()};
            auto* d = dev();
            if (!d || format != D::keymap_format::xkb_v1 || size == 0 || size > kKeymap) return;
            d->named.reset();
            d->keyboard.keymap = text_of(owned.get(), size);
            // The session compiles it before any client is handed it.
            say(d->keyboard);
        });
        dl->on<D::requests::keymap_names>([dev, say](std::string_view rules, std::string_view model, std::string_view layout,
                                                    std::string_view variant, std::string_view options) {
            auto* d = dev();
            if (!d) return;
            auto k = Keymap::compile(Keymap::Names{std::string(rules), std::string(model), std::string(layout),
                                                   std::string(variant), std::string(options)});
            if (!k) {
                std::fprintf(stderr, "i4d: an input device's keymap_names: %s; keeping the current keymap\n", k.error().c_str());
                return;
            }
            d->keyboard.keymap = k->text();
            d->named.emplace(std::move(*k));
            say(d->keyboard);
            // Its mods are masks in this keymap from here on.
            say(link::up::Modifiers{d->named->mask(d->mods), 0, 0, 0});
        });
        dl->on<D::requests::repeat>([dev, say](std::int32_t rate, std::int32_t delay) {
            auto* d = dev();
            if (!d) return;
            d->keyboard.rate = std::max(0, rate);
            d->keyboard.delay = std::max(0, delay);
            // The rate travels with a keymap: alone, it waits for one.
            if (!d->keyboard.keymap.empty()) say(d->keyboard);
        });
        dl->on<D::requests::stamp>([](D::stamp, std::uint32_t) {});

        dl->on<D::requests::key>([this, device, dev, say](std::uint32_t serial, std::uint32_t time, std::uint32_t key, D::state state) {
            if (!edge(device, serial)) return;
            say(link::up::Key{key, state == D::state::pressed, dev()->mods}, time);
        });
        dl->on<D::requests::modifiers>(
            [dev, say](std::uint32_t depressed, std::uint32_t latched, std::uint32_t locked, std::uint32_t group) {
                if (dev()) say(link::up::Modifiers{depressed, latched, locked, group});
            });
        dl->on<D::requests::mods>([dev, say](D::mods held) {
            auto* d = dev();
            if (!d) return;
            wm::Mods m;
            if (any(held & D::mods::shift)) m |= wm::Mod::shift;
            if (any(held & D::mods::ctrl)) m |= wm::Mod::ctrl;
            if (any(held & D::mods::alt)) m |= wm::Mod::alt;
            if (any(held & D::mods::super)) m |= wm::Mod::super;
            d->mods = m;
            // With a keymap built here the masks are known; without one the
            // next key carries them, for the session's keymap to turn.
            if (d->named) say(link::up::Modifiers{d->named->mask(m), 0, 0, 0});
        });

        dl->on<D::requests::motion>([dev, say](std::uint32_t, wl::fixed x, wl::fixed y) {
            if (dev()) say(link::up::Motion{{x.to_int(), y.to_int()}});
        });
        dl->on<D::requests::button>(
            [this, device, dev, say](std::uint32_t serial, std::uint32_t time, std::uint32_t button, D::state state) {
                if (!edge(device, serial)) return;
                const bool pressed = state == D::state::pressed;
                if (pressed) dev()->buttons.insert(button); else dev()->buttons.erase(button);
                say(link::up::Button{button, pressed}, time);
            });
        dl->on<D::requests::axis>([this, device, say](std::uint32_t serial, std::uint32_t, std::uint32_t source, wl::fixed dx,
                                                     wl::fixed dy, std::int32_t dx120, std::int32_t dy120, D::axis_stop stop) {
            if (!edge(device, serial)) return;
            say(link::up::Scroll{source, dx.raw, dy.raw, dx120, dy120, any(stop & D::axis_stop::x), any(stop & D::axis_stop::y)});
        });

        // Edges all the same, so the serials after them are in order.
        dl->on<D::requests::touch_down>(
            [this, device](std::uint32_t serial, std::uint32_t, std::int32_t, wl::fixed, wl::fixed) { (void)edge(device, serial); });
        dl->on<D::requests::touch_motion>([](std::uint32_t, std::int32_t, wl::fixed, wl::fixed) {});
        dl->on<D::requests::touch_up>(
            [this, device](std::uint32_t serial, std::uint32_t, std::int32_t) { (void)edge(device, serial); });
        dl->on<D::requests::touch_cancel>([this, device](std::uint32_t serial) { (void)edge(device, serial); });
        dl->on<D::requests::text>([this, device](std::uint32_t serial, std::string_view) { (void)edge(device, serial); });
        dl->on<D::requests::preedit>([](std::string_view, std::int32_t, std::int32_t) {});
        dl->on<D::requests::delete_surrounding>(
            [this, device](std::uint32_t serial, std::uint32_t, std::uint32_t) { (void)edge(device, serial); });

        made.bind<1>(dl);
        devices_[device].id = head;
        emit(ev::HeadJoined{head, peer_of(client)});
        send_cursor(device, cursor_);
    });
    client.bind_resource<I, 1>(id, l, version);
}

bool Host::edge(const Key& device, std::uint32_t serial) {
    const auto it = devices_.find(device);
    if (it == devices_.end()) return false;
    auto& last = it->second.serial;
    if (last && serial != *last + 1) {
        // The peer is disconnected, and its devices go with it (forget_peer).
        Dev{device.first, device.second}.post_error(D::error::serial_order, "an edge's serial did not rise by one");
        return false;
    }
    last = serial;
    return true;
}

void Host::drop_device(const Key& device) {
    const auto it = devices_.find(device);
    if (it == devices_.end()) return;
    const auto d = std::move(it->second);
    devices_.erase(it);
    // Every button it held is released here; every key by the session,
    // which knows them (ev::HeadLeft).
    for (auto button : d.buttons) emit(ev::HeadSaid{d.id, link::up::Button{button, false}});
    emit(ev::HeadLeft{d.id});
}

void Host::handle(const fx::Hold& e) { holding_ = e.on; }

void Host::handle(const fx::Warp& e) {
    for (const auto& [device, d] : devices_) Dev{device.first, device.second}.send<D::events::warp>(e.at.x, e.at.y);
}

void Host::handle(const fx::Cursor& e) {
    // Whatever a client had set is over: it says again when it is entered.
    cursor_surface_ = nullptr;
    publish_cursor({link::down::CursorShape{e.shape}});
}

void Host::send_cursor(const Key& device, const link::down::Cursor& c) {
    const Dev r{device.first, device.second};
    match(
        c.look, [&](const link::down::CursorShape& s) { r.send<D::events::cursor_shape>(s.shape); },
        [&](const link::down::CursorHidden&) { r.send<D::events::cursor_hidden>(); },
        [&](const link::down::CursorImage& i) {
            if (!i.valid()) return;
            // Its bytes in a file of their own, sealed: the event carries a
            // copy of the descriptor, so this one closes here.
            const wl::OwnedFd fd{::memfd_create("i4-cursor", MFD_CLOEXEC | MFD_ALLOW_SEALING)};
            if (!fd || ::pwrite(fd.get(), i.argb.data(), i.argb.size(), 0) != static_cast<ssize_t>(i.argb.size())) return;
            ::fcntl(fd.get(), F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL);
            r.send<D::events::cursor_image>(i.width, i.height, i.hot_x, i.hot_y, wl::BorrowedFd{fd.get()});
        });
}

}  // namespace i4::server
