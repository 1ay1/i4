#pragma once
// src/server/turn.hpp — one update of the Session, while it is being made.
//
// Private to session*.cpp. A Turn gathers the effects of one event, and what
// it changed that managers are to hear, which goes out last as one batch.

#include <vector>

#include "session.hpp"

namespace i4::server {

struct Turn {
    using Cmd = Session::Cmd;
    using Model = Session::Model;

    explicit Turn(Model& model) : m(model) {}

    Model& m;
    std::vector<Cmd> out;

    void run(Cmd c) { out.push_back(std::move(c)); }

    /// State every manager peer hears of, in the batch that ends this turn.
    void news(Fact f) {
        if (!m.managers.empty()) news_.push_back({std::move(f), false});
    }
    /// The same, but for the one that manages: it is what that one decided.
    void decided(Fact f) {
        if (!m.managers.empty()) news_.push_back({std::move(f), true});
    }
    /// Not state, so no part of a batch: at once, to all of them, or to one.
    void tell_all(Fact f);
    void tell(ManagerId to, Fact f);
    /// To the peer that manages, if one does.
    void tell_manager(Fact f);

    [[nodiscard]] Cmd done();

private:
    struct News {
        Fact fact;
        bool decided;
    };
    std::vector<News> news_;
};

// session.cpp

/// The peer that manages, if one does.
[[nodiscard]] std::optional<ManagerId> peer_manager(const Session::Model& m);
[[nodiscard]] bool builtin_manages(const Session::Model& m);
/// After the desk changed: tell clients, presenters and managers what is new.
void publish(Turn& t);
/// Every open menu goes, but those of `window`.
void dismiss(Turn& t, std::optional<wm::WindowId> window);
/// After the State changed: the desk's output is the State's, and its
/// windows go where the built-in manager says, if it is the one that manages.
void sync(Turn& t);
/// Apply one event to the State: broadcast it, carry out its effects, sync.
/// Returns how each command in it went (wm::ev::Run; nothing otherwise).
std::vector<wm::Result> step(Turn& t, wm::Event e);

// session_input.cpp

/// Input from a device: to a binding, to whoever has the pointer or the
/// keyboard, or behind what is being held.
void input(Turn& t, Session::Said said);
/// Go on with the input that was held.
void resume(Turn& t);
/// The head is going: what it sent and what it holds down is settled.
void let_go(Turn& t, HeadId head);
/// The manager takes the pointer, or gives it back (i4_manager_v1.grab).
void grab(Turn& t, std::uint32_t shape);
void ungrab(Turn& t);
/// Ask what `head`'s keys are, if it types, a manager has bindings, and it
/// is not known.
void want_keysyms(Turn& t, HeadId head);

// session_manager.cpp

/// `next` manages from here on, starting afresh.
void manage(Turn& t, Session::Manager next);
/// Whoever manages for the person at i4-head: a head came or went.
void heads_changed(Turn& t);
/// `window` drew (or is gone): whichever commits waited for only that are
/// settled.
void drew(Turn& t, wm::WindowId window);

}  // namespace i4::server
