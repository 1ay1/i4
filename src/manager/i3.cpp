// src/manager/i3.cpp — i3 as a window manager peer (i3.hpp): the wire.
//
// i4_manager_v1's events become the facts of brain.hpp, and its orders become
// requests. What to do about any of it is the brain's.
//
// Tabs and title bars are not drawn yet: they are decorations, which i4d
// accepts and shows to nobody.
#include "i3.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <i4/wl/affine.hpp>
#include <i4/wl/proto/i4_control_v1.hpp>
#include <i4/wl/proto/i4_manager_v1.hpp>
#include <i4/wl/proto/wayland.hpp>
#include <i4/wl/registry.hpp>

#include "brain.hpp"
#include "i4/base/match.hpp"

namespace i4::manager {

namespace {

using namespace i4::wl;
using C = proto::i4_control_v1;
using M = proto::i4_manager_v1;
using MO = proto::i4_manager_output_v1;
using W = proto::i4_window_v1;

struct Core {
    using wl_display = proto::wl_display;
    using wl_registry = proto::wl_registry;
};

std::string str(std::span<const std::byte> b) { return {reinterpret_cast<const char*>(b.data()), b.size()}; }
std::span<const std::byte> bytes(std::string_view s) { return std::as_bytes(std::span{s}); }

M::mods mods_of(wm::Mods m) {
    M::mods out{};
    if (m.has(wm::Mod::shift)) out = out | M::mods::shift;
    if (m.has(wm::Mod::ctrl)) out = out | M::mods::ctrl;
    if (m.has(wm::Mod::alt)) out = out | M::mods::alt;
    if (m.has(wm::Mod::super)) out = out | M::mods::super;
    return out;
}

/// The XKB keysym of a name as wm::normal_key() spells it; 0: not known here.
std::uint32_t keysym(std::string_view name) {
    if (name.size() == 1) return static_cast<unsigned char>(name[0]);
    static constexpr std::array<std::pair<std::string_view, std::uint32_t>, 16> named = {{
        {"Return", 0xff0d}, {"space", 0x20}, {"Escape", 0xff1b}, {"Tab", 0xff09}, {"BackSpace", 0xff08}, {"Delete", 0xffff},
        {"Left", 0xff51}, {"Up", 0xff52}, {"Right", 0xff53}, {"Down", 0xff54}, {"Home", 0xff50}, {"End", 0xff57},
        {"Prior", 0xff55}, {"Next", 0xff56}, {"minus", '-'}, {"semicolon", ';'},
    }};
    const auto it = std::ranges::find(named, name, &std::pair<std::string_view, std::uint32_t>::first);
    return it == named.end() ? 0 : it->second;
}

}  // namespace

struct I3::Impl {
    /// An object of the session's, and its facts until the batch ends: `id`,
    /// which the brain knows it by, may be any of them.
    template <class I, class Facts>
    struct Known {
        Unique<I, 1> object;
        Facts facts{};
        bool passed_on = false;
    };
    using OutputObject = Known<MO, Output>;
    using WindowObject = Known<W, Window>;

    Connection& conn;
    Options options;
    /// Kept: its events outlive the binding.
    Registry<Core> globals;
    Unique<M, 1> role;
    std::optional<Unique<C, 1>> control{};
    M::holder holder = M::holder::none;
    /// The session has said all there is, once.
    bool ready = false;
    std::uint32_t spawns = 0;
    Brain brain{options.settings};
    std::vector<std::unique_ptr<OutputObject>> outputs{};
    std::vector<std::unique_ptr<WindowObject>> windows{};

    [[nodiscard]] bool mine() const { return ready && holder == M::holder::you; }

    /// Where a fact about `k` goes: the brain's own record once it has one.
    Window& at(WindowObject& k) {
        auto* known = k.passed_on ? brain.window(k.facts.id) : nullptr;
        return known ? *known : k.facts;
    }
    Output& at(OutputObject& k) {
        auto* known = k.passed_on ? brain.output(k.facts.id) : nullptr;
        return known ? *known : k.facts;
    }

