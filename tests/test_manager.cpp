// tests/test_manager.cpp — a window manager that is a peer, under
// jaal::headless.
//
// What i4_manager_v1 promises (protocols/i4/i4-manager-v1.xml), kept by the
// session with no socket and no clock but the test's: who manages, that a
// commit takes effect whole, where a bound chord goes and what waits for its
// answer, when a commit is settled, and what is left when a manager goes.
#include <algorithm>
#include <chrono>

#include <jaal/host/headless.hpp>

#include "check.hpp"
#include "i4/base/match.hpp"
#include "i4/wm/command.hpp"
#include "server/session.hpp"

using namespace i4;
using namespace i4::server;
using namespace std::chrono_literals;

namespace {

using H = jaal::headless<Session>;
using Desktop = space::Desktop;

constexpr ManagerId kOne{1}, kTwo{2};
constexpr PeerId kPeerOne{1}, kPeerTwo{2}, kPeerOther{9};
constexpr wm::WindowId kA{1}, kB{2};
constexpr std::uint32_t kKeyJ = 36, kKeyK = 37, kLeft = 0x110;

template <class D>
auto all(H& h) {
    auto v = h.template effects<D>();
    h.record().clear();
    return v;
}

/// The facts of type F told to `to`, in order. (Nothing is cleared.)
template <class F>
std::vector<F> heard(H& h, ManagerId to = kOne) {
    std::vector<F> out;
    for (const auto& i : h.effects<do_inform>())
        if (std::ranges::find(i.to, to) != i.to.end())
            for (const auto& f : i.facts)
                if (const auto* x = std::get_if<F>(&f)) out.push_back(*x);
    return out;
}

void says(H& h, Asking a, ManagerId who = kOne) { h.send(ev::ManagerSaid{who, std::move(a)}); }
void commit(H& h, std::uint32_t serial, std::vector<Saying> s, ManagerId who = kOne) { says(h, ask::Commit{serial, std::move(s)}, who); }

void open(H& h, wm::WindowId w, std::string name) { h.send(ev::Mapped{w, {name, name, {}, false}}); }

/// A session with an output, one manager peer that has claimed, and an input
/// device on another connection.
constexpr HeadId kDevice{7};
void managed(H& h) {
    h.send(ev::OutputReady{{"A", {0, 0, 1000, 800}}});
    h.send(ev::HeadJoined{kDevice, kPeerOther});
    h.send(ev::ManagerJoined{kOne, kPeerOne});
    says(h, ask::Claim{false});
    h.record().clear();
}

/// kA on the left half, shown and focused; kB on the right, shown.
std::vector<Saying> side_by_side() {
    return {say::Place{kA, {0, 0, 500, 800}},   say::Show{kA, true}, say::Place{kB, {500, 0, 500, 800}},
            say::Show{kB, true},                say::Focus{kA}};
}

void key(H& h, std::uint32_t code, bool pressed, wm::Mods mods = {}, HeadId from = kDevice) {
    h.send(ev::HeadSaid{from, link::up::Key{code, pressed, mods}, 5, mods});
}
void button(H& h, bool pressed, wm::Mods mods = {}) { h.send(ev::HeadSaid{kDevice, link::up::Button{kLeft, pressed}, 5, mods}); }
void point(H& h, std::int32_t x, std::int32_t y) { h.send(ev::HeadSaid{kDevice, link::up::Motion{{x, y}}}); }

}  // namespace

TEST(a_peer_that_binds_hears_everything_there_is) {
    H h;
    h.send(ev::OutputReady{{"A", {0, 0, 1000, 800}}});
    open(h, kA, "a");
    h.send(ev::Committed{kA, 1, {996, 796}});
    h.record().clear();
    h.send(ev::ManagerJoined{kOne, kPeerOne});
    const auto told = h.effects<do_inform>();
    CHECK(told.size() == 1 && told.at(0).to == std::vector{kOne});
    CHECK(heard<fact::Holder>(h).at(0).who == fact::Who::none);
    CHECK(heard<fact::Output>(h).size() == 1 && heard<fact::Output>(h).at(0).info.rect.size == (Size<Desktop>{1000, 800}));
    CHECK(heard<fact::Window>(h).size() == 1 && heard<fact::Window>(h).at(0).info.app_id == "a");
    CHECK(heard<fact::Placed>(h).at(0).placed);
    CHECK(heard<fact::Drew>(h).at(0).size == (Size<Desktop>{996, 796}));
    CHECK(heard<fact::Keyboard>(h).at(0).window == kA);
    CHECK(is<fact::Update>(told.at(0).facts.back()));
}

