// src/manager/manager.cpp — who manages the session (manager.hpp).
#include "manager.hpp"

#include <utility>

#include "i4/base/match.hpp"

namespace i4::manager {

namespace {

void append(Orders& to, Orders more) {
    to.insert(to.end(), std::make_move_iterator(more.begin()), std::make_move_iterator(more.end()));
}

}  // namespace

std::optional<bool> Manager::manages() const {
    if (mine()) return true;
    if (attached_ && holder_ == Holder::other && !claiming_) return false;
    return std::nullopt;
}

Orders Manager::claim(bool replace) {
    claiming_ = true;
    return {order::Claim{replace}};
}

Orders Manager::hear(News news) {
    return match(
        std::move(news),
        [&](news::Held h) -> Orders {
            const bool was = mine();
            holder_ = h.by;
            claiming_ = false;
            if (!was && mine()) return take_over();
            if (attached_ && h.by == Holder::none && options_.claims) return claim(false);
            return {};
        },
        [&](news::Batch b) -> Orders {
            brain_.note(std::move(b.facts));
            if (!std::exchange(attached_, true)) {
                if (holder_ == Holder::you) return take_over();
                if (options_.claims && (holder_ == Holder::none || options_.replace)) return claim(options_.replace);
                return {};
            }
            if (mine()) return brain_.update();
            if (holder_ == Holder::other || !options_.claims) brain_.watch();
            return {};
        },
        [&](news::Interacted i) -> Orders {
            const wm::WindowId id{i.window};
            if (!mine() || brain_.focus() == id) return {};
            return brain_.act(wm::ev::WindowActivated{id}).orders;
        },
        [&](news::Chord c) -> Orders {
            Orders out;
            if (c.pressed && mine() && c.id < options_.bindings.size())
                out = brain_.act(wm::ev::Run{options_.bindings[c.id].script}).orders;
            out.push_back(order::Handled{c.asked});
            return out;
        },
        [&](news::Message m) -> Orders {
            auto said = mine() ? brain_.answer(m.name, m.body) : Brain::Answered{{}, "not the window manager"};
            said.orders.push_back(order::Reply{m.asked, said.text.substr(0, kLargest)});
            return std::move(said.orders);
        });
}

Orders Manager::act(wm::Event event) {
    if (mine()) return brain_.act(event).orders;
    if (!attached_ || !options_.claims) return {};
    waiting_.push_back(std::move(event));
    if (waiting_.size() > 1) return {};
    return claim(true);
}

Orders Manager::take_over() {
    Orders out;
    for (std::size_t i = 0; i < options_.bindings.size(); ++i) {
        const auto& b = options_.bindings[i];
        if (wm::lookup(options_.bindings, b.chord) != &b.script) continue;  // a later one overrides it
        out.push_back(order::Bind{static_cast<std::uint32_t>(i), b.chord});
    }
    append(out, brain_.take_over());
    for (auto& event : std::exchange(waiting_, {})) append(out, brain_.act(event).orders);
    return out;
}

}  // namespace i4::manager