    void listen() {
        role.on<M::events::holder>([this](M::holder h) {
            const bool was = mine();
            holder = h;
            if (ready && h == M::holder::none) role.send<M::requests::claim>(0u);
            if (!was && mine()) take_over();
        });
        role.on<M::events::output>([this](Ref<MO> o) {
            auto* k = outputs.emplace_back(std::make_unique<OutputObject>(OutputObject{adopt(Proxy<MO, 1>{&conn, o.id})})).get();
            k->object.on<MO::events::id>([k](std::uint32_t id) { k->facts.id = id; });
            k->object.on<MO::events::name>([this, k](std::string_view s) { at(*k).name = s; });
            k->object.on<MO::events::mode>(
                [this, k](std::int32_t w, std::int32_t h, std::uint32_t, std::uint32_t) { at(*k).size = {w, h}; });
            k->object.on<MO::events::usable>(
                [this, k](std::int32_t x, std::int32_t y, std::int32_t w, std::int32_t h) { at(*k).usable = {{x, y}, {w, h}}; });
            k->object.on<MO::events::removed>([this, k] { at(*k).removed = true; });
        });
        role.on<M::events::window>([this](Ref<W> o) {
            auto* k = windows.emplace_back(std::make_unique<WindowObject>(WindowObject{adopt(Proxy<W, 1>{&conn, o.id})})).get();
            k->object.on<W::events::id>([k](std::uint32_t id) { k->facts.id = id; });
            k->object.on<W::events::app_id>([this, k](std::string_view s) { at(*k).app_id = s; });
            k->object.on<W::events::title>([this, k](std::string_view s) { at(*k).title = s; });
            k->object.on<W::events::parent>([this, k](Ref<W> p) { at(*k).dialog = static_cast<bool>(p); });
            k->object.on<W::events::size_hints>([this, k](std::int32_t min_w, std::int32_t min_h, std::int32_t max_w, std::int32_t max_h) {
                at(*k).min = {min_w, min_h};
                at(*k).max = {max_w, max_h};
            });
            k->object.on<W::events::dimensions>([this, k](std::int32_t x, std::int32_t y) { at(*k).drew = {x, y}; });
            k->object.on<W::events::asks>([this, k](W::ask what, std::uint32_t value) {
                if (what == W::ask::fullscreen) at(*k).fullscreen = value != 0;
            });
            k->object.on<W::events::interacted>([this, k] {
                const wm::WindowId id{k->facts.id};
                if (mine() && brain.focus() != id) carry_out(brain.act(wm::ev::WindowActivated{id}).orders);
            });
            k->object.on<W::events::closed>([this, k] { at(*k).closed = true; });
        });
        role.on<M::events::property>([this](std::string_view key, std::span<const std::byte> value) {
            if (value.empty()) brain.properties.erase(std::string(key));
            else brain.properties[std::string(key)] = str(value);
        });
        role.on<M::events::update>([this] {
            pass_on();
            if (!std::exchange(ready, true)) {
                if (holder == M::holder::none || options.replace) role.send<M::requests::claim>(options.replace ? 1u : 0u);
            } else if (mine()) {
                carry_out(brain.update());
            } else if (holder == M::holder::other) {
                brain.watch();
            }
            drop_gone();
        });
        role.on<M::events::binding>([this](std::uint32_t asked, std::uint32_t id, M::binding_state is, std::uint32_t, auto) {
            if (is == M::binding_state::pressed && mine() && id < options.bindings.size())
                carry_out(brain.act(wm::ev::Run{options.bindings[id].script}).orders);
            if (is != M::binding_state::interrupted) role.send<M::requests::handled>(asked);
        });
        role.on<M::events::message>([this](std::uint32_t asked, std::string_view name, std::span<const std::byte> body) {
            const auto said = mine() ? brain.answer(name, str(body)) : Brain::Answered{{}, "not the window manager"};
            carry_out(said.orders);
            role.send<M::requests::reply>(asked, bytes(said.text).first(std::min(said.text.size(), kLargest)));
        });
        if (control)
            control->on<C::events::failed>([](std::uint32_t, std::string_view why) {
                std::fprintf(stderr, "i4-wm: could not start a program: %.*s\n", static_cast<int>(why.size()), why.data());
            });
    }

    /// The batch is whole: what it introduced is the brain's now.
    void pass_on() {
        for (auto& o : outputs)
            if (!std::exchange(o->passed_on, true)) brain.outputs.push_back(o->facts);
        for (auto& w : windows)
            if (!std::exchange(w->passed_on, true)) brain.windows.push_back(w->facts);
    }
    /// Destroy the objects of what the brain has forgotten.
    void drop_gone() {
        std::erase_if(outputs, [&](const auto& o) { return o->passed_on && !brain.output(o->facts.id); });
        std::erase_if(windows, [&](const auto& w) { return w->passed_on && !brain.window(w->facts.id); });
    }