TEST(until_somebody_claims_the_one_inside_manages) {
    H h;
    h.send(ev::OutputReady{{"A", {0, 0, 1000, 800}}});
    h.send(ev::ManagerJoined{kOne, kPeerOne});
    h.record().clear();
    // Not the manager: what it says is ignored.
    open(h, kA, "a");
    CHECK(h.effects<do_configure>().size() == 1);
    h.record().clear();
    commit(h, 1, {say::Place{kA, {0, 0, 10, 10}}});
    CHECK(h.record().count() == 0);
    // It claims, and nothing moves until it commits.
    says(h, ask::Claim{false});
    CHECK(heard<fact::Holder>(h).size() == 1 && heard<fact::Holder>(h).at(0).who == fact::Who::you);
    CHECK(h.effects<do_configure>().empty() && h.effects<do_scene>().empty());
    h.record().clear();
    commit(h, 1, {say::Place{kA, {0, 0, 10, 10}}});
    CHECK(h.effects<do_configure>().size() == 1 && h.effects<do_configure>().at(0).size == (Size<Desktop>{10, 10}));
}

TEST(a_claim_takes_what_somebody_holds_only_with_replace) {
    H h;
    managed(h);
    h.send(ev::ManagerJoined{kTwo, kPeerTwo});
    CHECK(heard<fact::Holder>(h, kTwo).at(0).who == fact::Who::other);
    h.record().clear();
    says(h, ask::Claim{false}, kTwo);
    CHECK(heard<fact::Holder>(h, kTwo).size() == 1 && heard<fact::Holder>(h, kTwo).at(0).who == fact::Who::other);
    CHECK(heard<fact::Holder>(h, kOne).empty());
    h.record().clear();
    says(h, ask::Claim{true}, kTwo);
    CHECK(heard<fact::Holder>(h, kTwo).at(0).who == fact::Who::you);
    CHECK(heard<fact::Holder>(h, kOne).at(0).who == fact::Who::other);
}

TEST(a_new_window_is_hidden_and_sized_by_what_was_expected) {
    H h;
    managed(h);
    open(h, kA, "a");
    // Nothing expected: it chooses. Its manager hears of it in one batch.
    auto conf = h.effects<do_configure>();
    CHECK(conf.size() == 1 && conf.at(0).size == Size<Desktop>{} && !conf.at(0).activated);
    CHECK(heard<fact::Window>(h).size() == 1 && heard<fact::Update>(h).size() == 1);
    auto scene = all<do_scene>(h);
    CHECK(scene.size() == 1 && !scene.at(0).nodes.at(0).shown);

    commit(h, 1, {say::Expect{{500, 800}}});
    h.record().clear();
    open(h, kB, "b");
    conf = all<do_configure>(h);
    CHECK(conf.size() == 1 && conf.at(0).window == kB && conf.at(0).size == (Size<Desktop>{500, 800}));
    // Placed at that size: nothing new is said to it but that it is active.
    commit(h, 2, {say::Place{kB, {0, 0, 500, 800}}, say::Show{kB, true}});
    CHECK(h.effects<do_configure>().empty());
}

