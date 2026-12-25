// src/manager/wire.cpp — i4_manager_v1, as values (wire.hpp).
#include "wire.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <i4/wl/affine.hpp>
#include <i4/wl/proto/i4_control_v1.hpp>
#include <i4/wl/proto/i4_manager_v1.hpp>
#include <i4/wl/proto/wayland.hpp>
#include <i4/wl/registry.hpp>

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

struct Wire::Impl {
    /// An object of the session's, and what it has said of itself. `id`,
    /// which it is known by, may be any of that, so nothing goes on before
    /// the batch ends.
    template <class I, class Record>
    struct Known {
        Unique<I, 1> object;
        Record facts{};
        bool changed = true;
    };
    using OutputObject = Known<MO, Output>;
    using WindowObject = Known<W, Window>;

    Connection& conn;
    std::function<void(News)> hear;
    /// Kept: its events outlive the binding.
    Registry<Core> globals;
    Unique<M, 1> role;
    std::optional<Unique<C, 1>> control{};
    std::uint32_t spawns = 0;
    std::vector<std::unique_ptr<OutputObject>> outputs{};
    std::vector<std::unique_ptr<WindowObject>> windows{};
    Properties properties{};

    void listen() {
        role.on<M::events::holder>([this](M::holder h) {
            // Of what a window can ask, i3 does fullscreen.
            if (h == M::holder::you) role.send<M::requests::capabilities>(M::capabilities::fullscreen);
            hear(news::Held{h == M::holder::you ? Holder::you : h == M::holder::other ? Holder::other : Holder::none});
        });
        role.on<M::events::output>([this](Ref<MO> o) {
            auto* k = outputs.emplace_back(std::make_unique<OutputObject>(OutputObject{adopt(Proxy<MO, 1>{&conn, o.id})})).get();
            const auto facts = [k]() -> Output& { return k->changed = true, k->facts; };
            k->object.on<MO::events::id>([facts](std::uint32_t id) { facts().id = id; });
            k->object.on<MO::events::name>([facts](std::string_view s) { facts().name = s; });
            k->object.on<MO::events::mode>(
                [facts](std::int32_t w, std::int32_t h, std::uint32_t, std::uint32_t) { facts().size = {w, h}; });
            k->object.on<MO::events::usable>(
                [facts](std::int32_t x, std::int32_t y, std::int32_t w, std::int32_t h) { facts().usable = {{x, y}, {w, h}}; });
            k->object.on<MO::events::removed>([facts] { facts().removed = true; });
        });
        role.on<M::events::window>([this](Ref<W> o) {
            auto* k = windows.emplace_back(std::make_unique<WindowObject>(WindowObject{adopt(Proxy<W, 1>{&conn, o.id})})).get();
            const auto facts = [k]() -> Window& { return k->changed = true, k->facts; };
            k->object.on<W::events::id>([facts](std::uint32_t id) { facts().id = id; });
            k->object.on<W::events::app_id>([facts](std::string_view s) { facts().app_id = s; });
            k->object.on<W::events::title>([facts](std::string_view s) { facts().title = s; });
            k->object.on<W::events::parent>([this, facts](Ref<W> p) {
                auto& f = facts();
                f.dialog = static_cast<bool>(p);
                const auto it = std::ranges::find_if(windows, [&](const auto& w) { return p && w->object.ref().id == p.id; });
                f.parent = it == windows.end() ? 0 : (*it)->facts.id;
            });
            k->object.on<W::events::decoration_hint>(
                // (Chrome prefers its own, and draws it whatever it is told.)
                [facts](W::decoration_hint h) {
                    facts().own_frame = h == W::decoration_hint::client_only || h == W::decoration_hint::prefers_client;
                });
            k->object.on<W::events::size_hints>([facts](std::int32_t min_w, std::int32_t min_h, std::int32_t max_w, std::int32_t max_h) {
                facts().min = {min_w, min_h};
                facts().max = {max_w, max_h};
            });
            k->object.on<W::events::dimensions>([facts](std::int32_t x, std::int32_t y) { facts().drew = {x, y}; });
            k->object.on<W::events::asks>([facts](W::ask what, std::uint32_t value) {
                if (what == W::ask::fullscreen) facts().fullscreen = value != 0;
                facts().asked.push_back({static_cast<Ask>(what), value});
            });
            k->object.on<W::events::interacted>([this, k] { hear(news::Interacted{k->facts.id}); });
            k->object.on<W::events::closed>([facts] { facts().closed = true; });
        });
        role.on<M::events::property>(
            [this](std::string_view key, std::span<const std::byte> value) { properties[std::string(key)] = str(value); });
        role.on<M::events::update>([this] { end_batch(); });
        role.on<M::events::binding>([this](std::uint32_t asked, std::uint32_t id, M::binding_state is, std::uint32_t, auto) {
            if (is != M::binding_state::interrupted) hear(news::Chord{asked, id, is == M::binding_state::pressed});
        });
        role.on<M::events::message>([this](std::uint32_t asked, std::string_view name, std::span<const std::byte> body) {
            hear(news::Message{asked, std::string(name), str(body)});
        });
        if (control)
            control->on<C::events::failed>([](std::uint32_t, std::string_view why) {
                std::fprintf(stderr, "i4: could not start a program: %.*s\n", static_cast<int>(why.size()), why.data());
            });
    }

