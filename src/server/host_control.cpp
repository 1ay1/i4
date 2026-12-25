// src/server/host_control.cpp — the peers' socket: i4's own protocols.
//
// Beside the socket applications connect to, i4d listens on a second one
// that they never see, and serves protocols/i4/*.xml there on the Wayland
// wire (docs/DESIGN.md): a peer is a plain Wayland client. Served so far are
// i4_input_v1 (host_input.cpp), i4_presenter_v1 (host_presenter.cpp),
// i4_manager_v1 (host_manager.cpp) and, here, i4_control_v1: start a program,
// list what can be started, hear notices, and say something to the window
// manager, whichever it is.
#include <algorithm>

#include <i4/wl/proto/i4_control_v1.hpp>
#include <i4/wl/proto/i4_input_v1.hpp>
#include <i4/wl/proto/i4_manager_v1.hpp>
#include <i4/wl/proto/i4_presenter_v1.hpp>

#include "host.hpp"

namespace i4::server {

namespace {

using C = wl::proto::i4_control_v1;
using Control = srv::Resource<C, 1>;

/// A Wayland message is at most this long in every implementation.
constexpr std::size_t kMessage = 4096;
/// And an array argument i4d sends at most this (i4-control-v1.xml).
constexpr std::size_t kArray = 2048;

}  // namespace

void Host::publish_peer_globals() {
    peers_.add_global<C>(1, [this](srv::Client& c, std::uint32_t v, id_t id) { bind_control(c, v, id); });
    peers_.add_global<wl::proto::i4_input_v1>(1, [this](srv::Client& c, std::uint32_t v, id_t id) { bind_input(c, v, id); });
    peers_.add_global<wl::proto::i4_presenter_v1>(
        1, [this](srv::Client& c, std::uint32_t v, id_t id) { bind_presenter(c, v, id); });
    peers_.add_global<wl::proto::i4_manager_v1>(1, [this](srv::Client& c, std::uint32_t v, id_t id) { bind_manager(c, v, id); });
}

void Host::forget_peer(srv::Client& c) {
    std::erase_if(controls_, [&](const Key& k) { return k.first == &c; });
    std::erase_if(app_watchers_, [&](const Key& k) { return k.first == &c; });
    std::erase_if(tells_, [&](const auto& t) { return t.second.first.first == &c; });
    std::vector<Key> gone;
    for (const auto& [device, d] : devices_)
        if (device.first == &c) gone.push_back(device);
    for (const auto& device : gone) drop_device(device);
    gone.clear();
    for (const auto& [output, o] : presenters_)
        if (output.first == &c) gone.push_back(output);
    for (const auto& output : gone) drop_output(output);
    std::vector<ManagerId> managers;
    for (const auto& [id, m] : managers_)
        if (m.object.first == &c) managers.push_back(id);
    for (const auto id : managers) drop_manager(id);
    peer_ids_.erase(&c);
    carriers_.erase(&c);
}

void Host::bind_control(srv::Client& client, std::uint32_t version, id_t id) {
    auto l = std::make_shared<srv::RequestListener<C>>();
    l->on<C::requests::spawn>([this, &client, id](std::uint32_t serial, std::string_view command, std::uint32_t) {
        const Control r{&client, id};
        if (command.find_first_not_of(" \t\n") == std::string_view::npos) return r.send<C::events::failed>(serial, "no command");
        auto answer = handle(fx::Spawn{std::string(command)});
        const auto& launched = std::get<ev::Launched>(answer);
        const auto it = launches_.find(launched.launch);
        if (launched.started && it != launches_.end())
            r.send<C::events::spawned>(serial, static_cast<std::int32_t>(it->second.process.id()));
        else
            r.send<C::events::failed>(serial, "the program could not be started");
        // The session follows it like any launch: it says so if it dies.
        emit(std::move(answer));
    });
    l->on<C::requests::tell>(
        [this, &client, id](std::uint32_t serial, std::string_view name, std::span<const std::byte> body) {
            const auto ticket = ++next_tell_;
            tells_[ticket] = {Key{&client, id}, serial};
            emit(ev::Tell{ticket, std::string(name), std::string(reinterpret_cast<const char*>(body.data()), body.size())});
        });
    l->on<C::requests::watch_apps>([this, &client, id] {
        const Key k{&client, id};
        if (std::ranges::find(app_watchers_, k) != app_watchers_.end()) return;
        app_watchers_.push_back(k);
        send_apps(client, id);
    });
    l->on<C::requests::destroy>([this, &client, id] {
        const Key k{&client, id};
        std::erase(controls_, k);
        std::erase(app_watchers_, k);
        std::erase_if(tells_, [&](const auto& t) { return t.second.first == k; });
    });
    client.bind_resource<C, 1>(id, l, version);
    controls_.emplace_back(&client, id);
}

void Host::send_apps(srv::Client& c, id_t control) {
    if (!apps_) return;  // the first scan is still running: they follow it
    const Control r{&c, control};
    for (const auto& a : *apps_) {
        const auto fixed = a.id.size() + a.name.size() + a.exec.size() + 64;
        if (fixed > kMessage) continue;
        const std::string_view comment = fixed + a.comment.size() > kMessage ? std::string_view{} : std::string_view{a.comment};
        r.send<C::events::app>(a.id, a.name, comment, a.exec, a.terminal ? 1u : 0u);
    }
    r.send<C::events::apps_done>();
}

void Host::handle(const fx::Apps& e) {
    apps_ = e.apps;
    for (const auto& [client, id] : app_watchers_) send_apps(*client, id);
}

void Host::handle(const fx::Notice& e) {
    const auto text = std::string_view{e.text}.substr(0, kMessage / 2);
    for (const auto& [client, id] : controls_) Control{client, id}.send<C::events::notice>(text);
}

void Host::handle(const fx::Told& e) {
    const auto it = tells_.find(e.ticket);
    if (it == tells_.end()) return;  // whoever asked has gone
    const auto [who, serial] = it->second;
    tells_.erase(it);
    if (!e.answered) return Control{who.first, who.second}.send<C::events::untold>(serial);
    const auto body = std::as_bytes(std::span{e.body}).first(std::min(e.body.size(), kArray));
    Control{who.first, who.second}.send<C::events::told>(serial, body);
}

}  // namespace i4::server