TEST(a_commit_takes_effect_whole) {
    H h;
    managed(h);
    open(h, kA, "a");
    open(h, kB, "b");
    h.record().clear();
    auto s = side_by_side();
    s.push_back(say::States{kA, states::tiled | states::maximized});
    s.push_back(say::Line{kA, {kAllEdges, 3, 0xff00ff00}});
    s.push_back(say::Above{kA, kB});
    commit(h, 1, s);
    const auto conf = h.effects<do_configure>();
    CHECK(conf.size() == 2 && conf.at(0).window == kA && conf.at(0).activated && !conf.at(1).activated);
    CHECK(conf.at(0).states == (states::tiled | states::maximized) && conf.at(1).states == 0);
    CHECK(h.effects<do_keyboard_focus>().size() == 1 && h.effects<do_keyboard_focus>().at(0).window == kA);
    const auto scene = all<do_scene>(h);
    CHECK_EQ(scene.size(), 1u);
    const auto& n = scene.at(0).nodes;
    CHECK(n.at(0).window == kB && n.at(1).window == kA && n.at(1).border == (Border{kAllEdges, 3, 0xff00ff00}));
    CHECK(n.at(1).rect == (Rect<Desktop>{0, 0, 500, 800}) && n.at(1).shown);
    // A window that is gone, and one that never was: ignored.
    commit(h, 2, {say::Place{wm::WindowId{99}, {0, 0, 1, 1}}, say::Focus{wm::WindowId{99}}});
    CHECK(h.effects<do_configure>().empty() && h.effects<do_keyboard_focus>().empty());
}

TEST(a_window_that_chooses_its_size_is_as_big_as_it_draws) {
    H h;
    managed(h);
    open(h, kA, "a");
    commit(h, 1, {say::Place{kA, {40, 30, 0, 0}}, say::Show{kA, true}});
    h.record().clear();
    h.send(ev::Committed{kA, 1, {300, 200}});
    CHECK(heard<fact::Drew>(h).at(0).size == (Size<Desktop>{300, 200}));
    const auto scene = all<do_scene>(h);
    CHECK(scene.size() == 1 && scene.at(0).nodes.at(0).rect == (Rect<Desktop>{40, 30, 300, 200}));
}

TEST(a_commit_is_settled_when_every_shown_window_has_drawn_for_it) {
    H h;
    managed(h);
    open(h, kA, "a");
    open(h, kB, "b");
    h.record().clear();
    commit(h, 1, side_by_side());
    auto conf = h.effects<do_configure>();
    CHECK(heard<fact::Settled>(h).empty());
    h.send(ev::Committed{kA, 1, {500, 800}, conf.at(0).number});
    // One it drew before it knew: does not count.
    h.send(ev::Committed{kB, 1, {500, 800}, 0});
    CHECK(heard<fact::Settled>(h).empty());
    h.send(ev::Committed{kB, 2, {500, 800}, conf.at(1).number});
    CHECK(heard<fact::Settled>(h).size() == 1 && heard<fact::Settled>(h).at(0).serial == 1);
    h.record().clear();
    // Nothing resized: at once.
    commit(h, 2, {say::Focus{kB}});
    CHECK(heard<fact::Settled>(h).size() == 1 && heard<fact::Settled>(h).at(0).serial == 2);
    h.record().clear();
    // An application that does not draw is waited for 100 ms, and what
    // came after it is not settled first.
    commit(h, 3, {say::Place{kA, {0, 0, 400, 800}}});
    commit(h, 4, {say::Focus{kA}});
    h.advance(99ms);
    CHECK(heard<fact::Settled>(h).empty());
    h.advance(2ms);
    CHECK(heard<fact::Settled>(h).at(0).serial == 3);
    // Commit 4 was waiting for the same window; it has its own 100 ms, by
    // now also over.
    CHECK(heard<fact::Settled>(h).size() == 2 && heard<fact::Settled>(h).at(1).serial == 4);
    h.record().clear();
    // A window that closes is not waited for.
    commit(h, 5, {say::Place{kA, {0, 0, 300, 800}}});
    CHECK(heard<fact::Settled>(h).empty());
    h.send(ev::Unmapped{kA});
    CHECK(heard<fact::Settled>(h).size() == 1);
}

