// src/manager/brain.cpp — i3 as a window manager peer, without the wire
// (brain.hpp).
//
// Facts are only noted, until update() ends the batch; then reconcile() makes
// the State agree with what there is. Taking over is the same step: the State
// is the one the last manager left (or an empty one), and what changed since
// is applied to it.
#include "brain.hpp"

#include <algorithm>
#include <cstring>
#include <utility>

#include "i4/base/match.hpp"
#include "i4/link/wire.hpp"
#include "i4/wm/arrange.hpp"

namespace i4::manager {

namespace {

using Desktop = space::Desktop;

// -- the tree, kept on the session ------------------------------------------------
//
// In values of at most kLargest bytes, "i3.0", "i3.1", ... Each starts with a
// Header, so a tree written by another build, or only half written, is seen
// to be one and ignored: the windows are then arranged afresh.

struct Header {
    std::uint64_t shape;
    std::uint32_t revision, parts;
};
constexpr std::size_t kPart = kLargest - sizeof(Header);

std::string part_key(std::size_t i) { return "i3." + std::to_string(i); }

std::optional<Header> header(const Properties& all, std::size_t i) {
    const auto it = all.find(part_key(i));
    Header h{};
    if (it == all.end() || it->second.size() < sizeof h) return std::nullopt;
    std::memcpy(&h, it->second.data(), sizeof h);
    return h;
}

/// What the session tells every manager anyway is not kept (and a title that
/// changes writes nothing).
std::string pack(wm::State s) {
    for (auto& [id, w] : s.windows) w.info = {};
    for (auto& u : s.unplaced) u.info = {};
    const auto b = link::encode(s);
    return {reinterpret_cast<const char*>(b.data()), b.size()};
}

std::optional<wm::State> unpack(const Properties& all) {
    const auto first = header(all, 0);
    if (!first || first->shape != link::fingerprint<wm::State>) return std::nullopt;
    std::string whole;
    for (std::size_t i = 0; i < first->parts; ++i) {
        const auto h = header(all, i);
        if (!h || h->shape != first->shape || h->revision != first->revision) return std::nullopt;
        whole.append(all.find(part_key(i))->second, sizeof(Header));
    }
    auto s = link::decode<wm::State>(std::as_bytes(std::span{whole}));
    if (!s || !wm::check(*s)) return std::nullopt;
    return std::move(*s);
}

}  // namespace

Window* Brain::window(std::uint32_t id) {
    const auto it = std::ranges::find(windows, id, &Window::id);
    return it == windows.end() ? nullptr : &*it;
}

Output* Brain::output(std::uint32_t id) {
    const auto it = std::ranges::find(outputs, id, &Output::id);
    return it == outputs.end() ? nullptr : &*it;
}

void Brain::note(Facts facts) {
    for (auto& o : facts.outputs) {
        if (auto* known = output(o.id)) {
            o.left = known->left;
            *known = std::move(o);
        } else {
            outputs.push_back(std::move(o));
        }
    }
    for (auto& w : facts.windows) {
        if (auto* known = window(w.id)) {
            w.told = known->told;
            if (!w.fullscreen) w.fullscreen = known->fullscreen;
            *known = std::move(w);
        } else {
            windows.push_back(std::move(w));
        }
    }
    for (auto& [key, value] : facts.properties)
        if (value.empty()) properties.erase(key);
        else properties[key] = std::move(value);
}

Orders Brain::take_over() {
    auto left = unpack(properties);
    state_ = left ? std::move(*left) : wm::State{};
    if (state_.settings != settings_) (void)wm::apply(state_, wm::ev::Configure{settings_});
    for (auto& w : windows) w.told.reset();
    serial_ = 0;
    order_.clear();
    focus_.reset();
    expected_ = {};
    saved_.clear();
    // Go on numbering from the last manager, or a tree half written by each
    // could pass for a whole one.
    if (const auto h = header(properties, 0)) revision_ = std::max(revision_, h->revision);
    Orders out;
    reconcile();
    commit(out, true);
    forget();
    return out;
}

Orders Brain::update() {
    Orders out;
    reconcile();
    commit(out);
    forget();
    return out;
}

void Brain::watch() {
    // What a window asks is for whoever manages then to answer.
    for (auto& w : windows) w.fullscreen.reset();
    forget();
}

void Brain::forget() {
    std::erase_if(windows, [](const auto& w) { return w.closed; });
    std::erase_if(outputs, [](const auto& o) { return o.removed; });
}

/// Make the State agree with the outputs and windows there are.
void Brain::reconcile() {
    std::int32_t left = 0;
    std::vector<std::string> names;
    for (auto& o : outputs) {
        if (o.removed || o.size.empty()) continue;
        // The State knows outputs by name.
        if (o.name.empty() || std::ranges::contains(names, o.name)) o.name += "#" + std::to_string(o.id);
        names.push_back(o.name);
        o.left = left;
        left += o.size.width;
        const auto area = o.usable.size.empty() ? Rect<Desktop>{{}, o.size} : o.usable;
        const wm::OutputInfo info{o.name, {{o.left + area.origin.x, area.origin.y}, area.size}};
        const auto known = std::ranges::find_if(state_.outputs, [&](const auto& x) { return x.second.info.name == info.name; });
        if (known == state_.outputs.end()) (void)wm::apply(state_, wm::ev::OutputAdded{info});
        else if (known->second.info != info) (void)wm::apply(state_, wm::ev::OutputChanged{info});
    }
    std::vector<std::string> gone;
    for (const auto& [id, o] : state_.outputs)
        if (!std::ranges::contains(names, o.info.name)) gone.push_back(o.info.name);
    for (auto& name : gone) (void)wm::apply(state_, wm::ev::OutputRemoved{std::move(name)});

    std::vector<wm::WindowId> closed;
    const auto look = [&](wm::WindowId id) {
        if (const auto* w = window(id.value); !w || w->closed) closed.push_back(id);
    };
    for (const auto& [id, w] : state_.windows) look(id);
    for (const auto& u : state_.unplaced) look(u.id);
    for (const auto id : closed) (void)wm::apply(state_, wm::ev::WindowUnmapped{id});

    for (auto& w : windows) {
        if (w.closed) continue;
        const wm::WindowId id{w.id};
        const auto known = state_.windows.find(id);
        const auto waiting = std::ranges::find(state_.unplaced, id, &wm::Unplaced::id);
        const bool is_new = known == state_.windows.end() && waiting == state_.unplaced.end();
        const bool floats = w.dialog || (!w.min.empty() && w.min == w.max);
        // A floating one is hidden until it has drawn, and so said how big it is.
        if (is_new && floats && w.drew.empty()) continue;
        wm::WindowInfo info{w.app_id, w.title, floats ? std::optional{w.drew} : std::nullopt, floats};
        if (is_new) {
            (void)wm::apply(state_, wm::ev::WindowMapped{id, std::move(info)});
        } else {
            const auto& was = known != state_.windows.end() ? known->second.info : waiting->info;
            if (was != info) (void)wm::apply(state_, wm::ev::WindowChanged{id, std::move(info)});
        }
        // i3's fullscreen is of the focused container.
        if (const auto on = std::exchange(w.fullscreen, std::nullopt)) {
            const auto it = state_.windows.find(id);
            if (it != state_.windows.end() && state_.focus == it->second.con)
                (void)wm::apply(state_, wm::ev::Run{{wm::cmd::SetFullscreen{*on ? wm::Toggle::enable : wm::Toggle::disable}}});
        }
    }
}

Brain::Acted Brain::act(const wm::Event& event) {
    auto done = wm::apply(state_, event);
    Acted out;
    for (auto& effect : done.effects)
        match(
            effect,
            [&](wm::fx::Spawn& s) {
                const auto* o = state_.focus ? output_of(*state_.focus) : nullptr;
                out.orders.push_back(order::Spawn{std::move(s.command), o ? o->id : 0});
            },
            [&](wm::fx::Close& c) { out.orders.push_back(order::Close{c.window.value}); });
    commit(out.orders);
    out.results = std::move(done.results);
    return out;
}

Brain::Answered Brain::answer(std::string_view name, std::string_view body) {
    if (name == "get_tree") return {{}, wm::overview(state_)};
    if (name != "command") return {{}, "unknown message: " + std::string(name)};
    auto script = wm::parse(body);
    if (!script) return {{}, wm::complaint(script.error())};
    auto done = act(wm::ev::Run{std::move(*script)});
    return {std::move(done.orders), wm::complaint(done.results)};
}

const Output* Brain::output_of(wm::ConId con) const {
    const auto& name = state_.outputs.at(state_.workspaces.at(state_.cons.at(con).workspace).output).info.name;
    const auto it = std::ranges::find_if(outputs, [&](const auto& o) { return !o.removed && o.name == name; });
    return it == outputs.end() ? nullptr : &*it;
}

/// The size the next window will get, were it an ordinary one.
Size<Desktop> Brain::next_size() const {
    if (state_.outputs.empty()) return {};
    auto then = state_;
    const wm::WindowId next{~0u};
    (void)wm::apply(then, wm::ev::WindowMapped{next, {}});
    const auto a = wm::arrange(then);
    for (const auto& sc : a.screens)
        for (const auto& t : sc.tiles)
            if (t.window == next) return t.content.size;
    const auto it = std::ranges::find(a.hidden, next, &wm::Tile::window);
    return it == a.hidden.end() ? Size<Desktop>{} : it->content.size;
}

/// Say what differs from what was said, in one commit; nothing if nothing
/// does, unless `always`.
void Brain::commit(Orders& out, bool always) {
    const auto a = wm::arrange(state_);
    const auto before = out.size();
    std::vector<std::uint32_t> now;
    const auto put = [&](const wm::Tile& t, bool shown) {
        auto* w = window(t.window.value);
        const auto* o = output_of(t.con);
        if (!w || !o) return;
        if (shown) now.push_back(w->id);
        // Never 0: that would ask the application to choose.
        const Rect<Desktop> rect{{t.content.origin.x - o->left, t.content.origin.y},
                                 {std::max(1, t.content.size.width), std::max(1, t.content.size.height)}};
        const Window::Told next{o->id, rect, shown, t.layer == wm::Layer::fullscreen, t.focused,
                                std::max(0, t.content.origin.x - t.frame.origin.x)};
        const auto was = std::exchange(w->told, next);
        if (!was || was->output != next.output || was->rect != next.rect) out.push_back(order::Place{w->id, o->id, rect});
        if (!was || was->shown != next.shown) out.push_back(order::Show{w->id, shown});
        if (!was || was->fullscreen != next.fullscreen) out.push_back(order::States{w->id, next.fullscreen});
        if (!was || was->border != next.border || was->focused != next.focused)
            out.push_back(order::Border{w->id, next.border, next.focused ? wm::kFocusedColour : wm::kUnfocusedColour});
    };
    for (const auto& sc : a.screens)
        for (const auto& t : sc.tiles) put(t, true);
    for (const auto& t : a.hidden) put(t, false);
    // With no output left a window is nowhere.
    if (a.screens.empty())
        for (auto& w : windows)
            if (const auto was = std::exchange(w.told, std::nullopt); was && was->shown) out.push_back(order::Show{w.id, false});

    if (now != order_) {
        for (const auto id : now) out.push_back(order::Raise{id});
        order_ = std::move(now);
    }
    if (a.keyboard_focus != focus_) {
        focus_ = a.keyboard_focus;
        out.push_back(order::Focus{focus_ ? focus_->value : 0});
    }
    if (const auto next = next_size(); next != expected_) {
        expected_ = next;
        out.push_back(order::Expect{next});
    }
    if (always || out.size() != before) out.push_back(order::Commit{++serial_});
    save(out);
}

void Brain::save(Orders& out) {
    auto packed = pack(state_);
    if (packed == saved_) return;
    saved_ = std::move(packed);
    const Header h{link::fingerprint<wm::State>, ++revision_, static_cast<std::uint32_t>((saved_.size() + kPart - 1) / kPart)};
    const auto store = [&](std::string key, std::string value) {
        if (value.empty()) properties.erase(key);
        else properties[key] = value;
        out.push_back(order::Store{std::move(key), std::move(value)});
    };
    for (std::size_t i = 0; i < h.parts; ++i) {
        std::string value(sizeof h, '\0');
        std::memcpy(value.data(), &h, sizeof h);
        store(part_key(i), value.append(saved_, i * kPart, kPart));
    }
    for (std::size_t i = h.parts; properties.contains(part_key(i)); ++i) store(part_key(i), {});
}

}  // namespace i4::manager
