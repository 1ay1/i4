// src/server/host_manager.cpp — i4_manager_v1 on the peers' socket.
//
// A window manager as a peer (protocols/i4/i4-manager-v1.xml). Here its
// requests become the words of manage.hpp and the session's facts become its
// events; who manages and what a commit does is the session's
// (session_manager.cpp).
//
// Not yet as the XML says, each because the thing it needs is not built:
//   * the session has one output, the desk every presenter and head shows:
//     it is the one output a manager is told of, and `local` is never sent
//   * decorations are accepted and drawn by nobody; decoration does nothing
//     (every window that can be is told to draw none)
//   * hide(cold) is hide(warm), and neither slows a window down
//   * origin is never sent (i4_control_v1.spawn ignores its output), nor
//     asks(attention)
//   * keyboard is always `window` or `none`: there are no layer surfaces
#include <time.h>

#include <algorithm>

#include <i4/wl/proto/i4_manager_v1.hpp>

#include "host.hpp"
#include "i4/base/match.hpp"

namespace i4::server {

namespace {

using M = wl::proto::i4_manager_v1;
using MO = wl::proto::i4_manager_output_v1;
using W = wl::proto::i4_window_v1;
using Deco = wl::proto::i4_decoration_v1;
using Mgr = srv::Resource<M, 1>;
using Win = srv::Resource<W, 1>;
using MOut = srv::Resource<MO, 1>;

/// The largest array argument, and what a string is kept to so that no
/// message passes 4096 bytes.
constexpr std::size_t kArray = 2048, kString = 1024;
/// The session's one output, by the name other roles call it.
constexpr std::uint32_t kOutput = 1;

std::string str(std::span<const std::byte> b) { return {reinterpret_cast<const char*>(b.data()), b.size()}; }
std::span<const std::byte> bytes(const std::string& s) { return std::as_bytes(std::span{s}).first(std::min(s.size(), kArray)); }

std::uint32_t now_ms() {
    timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<std::uint32_t>(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

/// At most kString bytes of `s`, no character of it cut in two.
std::string_view cut(std::string_view s) {
    if (s.size() <= kString) return s;
    auto n = kString;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xc0) == 0x80) --n;
    return s.substr(0, n);
}

wm::Mods mods_of(M::mods held) {
    wm::Mods m;
    if (any(held & M::mods::shift)) m |= wm::Mod::shift;
    if (any(held & M::mods::ctrl)) m |= wm::Mod::ctrl;
    if (any(held & M::mods::alt)) m |= wm::Mod::alt;
    if (any(held & M::mods::super)) m |= wm::Mod::super;
    return m;
}

}  // namespace

PeerId Host::peer_of(srv::Client& c) {
    auto& id = peer_ids_[&c];
    if (id == PeerId{}) id = PeerId{next_peer_++};
    return id;
}

void Host::bind_manager(srv::Client& client, std::uint32_t version, id_t id) {
    const ManagerId me{next_manager_++};
    // The manager, looked up afresh each time: it may have stopped.
    const auto mgr = [this, me]() -> Manager* {
        const auto it = managers_.find(me);
        return it == managers_.end() ? nullptr : &it->second;
    };
    const auto pend = [mgr](Saying s) {
        if (auto* m = mgr()) m->pending.push_back(std::move(s));
    };
    const auto ask = [this, mgr, me](Asking a) {
        if (mgr()) emit(ev::ManagerSaid{me, std::move(a)});
    };
    const auto window = [mgr](id_t object) -> std::optional<wm::WindowId> {
        auto* m = mgr();
        if (!m) return std::nullopt;
        const auto it = m->by_object.find(object);
        return it == m->by_object.end() ? std::nullopt : std::optional{it->second};
    };
    const Mgr r{&client, id};
    const auto bind = [mgr, pend, r](std::uint32_t binding, say::By by, M::mods mods, std::uint32_t code) {
        auto* m = mgr();
        if (!m) return;
        if (!m->bound.insert(binding).second) return r.post_error(M::error::binding_in_use, "that binding id is still bound");
        pend(say::Bind{binding, by, mods_of(mods), code});
    };

    auto l = std::make_shared<srv::RequestListener<M>>();
    l->on<M::requests::claim>([mgr, ask](std::uint32_t replace) {
        auto* m = mgr();
        if (!m) return;
        // It starts afresh, whatever it said before.
        m->pending.clear();
        m->commit.reset();
        m->bound.clear();
        ask(ask::Claim{replace != 0});
    });
    l->on<M::requests::stop>([this, me, r, mgr] {
        if (!mgr()) return;
        drop_manager(me);
        r.send<M::events::finished>();
    });
    l->on<M::requests::destroy>([this, me] { drop_manager(me); });
    l->on<M::requests::commit>([mgr, ask, r](std::uint32_t serial) {
        auto* m = mgr();
        if (!m) return;
        if (m->commit && static_cast<std::int32_t>(serial - *m->commit) <= 0)
            return r.post_error(M::error::commit_order, "a commit serial did not rise");
        m->commit = serial;
        ask(ask::Commit{serial, std::exchange(m->pending, {})});
    });
    // One output: a size for windows started there is a size for any.
    l->on<M::requests::expect>(
        [pend](wl::Ref<MO>, std::int32_t w, std::int32_t h) { pend(say::Expect{{std::max(0, w), std::max(0, h)}}); });
    l->on<M::requests::focus>([pend, window](wl::Ref<W> w) {
        if (!w) return pend(say::Focus{std::nullopt});
        if (const auto known = window(w.id)) pend(say::Focus{known});
    });
    l->on<M::requests::bind_key>(
        [bind](std::uint32_t b, M::mods mods, std::uint32_t key) { bind(b, say::By::key, mods, key); });
    l->on<M::requests::bind_sym>(
        [bind](std::uint32_t b, M::mods mods, std::uint32_t sym) { bind(b, say::By::sym, mods, sym); });
    l->on<M::requests::bind_button>(
        [bind](std::uint32_t b, M::mods mods, std::uint32_t code) { bind(b, say::By::button, mods, code); });
    l->on<M::requests::unbind>([mgr, pend](std::uint32_t b) {
        if (auto* m = mgr(); m && m->bound.erase(b) != 0) pend(say::Unbind{b});
    });
    l->on<M::requests::handled>([ask](std::uint32_t serial) { ask(ask::Handled{serial}); });
    l->on<M::requests::grab>([ask](wl::Ref<MO>, std::uint32_t shape) { ask(ask::Grab{shape}); });
    l->on<M::requests::ungrab>([ask](wl::Ref<MO>) { ask(ask::Ungrab{}); });
    l->on<M::requests::warp>([pend](wl::Ref<MO>, std::int32_t x, std::int32_t y) { pend(say::Warp{{x, y}}); });
    l->on<M::requests::capabilities>([pend](M::capabilities c) { pend(say::Capabilities{static_cast<std::uint32_t>(c)}); });
    l->on<M::requests::set_property>([ask, r](std::string_view key, std::span<const std::byte> value) {
        if (value.size() > kArray || key.size() > kString) return r.post_error(M::error::too_large, "a property is too large");
        ask(ask::SetProperty{std::nullopt, std::string(key), str(value)});
    });
    l->on<M::requests::reply>([ask, r](std::uint32_t serial, std::span<const std::byte> body) {
        if (body.size() > kArray) return r.post_error(M::error::too_large, "a reply is too large");
        ask(ask::Reply{serial, str(body)});
    });
    client.bind_resource<M, 1>(id, l, version);

    managers_[me].object = {&client, id};
    emit(ev::ManagerJoined{me, peer_of(client)});
}

void Host::announce(ManagerId me, Manager& to, wm::WindowId window) {
    auto* const client = to.object.first;
    const Mgr r{client, to.object.second};
    const id_t id = r.send<M::events::window>();
    const auto pend = [this, me](Saying s) {
        if (const auto it = managers_.find(me); it != managers_.end()) it->second.pending.push_back(std::move(s));
    };
    const auto ask = [this, me](Asking a) {
        if (managers_.contains(me)) emit(ev::ManagerSaid{me, std::move(a)});
    };
    auto l = std::make_shared<srv::RequestListener<W>>();
    l->on<W::requests::destroy>([this, me, id] {
        const auto it = managers_.find(me);
        if (it == managers_.end()) return;
        auto& m = it->second;
        const auto w = m.by_object.find(id);
        if (w == m.by_object.end()) return;
        if (const auto known = m.windows.find(w->second); known != m.windows.end()) known->second.object = 0;
        m.by_object.erase(w);
    });
    l->on<W::requests::place>([pend, window](wl::Ref<MO>, std::int32_t x, std::int32_t y, std::int32_t w, std::int32_t h) {
        // Either side 0: the window's own size, both ways.
        const Size<space::Desktop> size{w, h};
        pend(say::Place{window, {{x, y}, size.empty() ? Size<space::Desktop>{} : size}});
    });
    l->on<W::requests::show>([pend, window] { pend(say::Show{window, true}); });
    l->on<W::requests::hide>([pend, window](W::keep) { pend(say::Show{window, false}); });
    l->on<W::requests::raise>([pend, window] { pend(say::Raise{window}); });
    l->on<W::requests::stack_above>([this, me, pend, window](wl::Ref<W> sibling) {
        const auto it = managers_.find(me);
        if (it == managers_.end()) return;
        if (const auto s = it->second.by_object.find(sibling.id); s != it->second.by_object.end())
            pend(say::Above{window, s->second});
    });
    l->on<W::requests::states>([pend, window](W::states s) { pend(say::States{window, static_cast<std::uint32_t>(s)}); });
    l->on<W::requests::decoration>([](W::decoration) {});
    l->on<W::requests::border>([pend, window](W::edges edges, std::uint32_t width, std::uint32_t argb) {
        const auto px = static_cast<std::int32_t>(std::min(width, 1024u));
        const auto on = px == 0 ? 0 : static_cast<std::uint32_t>(edges) & kAllEdges;
        pend(say::Line{window, on == 0 ? Border{} : Border{on, px, argb}});
    });
    l->on<W::requests::get_decoration>([this, me, window](srv::NewObject<Deco> made, W::layer) {
        const auto it = managers_.find(me);
        if (it != managers_.end()) it->second.decorations.emplace(made.id(), window);
        auto dl = std::make_shared<srv::RequestListener<Deco>>();
        dl->on<Deco::requests::destroy>([this, me, deco = made.id()] {
            if (const auto m = managers_.find(me); m != managers_.end()) m->second.decorations.erase(deco);
        });
        dl->on<Deco::requests::place>([](std::int32_t, std::int32_t, std::int32_t, std::int32_t) {});
        dl->on<Deco::requests::input>([](std::uint32_t) {});
        dl->on<Deco::requests::frame>([](std::uint32_t, std::int32_t, std::int32_t, std::uint32_t, wl::BorrowedFd fd) {
            const wl::OwnedFd closes{fd.get()};
        });
        made.bind<1>(dl);
    });
    l->on<W::requests::close>([ask, window] { ask(ask::Close{window}); });
    l->on<W::requests::set_property>([ask, window, r](std::string_view key, std::span<const std::byte> value) {
        if (value.size() > kArray || key.size() > kString) return r.post_error(M::error::too_large, "a property is too large");
        ask(ask::SetProperty{window, std::string(key), str(value)});
    });
    const auto made = srv::NewObject<W>{client, id, to.object.second}.bind<1>(l);
    to.windows[window].object = id;
    to.by_object[id] = window;
    made.send<W::events::id>(window.value);
}

void Host::drop_manager(ManagerId id) {
    if (managers_.erase(id) != 0) emit(ev::ManagerLeft{id});
}

void Host::handle(const fx::Inform& e) {
    for (const auto id : e.to) {
        // Every object first: a fact about one window may name another.
        for (const auto& f : e.facts)
            if (const auto* w = std::get_if<fact::Window>(&f))
                if (const auto it = managers_.find(id); it != managers_.end() && !it->second.windows.contains(w->window))
                    announce(id, it->second, w->window);
        for (const auto& f : e.facts)
            if (const auto it = managers_.find(id); it != managers_.end()) inform(it->second, f);
    }
}

void Host::inform(Manager& to, const Fact& f) {
    auto* const client = to.object.first;
    const Mgr r{client, to.object.second};
    // Its object for a window; none if it destroyed that.
    const auto win = [&](wm::WindowId w) -> std::optional<Win> {
        const auto it = to.windows.find(w);
        return it == to.windows.end() || it->second.object == 0 ? std::nullopt : std::optional{Win{client, it->second.object}};
    };
    const auto parent = [&](std::optional<wm::WindowId> p) {
        const auto it = p ? to.windows.find(*p) : to.windows.end();
        return wl::Ref<W>{it == to.windows.end() ? 0 : it->second.object};
    };
    match(
        f,
        [&](const fact::Holder& h) {
            r.send<M::events::holder>(h.who == fact::Who::you     ? M::holder::you
                                      : h.who == fact::Who::other ? M::holder::other
                                                                  : M::holder::none);
        },
        [&](const fact::Output& o) {
            if (!to.output_sent) {
                to.output_sent = true;
                to.output = r.send<M::events::output>();
                auto l = std::make_shared<srv::RequestListener<MO>>();
                l->on<MO::requests::destroy>([this, object = to.object, id = to.output] {
                    for (auto& [me, m] : managers_)
                        if (m.object == object && m.output == id) m.output = 0;
                });
                srv::NewObject<MO>{client, to.output, to.object.second}.bind<1>(l).send<MO::events::id>(kOutput);
            }
            if (to.output == 0) return;
            const MOut out{client, to.output};
            if (o.info.name != to.output_name) out.send<MO::events::name>(cut(to.output_name = o.info.name));
            const auto size = o.info.rect.size;
            out.send<MO::events::mode>(size.width, size.height, static_cast<std::uint32_t>(scale_) * 120, 60000u);
            out.send<MO::events::usable>(0, 0, size.width, size.height);
        },
        [&](const fact::Window& w) {
            auto& told = to.windows.at(w.window);
            const auto o = win(w.window);
            if (!o) return;
            const bool fresh = !told.info;
            if (fresh ? !w.info.app_id.empty() : told.info->app_id != w.info.app_id)
                o->send<W::events::app_id>(cut(w.info.app_id));
            if (fresh ? !w.info.title.empty() : told.info->title != w.info.title) o->send<W::events::title>(cut(w.info.title));
            const auto was = fresh ? Hints{} : told.hints;
            if (was.pid != w.hints.pid) o->send<W::events::pid>(w.hints.pid);
            if (was.parent != w.hints.parent) o->send<W::events::parent>(parent(w.hints.parent));
            if (was.min != w.hints.min || was.max != w.hints.max)
                o->send<W::events::size_hints>(w.hints.min.width, w.hints.min.height, w.hints.max.width, w.hints.max.height);
            if (was.frame != w.hints.frame) o->send<W::events::decoration_hint>(static_cast<W::decoration_hint>(w.hints.frame));
            told.info = w.info;
            told.hints = w.hints;
        },
        [&](const fact::Placed& p) {
            if (const auto o = win(p.window)) o->send<W::events::placed>(p.placed ? kOutput : 0u);
        },
        [&](const fact::Drew& d) {
            if (const auto o = win(d.window)) o->send<W::events::dimensions>(d.size.width, d.size.height);
        },
        [&](const fact::Property& p) {
            if (!p.window) r.send<M::events::property>(p.key, bytes(p.value));
            else if (const auto o = win(*p.window)) o->send<W::events::property>(p.key, bytes(p.value));
        },
        [&](const fact::Keyboard& k) {
            r.send<M::events::keyboard>(k.window ? M::keyboard::window : M::keyboard::none, k.window ? k.window->value : 0u);
        },
        [&](const fact::Asks& a) {
            if (const auto o = win(a.window)) o->send<W::events::asks>(static_cast<W::ask>(a.what), a.value);
        },
        [&](const fact::Entered& x) {
            if (const auto o = win(x.window)) o->send<W::events::pointer_entered>();
        },
        [&](const fact::Interacted& x) {
            if (const auto o = win(x.window)) o->send<W::events::interacted>();
        },
        [&](const fact::Closed& x) {
            if (const auto o = win(x.window)) o->send<W::events::closed>();
            std::erase_if(to.decorations, [&](const auto& d) {
                if (d.second != x.window) return false;
                srv::Resource<Deco, 1>{client, d.first}.send<Deco::events::removed>();
                return true;
            });
            // The object stays until it is destroyed, and names nothing.
            to.windows.erase(x.window);
        },
        [&](const fact::Binding& b) {
            if (to.output == 0) return;
            r.send<M::events::binding>(b.serial, b.id, static_cast<M::binding_state>(b.state), b.time != 0 ? b.time : now_ms(),
                                       wl::NonNull<MO>::unchecked(wl::Ref<MO>{to.output}));
        },
        [&](const fact::Drag& d) {
            if (to.output == 0) return;
            r.send<M::events::drag>(wl::NonNull<MO>::unchecked(wl::Ref<MO>{to.output}), wl::fixed::from_int(d.at.x),
                                    wl::fixed::from_int(d.at.y));
        },
        [&](const fact::DragEnd&) {
            if (to.output != 0) r.send<M::events::drag_end>(wl::NonNull<MO>::unchecked(wl::Ref<MO>{to.output}));
        },
        [&](const fact::Message& x) { r.send<M::events::message>(x.serial, cut(x.name), bytes(x.body)); },
        [&](const fact::Settled& s) { r.send<M::events::settled>(s.serial); }, [&](const fact::Update&) { r.send<M::events::update>(); });
}

Event Host::handle(const fx::ReadKeymap& e) {
    const std::string none;
    const auto& text = e.keyboard ? e.keyboard->keymap : keymap_ ? keymap_->text() : none;
    if (!keysyms_ || keysyms_->first != text) {
        auto read = Keymap::keysyms(text);
        if (!read) return ev::KeysymsKnown{e.head, std::nullopt};
        keysyms_.emplace(text, std::move(*read));
    }
    return ev::KeysymsKnown{e.head, keysyms_->second};
}

void Host::handle(const fx::Capabilities& e) {
    capabilities_ = e.bits;
    // Its Configure follows (the session tells every window again).
    for (const auto& [w, key] : windows_)
        if (auto* s = surface(w); s && s->toplevel) send_capabilities(*s);
}

void Host::send_capabilities(Surface& s) {
    using T = wl::proto::xdg_toplevel;
    if (s.toplevel->version < T::events::wm_capabilities::since) return;
    std::vector<std::uint32_t> can;
    const auto say = [&](M::capabilities bit, T::wm_capabilities c) {
        if (capabilities_ & static_cast<std::uint32_t>(bit)) can.push_back(static_cast<std::uint32_t>(c));
    };
    say(M::capabilities::menu, T::wm_capabilities::window_menu);
    say(M::capabilities::maximize, T::wm_capabilities::maximize);
    say(M::capabilities::fullscreen, T::wm_capabilities::fullscreen);
    say(M::capabilities::minimize, T::wm_capabilities::minimize);
    srv::Resource<T, 6>{s.client, s.toplevel->xdg_toplevel}.send<T::events::wm_capabilities>(std::as_bytes(std::span{can}));
}

}  // namespace i4::server