TEST(a_bound_chord_goes_to_the_manager_and_holds_what_follows) {
    H h;
    managed(h);
    open(h, kA, "a");
    open(h, kB, "b");
    auto s = side_by_side();
    s.push_back(say::Bind{5, say::By::key, wm::Mod::super, kKeyJ});
    commit(h, 1, s);
    h.record().clear();
    // Without its modifier it is a key like any other.
    key(h, kKeyJ, true);
    key(h, kKeyJ, false);
    CHECK(all<do_key>(h).size() == 2);

    key(h, kKeyJ, true, wm::Mod::super);
    auto fired = heard<fact::Binding>(h);
    CHECK(fired.size() == 1 && fired.at(0).id == 5 && fired.at(0).state == fact::Press::pressed && fired.at(0).time == 5);
    CHECK(h.effects<do_key>().empty());
    // Typed right after, before the manager answers: it waits.
    key(h, kKeyK, true);
    CHECK(h.effects<do_key>().empty() && h.effects<do_hold>().size() == 1);
    commit(h, 2, {say::Focus{kB}});
    CHECK(h.effects<do_key>().empty());
    says(h, ask::Handled{fired.at(0).serial});
    // The key that was held goes where the chord put the focus.
    CHECK(h.effects<do_key>().size() == 1 && h.effects<do_key>().at(0).code == kKeyK);
    CHECK(h.effects<do_keyboard_focus>().size() == 1 && h.effects<do_keyboard_focus>().at(0).window == kB);
    // And it interrupted the chord that is still down.
    CHECK(heard<fact::Binding>(h).size() == 2 && heard<fact::Binding>(h).at(1).state == fact::Press::interrupted &&
          heard<fact::Binding>(h).at(1).serial == 0);
    h.record().clear();
    // Its release is the manager's too, whatever is held by then.
    key(h, kKeyJ, false);
    CHECK(heard<fact::Binding>(h).size() == 1 && heard<fact::Binding>(h).at(0).state == fact::Press::released);
    CHECK(h.effects<do_key>().empty());
}

TEST(a_manager_that_does_not_answer_holds_input_for_200_ms) {
    H h;
    managed(h);
    commit(h, 1, {say::Bind{1, say::By::key, {}, kKeyJ}});
    h.record().clear();
    key(h, kKeyJ, true);
    key(h, kKeyK, true);
    h.advance(199ms);
    CHECK(h.effects<do_key>().empty());
    h.advance(2ms);
    CHECK(h.effects<do_key>().size() == 1 && h.effects<do_hold>().size() == 2 && !h.effects<do_hold>().at(1).on);
}

TEST(a_binding_by_symbol_reads_the_keymap_it_was_typed_on) {
    H h;
    managed(h);
    commit(h, 1, {say::Bind{1, say::By::sym, wm::Mod::super, 'n'}});
    // The session's keys are not known here: the host is asked.
    const auto asked = all<do_read_keymap>(h);
    CHECK(asked.size() == 1 && asked.at(0).head == kDevice);
    Keysyms k;
    k.sym.resize(64);
    k.sym[kKeyJ] = 'n';
    k.super = 64;
    h.send(ev::KeysymsKnown{kDevice, k});
    // Its modifiers arrive as masks of that keymap.
    h.send(ev::HeadSaid{kDevice, link::up::Modifiers{64, 0, 0, 0}});
    key(h, kKeyJ, true);
    CHECK(heard<fact::Binding>(h).size() == 1);
    // Another keymap: read again.
    h.send(ev::HeadSaid{kDevice, link::up::Keyboard{"other", 25, 600}});
    says(h, ask::Handled{heard<fact::Binding>(h).at(0).serial});
    CHECK(h.effects<do_read_keymap>().size() == 1);
}

TEST(a_manager_does_not_get_its_own_keys_back) {
    H h;
    managed(h);
    const HeadId mine{8};
    h.send(ev::HeadJoined{mine, kPeerOne});
    commit(h, 1, {say::Bind{1, say::By::key, {}, kKeyJ}});
    h.record().clear();
    key(h, kKeyJ, true, {}, mine);
    CHECK(heard<fact::Binding>(h).empty() && h.effects<do_key>().size() == 1);
}