    void end_batch() {
        news::Batch batch;
        for (auto& o : outputs)
            if (std::exchange(o->changed, false)) batch.facts.outputs.push_back(o->facts);
        for (auto& w : windows)
            if (std::exchange(w->changed, false)) {
                batch.facts.windows.push_back(w->facts);
                w->facts.fullscreen.reset();  // asked once
                w->facts.asked.clear();
            }
        batch.facts.properties = std::exchange(properties, {});
        hear(std::move(batch));
        std::erase_if(outputs, [](const auto& o) { return o->facts.removed; });
        std::erase_if(windows, [](const auto& w) { return w->facts.closed; });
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
                        auto s = x.fullscreen ? S::fullscreen : S::tiled_left | S::tiled_right | S::tiled_top | S::tiled_bottom;
                        if (x.maximized) s = s | S::maximized;
                        if (x.resizing) s = s | S::resizing;
                        w.template send<W::requests::states>(s);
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
                [&](const order::Store& x) { role.send<M::requests::set_property>(x.key, bytes(x.value)); },
                [&](const order::Capabilities& x) { role.send<M::requests::capabilities>(static_cast<M::capabilities>(x.bits)); },
                [&](const order::Claim& x) { role.send<M::requests::claim>(x.replace ? 1u : 0u); },
                [&](const order::Bind& x) {
                    if (const auto sym = keysym(x.chord.key)) role.send<M::requests::bind_sym>(x.id, mods_of(x.chord.mods), sym);
                    else std::fprintf(stderr, "i4: no key is called %s: binding ignored\n", x.chord.key.c_str());
                },
                [&](const order::Handled& x) { role.send<M::requests::handled>(x.asked); },
                [&](const order::Reply& x) { role.send<M::requests::reply>(x.asked, bytes(x.text)); });
    }
};

std::unique_ptr<Wire> Wire::attach(Connection& conn, std::function<void(News)> hear) {
    auto globals = Registry<Core>::discover(conn, Proxy<proto::wl_display>{&conn, 1});
    auto role = globals.bind<M, 1>();
    if (!role) return nullptr;
    auto control = globals.bind<C, 1>();
    auto impl = std::make_unique<Impl>(Impl{conn, std::move(hear), std::move(globals), adopt(*role)});
    if (control) impl->control.emplace(adopt(*control));
    impl->listen();
    return std::unique_ptr<Wire>(new Wire(std::move(impl)));
}

Wire::Wire(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Wire::~Wire() = default;
void Wire::carry_out(const Orders& orders) { impl_->carry_out(orders); }

}  // namespace i4::manager