    void take_over() {
        role.send<M::requests::capabilities>(M::capabilities::fullscreen);
        for (std::size_t i = 0; i < options.bindings.size(); ++i) {
            const auto& b = options.bindings[i];
            if (wm::lookup(options.bindings, b.chord) != &b.script) continue;  // a later one overrides it
            if (const auto sym = keysym(b.chord.key))
                role.send<M::requests::bind_sym>(static_cast<std::uint32_t>(i), mods_of(b.chord.mods), sym);
            else
                std::fprintf(stderr, "i4-wm: no key is called %s: binding ignored\n", b.chord.key.c_str());
        }
        carry_out(brain.take_over());
        drop_gone();
    }

    void carry_out(const Orders& orders) {
        const auto with = [&](std::uint32_t id, auto&& f) {
            const auto it = std::ranges::find(windows, id, [](const auto& w) { return w->facts.id; });
            if (it != windows.end()) f((*it)->object);
        };
        using S = W::states;
        for (const auto& o : orders)
            match(
                o,
                [&](const order::Place& x) {
                    const auto out = std::ranges::find(outputs, x.output, [](const auto& k) { return k->facts.id; });
                    if (out == outputs.end()) return;
                    with(x.window, [&](auto& w) {
                        w.template send<W::requests::place>((*out)->object.proxy(), x.rect.origin.x, x.rect.origin.y, x.rect.size.width,
                                                            x.rect.size.height);
                    });
                },
                [&](const order::Show& x) {
                    with(x.window, [&](auto& w) {
                        if (x.shown) w.template send<W::requests::show>();
                        else w.template send<W::requests::hide>(W::keep::warm);
                    });
                },
                [&](const order::States& x) {
                    // Tiled on every edge: no client shadows, corners or resize handles.
                    with(x.window, [&](auto& w) {
                        w.template send<W::requests::states>(x.fullscreen ? S::fullscreen
                                                                          : S::tiled_left | S::tiled_right | S::tiled_top | S::tiled_bottom);
                    });
                },
                [&](const order::Border& x) {
                    with(x.window, [&](auto& w) {
                        w.template send<W::requests::border>(W::edges::top | W::edges::bottom | W::edges::left | W::edges::right,
                                                             static_cast<std::uint32_t>(x.width), x.argb);
                    });
                },
                [&](const order::Raise& x) { with(x.window, [&](auto& w) { w.template send<W::requests::raise>(); }); },
                [&](const order::Focus& x) {
                    Ref<W> to{};
                    with(x.window, [&](auto& w) { to = w.ref(); });
                    role.send<M::requests::focus>(to);
                },
                [&](const order::Expect& x) { role.send<M::requests::expect>(Ref<MO>{}, x.size.width, x.size.height); },
                [&](const order::Commit& x) { role.send<M::requests::commit>(x.serial); },
                [&](const order::Close& x) { with(x.window, [&](auto& w) { w.template send<W::requests::close>(); }); },
                [&](const order::Spawn& x) {
                    if (control) control->send<C::requests::spawn>(++spawns, x.command, x.output);
                },
                [&](const order::Store& x) { role.send<M::requests::set_property>(x.key, bytes(x.value)); });
    }
};

std::unique_ptr<I3> I3::attach(Connection& conn, Options options) {
    auto globals = Registry<Core>::discover(conn, Proxy<proto::wl_display>{&conn, 1});
    auto role = globals.bind<M, 1>();
    if (!role) return nullptr;
    auto control = globals.bind<C, 1>();
    auto impl = std::make_unique<Impl>(Impl{conn, std::move(options), std::move(globals), adopt(*role)});
    if (control) impl->control.emplace(adopt(*control));
    impl->listen();
    return std::unique_ptr<I3>(new I3(std::move(impl)));
}

I3::I3(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
I3::~I3() = default;

std::optional<bool> I3::manages() const {
    if (impl_->mine()) return true;
    if (impl_->ready && impl_->holder == M::holder::other) return false;
    return std::nullopt;
}

}  // namespace i4::manager