TEST(a_grab_takes_the_pointer_until_the_button_is_up) {
    H h;
    managed(h);
    open(h, kA, "a");
    commit(h, 1, {say::Place{kA, {0, 0, 500, 800}}, say::Show{kA, true}, say::Bind{1, say::By::button, wm::Mod::super, kLeft}});
    point(h, 100, 100);
    CHECK(heard<fact::Entered>(h).size() == 1);
    h.record().clear();
    button(h, true, wm::Mod::super);
    point(h, 120, 130);  // held: the grab begins where the press was
    const auto fired = heard<fact::Binding>(h);
    CHECK(fired.size() == 1 && h.effects<do_button>().empty() && heard<fact::Interacted>(h).empty());
    says(h, ask::Grab{13});
    says(h, ask::Handled{fired.at(0).serial});
    const auto drags = heard<fact::Drag>(h);
    CHECK(drags.size() == 2 && drags.at(0).at == (Point<Desktop>{100, 100}) && drags.at(1).at == (Point<Desktop>{120, 130}));
    CHECK(h.effects<do_cursor>().size() == 1 && h.effects<do_cursor>().at(0).shape == 13);
    CHECK(h.effects<do_pointer_at>().size() == 1 && !h.effects<do_pointer_at>().at(0).window);
    h.record().clear();
    button(h, false);
    CHECK(heard<fact::DragEnd>(h).size() == 1 && h.effects<do_button>().empty());
    // The application has the pointer again.
    CHECK(h.effects<do_pointer_at>().size() == 1 && h.effects<do_pointer_at>().at(0).window == kA);
    h.record().clear();
    // With nothing down there is nothing to take.
    says(h, ask::Handled{0});
    says(h, ask::Grab{13});
    CHECK(heard<fact::DragEnd>(h).size() == 1 && h.effects<do_cursor>().empty());
}

TEST(a_click_is_heard_and_not_consumed) {
    H h;
    managed(h);
    open(h, kA, "a");
    commit(h, 1, {say::Place{kA, {0, 0, 500, 800}}, say::Show{kA, true}});
    point(h, 10, 10);
    h.record().clear();
    button(h, true);
    CHECK(heard<fact::Interacted>(h).size() == 1 && h.effects<do_button>().size() == 1);
    // Focus is the manager's to move.
    CHECK(h.effects<do_keyboard_focus>().empty());
}

TEST(tell_reaches_the_manager_and_its_reply_the_one_who_asked) {
    H h;
    managed(h);
    h.send(ev::Tell{3, "command", "layout spiral"});
    CHECK(heard<fact::Message>(h).size() == 1 && heard<fact::Message>(h).at(0).body == "layout spiral");
    CHECK(h.effects<do_told>().empty());
    says(h, ask::Reply{3, "done"});
    CHECK(h.effects<do_told>().size() == 1 && h.effects<do_told>().at(0).answered && h.effects<do_told>().at(0).body == "done");
    h.record().clear();
    // Asked, and the manager goes: there is no answer, and then nobody to ask.
    h.send(ev::Tell{4, "command", "x"});
    h.send(ev::ManagerLeft{kOne});
    h.send(ev::Tell{5, "command", "x"});
    const auto told = h.effects<do_told>();
    CHECK(told.size() == 2 && !told.at(0).answered && told.at(0).ticket == 4 && !told.at(1).answered && told.at(1).ticket == 5);
}

TEST(a_successor_finds_what_the_manager_kept) {
    H h;
    managed(h);
    open(h, kA, "a");
    says(h, ask::SetProperty{std::nullopt, "tree", "H[a]"});
    says(h, ask::SetProperty{kA, "mark", "x"});
    says(h, ask::SetProperty{kA, "gone", "x"});
    says(h, ask::SetProperty{kA, "gone", ""});
    // Its own words are not said back to it.
    CHECK(heard<fact::Property>(h).empty());
    h.record().clear();
    h.send(ev::ManagerJoined{kTwo, kPeerTwo});
    const auto kept = heard<fact::Property>(h, kTwo);
    CHECK(kept.size() == 2 && kept.at(0).window == kA && kept.at(0).value == "x" && !kept.at(1).window && kept.at(1).value == "H[a]");
}

TEST(when_a_manager_goes_everything_stays_and_a_new_window_waits) {
    H h;
    managed(h);
    open(h, kA, "a");
    commit(h, 1, {say::Place{kA, {0, 0, 500, 800}}, say::Show{kA, true}, say::Focus{kA}, say::Bind{1, say::By::key, {}, kKeyJ}});
    h.send(ev::ManagerJoined{kTwo, kPeerTwo});
    key(h, kKeyJ, true);
    key(h, kKeyK, true);
    h.record().clear();
    h.send(ev::ManagerLeft{kOne});
    CHECK(h.effects<do_configure>().empty() && h.effects<do_scene>().empty() && h.effects<do_keyboard_focus>().empty());
    CHECK(heard<fact::Holder>(h, kTwo).size() == 1 && heard<fact::Holder>(h, kTwo).at(0).who == fact::Who::none);
    // What was held for it goes on; the release of the chord it took does not.
    CHECK(h.effects<do_key>().size() == 1 && h.effects<do_key>().at(0).code == kKeyK);
    h.record().clear();
    key(h, kKeyJ, false);
    CHECK(h.effects<do_key>().empty());
    // Its bindings are gone with it.
    key(h, kKeyJ, true);
    CHECK(h.effects<do_key>().size() == 1);
    h.record().clear();
    open(h, kB, "b");
    const auto scene = h.effects<do_scene>();
    CHECK(scene.size() == 1 && scene.at(0).nodes.at(0).window == kA && scene.at(0).nodes.at(0).shown && !scene.at(0).nodes.at(1).shown);
}

TEST(the_manager_follows_the_person_to_i4_head) {
    H h;
    managed(h);
    open(h, kA, "a");
    commit(h, 1, {say::Place{kA, {0, 0, 10, 10}}, say::Show{kA, true}});
    const HeadId head{1};
    h.send(ev::HeadJoined{head});
    h.send(ev::HeadSaid{head, link::up::Hello{link::protocol}});
    h.record().clear();
    // It says how big it is: that is not somebody using it.
    h.send(ev::HeadSaid{head, link::up::Request{link::Nonce{1}, wm::ev::OutputChanged{{"A", {0, 0, 1200, 900}}}}});
    CHECK(heard<fact::Holder>(h).empty() && h.effects<do_configure>().empty());
    CHECK(heard<fact::Output>(h).size() == 1 && heard<fact::Output>(h).at(0).info.rect.size == (Size<Desktop>{1200, 900}));
    h.record().clear();
    // A chord is.
    h.send(ev::HeadSaid{head, link::up::Request{link::Nonce{2}, wm::ev::Run{*wm::parse("focus left")}}});
    CHECK(heard<fact::Holder>(h).size() == 1 && heard<fact::Holder>(h).at(0).who == fact::Who::other);
    const auto conf = h.effects<do_configure>();
    CHECK(conf.size() == 1 && conf.at(0).size == (Size<Desktop>{1196, 896}));
    // And to have it back the peer must say replace.
    h.record().clear();
    says(h, ask::Claim{false});
    CHECK(heard<fact::Holder>(h).at(0).who == fact::Who::other);
    says(h, ask::Claim{true});
    CHECK(heard<fact::Holder>(h).at(1).who == fact::Who::you);
    // The peer goes, and somebody is at i4-head: its manager goes on.
    h.record().clear();
    commit(h, 1, {say::Place{kA, {0, 0, 10, 10}}});
    h.record().clear();
    h.send(ev::ManagerLeft{kOne});
    CHECK(h.effects<do_configure>().size() == 1 && h.effects<do_configure>().at(0).size == (Size<Desktop>{1196, 896}));
}

TEST(a_device_that_leaves_with_a_chord_down_lets_go_of_it) {
    H h;
    managed(h);
    commit(h, 1, {say::Bind{1, say::By::key, {}, kKeyJ}});
    h.record().clear();
    key(h, kKeyJ, true);
    says(h, ask::Handled{heard<fact::Binding>(h).at(0).serial});
    key(h, kKeyK, true);
    h.record().clear();
    h.send(ev::HeadLeft{kDevice});
    CHECK(heard<fact::Binding>(h).size() == 1 && heard<fact::Binding>(h).at(0).state == fact::Press::released);
    CHECK(h.effects<do_key>().size() == 1 && h.effects<do_key>().at(0).code == kKeyK && !h.effects<do_key>().at(0).pressed);
}
