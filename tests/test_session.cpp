// tests/test_session.cpp — i4d's decisions, under jaal::headless.
//
// The Session is a jaal program with no fd in it, so every rule it keeps is
// checked here by sending it events and reading the effects it returns:
// what gets configured, who gets keyboard focus, which head hears what,
// when a client's frame callbacks fire. No socket, no client, no clock.
#include <jaal/host/headless.hpp>

#include "check.hpp"
#include "i4/base/match.hpp"
#include "server/session.hpp"

using namespace i4;
using namespace i4::server;

namespace {

using H = jaal::headless<Session>;

wm::OutputInfo output() { return {"A", {0, 0, 1000, 800}}; }
wm::WindowInfo app(std::string name) { return {name, name + " title", {}, false}; }

template <class D>
auto all(H& h) {
    auto v = h.template effects<D>();
    h.record().clear();
    return v;
}

/// A head that has said hello and been welcomed.
HeadId attach(H& h, std::uint32_t n = 1) {
    const HeadId id{n};
    h.send(ev::HeadJoined{id});
    h.send(ev::HeadSaid{id, link::up::Hello{link::protocol}});
    return id;
}

}  // namespace

TEST(a_new_window_is_configured_to_its_tile_and_focused) {
    H h;
    h.send(ev::OutputReady{output()});
    h.record().clear();
    h.send(ev::Mapped{wm::WindowId{1}, app("a")});
    const auto conf = h.effects<do_configure>();
    CHECK_EQ(conf.size(), 1u);
    CHECK(conf.at(0).window == wm::WindowId{1});
    CHECK_EQ(conf.at(0).size, (Size<space::Desktop>{996, 796}));  // the frame minus its 2px border
    CHECK(conf.at(0).activated);
    const auto focus = h.effects<do_keyboard_focus>();
    CHECK(focus.size() == 1 && focus.at(0).window == wm::WindowId{1});
}

TEST(only_what_changed_is_configured) {
    H h;
    h.send(ev::OutputReady{output()});
    h.send(ev::Mapped{wm::WindowId{1}, app("a")});
    h.record().clear();
    h.send(ev::Mapped{wm::WindowId{2}, app("b")});
    // a shrinks and loses activation, b appears: two configures, no more.
    const auto conf = all<do_configure>(h);
    CHECK_EQ(conf.size(), 2u);
    // A title change moves nothing.
    h.send(ev::Retitled{wm::WindowId{2}, app("b2")});
    CHECK(h.effects<do_configure>().empty());
}

TEST(with_no_head_frames_are_released_at_once) {
    H h;
    h.send(ev::OutputReady{output()});
    h.send(ev::Mapped{wm::WindowId{1}, app("a")});
    h.record().clear();
    h.send(ev::Committed{wm::WindowId{1}, 1});
    const auto done = h.effects<do_frames_done>();
    CHECK(done.size() == 1 && done.at(0).generation == 1);
    CHECK(h.effects<do_share>().empty());
}

TEST(with_a_head_frames_wait_until_it_has_shown_them) {
    H h;
    h.send(ev::OutputReady{output()});
    h.send(ev::Mapped{wm::WindowId{1}, app("a")});
    const auto head = attach(h);
    h.record().clear();

    h.send(ev::Committed{wm::WindowId{1}, 7});
    CHECK(h.effects<do_frames_done>().empty());
    const auto share = all<do_share>(h);
    CHECK(share.size() == 1 && share.at(0).to == std::vector<HeadId>{head});

    h.send(ev::HeadSaid{head, link::up::Shown{wm::WindowId{1}, 7}});
    const auto done = h.effects<do_frames_done>();
    CHECK(done.size() == 1 && done.at(0).generation == 7);
}

TEST(a_head_is_welcomed_with_the_state_and_hears_every_event) {
    H h;
    h.send(ev::OutputReady{output()});
    h.send(ev::Mapped{wm::WindowId{1}, app("a")});
    h.record().clear();
    const auto head = attach(h);
    auto sent = all<do_send>(h);
    CHECK_EQ(sent.size(), 3u);  // Welcome, what it can launch, how the pointer looks
    const auto* welcome = std::get_if<link::down::Welcome>(&sent.at(0).message);
    CHECK(welcome != nullptr);
    CHECK(welcome && welcome->state == h.model().session.state());
    CHECK(sent.size() == 3 && is<link::down::Apps>(sent.at(1).message));
    CHECK(sent.size() == 3 && is<link::down::Cursor>(sent.at(2).message));

    h.send(ev::Mapped{wm::WindowId{2}, app("b")});
    sent = all<do_send>(h);
    CHECK(sent.size() == 1 && sent.at(0).to == std::vector<HeadId>{head});
    CHECK(sent.size() == 1 && is<link::down::Applied>(sent.at(0).message));
}

TEST(a_head_from_another_build_is_refused_and_dropped) {
    H h;
    h.send(ev::OutputReady{output()});
    h.send(ev::HeadJoined{HeadId{1}});
    h.record().clear();
    h.send(ev::HeadSaid{HeadId{1}, link::up::Hello{link::protocol ^ 1}});
    const auto sent = h.effects<do_send>();
    CHECK(sent.size() == 1 && is<link::down::Refused>(sent.at(0).message));
    CHECK_EQ(h.effects<do_drop>().size(), 1u);
    CHECK(h.model().heads.empty());
}

TEST(found_apps_go_to_every_welcomed_head) {
    H h;
    h.send(ev::OutputReady{output()});
    const auto head = attach(h);
    h.record().clear();
    h.send(ev::AppsFound{{link::App{"foot", "Foot", "Terminal", "foot", false}}});
    const auto sent = h.effects<do_send>();
    CHECK(sent.size() == 1 && sent.at(0).to == std::vector<HeadId>{head});
    const auto* apps = sent.empty() ? nullptr : std::get_if<link::down::Apps>(&sent.at(0).message);
    CHECK(apps && apps->apps.size() == 1 && apps->apps.front().name == "Foot");
}

TEST(a_head_request_is_applied_broadcast_and_obeyed) {
    H h;
    h.send(ev::OutputReady{output()});
    h.send(ev::Mapped{wm::WindowId{1}, app("a")});
    h.send(ev::Mapped{wm::WindowId{2}, app("b")});
    const auto head = attach(h);
    h.record().clear();

    h.send(ev::HeadSaid{head, link::up::Request{link::Nonce{1}, wm::ev::Run{*wm::parse("focus left")}}});
    const auto sent = h.effects<do_send>();
    CHECK_EQ(sent.size(), 1u);
    const auto* applied = sent.empty() ? nullptr : std::get_if<link::down::Applied>(&sent.at(0).message);
    CHECK(applied && applied->by == link::Nonce{1});
    const auto focus = h.effects<do_keyboard_focus>();
    CHECK(focus.size() == 1 && focus.at(0).window == wm::WindowId{1});
}

TEST(kill_asks_the_client_and_exec_spawns) {
    H h;
    h.send(ev::OutputReady{output()});
    h.send(ev::Mapped{wm::WindowId{1}, app("a")});
    const auto head = attach(h);
    h.record().clear();
    h.send(ev::HeadSaid{head, link::up::Request{link::Nonce{1}, wm::ev::Run{*wm::parse("kill; exec foot")}}});
    const auto close = h.effects<do_close>();
    CHECK(close.size() == 1 && close.at(0).window == wm::WindowId{1});
    const auto spawn = h.effects<do_spawn>();
    CHECK(spawn.size() == 1 && spawn.at(0).command == "foot");
}

TEST(a_window_that_appears_under_a_still_pointer_gets_it) {
    H h;
    h.send(ev::OutputReady{output()});
    const auto head = attach(h);
    h.send(ev::HeadSaid{head, link::up::Motion{{100, 100}}});  // over nothing yet
    h.record().clear();
    h.send(ev::Mapped{wm::WindowId{1}, app("a")});  // fills the screen: now under it
    const auto at = all<do_pointer_at>(h);
    CHECK(at.size() == 1 && at.at(0).window == wm::WindowId{1});
    // A scroll goes to it without the pointer moving.
    h.record().clear();
    h.send(ev::HeadSaid{head, link::up::Scroll{}});
    CHECK_EQ(h.effects<do_scroll>().size(), 1u);
}

TEST(clicking_a_window_focuses_it_and_input_goes_there) {
    H h;
    h.send(ev::OutputReady{output()});
    h.send(ev::Mapped{wm::WindowId{1}, app("a")});
    h.send(ev::Mapped{wm::WindowId{2}, app("b")});
    const auto head = attach(h);
    h.record().clear();

    h.send(ev::HeadSaid{head, link::up::Motion{{100, 100}}});  // over a, the left half
    const auto at = all<do_pointer_at>(h);
    CHECK(at.size() == 1 && at.at(0).window == wm::WindowId{1});
    CHECK(at.size() == 1 && at.at(0).at == (Point<space::Surface>{98, 98}));

    h.send(ev::HeadSaid{head, link::up::Button{0x110, true}});
    const auto focus = h.effects<do_keyboard_focus>();
    CHECK(focus.size() == 1 && focus.at(0).window == wm::WindowId{1});
    CHECK_EQ(h.effects<do_button>().size(), 1u);

    h.send(ev::HeadSaid{head, link::up::Key{30, true, wm::Mod::shift}});
    const auto keys = h.effects<do_key>();
    CHECK(keys.size() == 1 && keys.at(0).code == 30 && keys.at(0).mods.has(wm::Mod::shift));
}

TEST(an_app_that_opens_nothing_here_is_reported) {
    // Chrome already running on another display: the launched process
    // hands its window over and exits cleanly, having mapped nothing.
    H h;
    h.send(ev::OutputReady{output()});
    const auto head = attach(h);
    h.send(ev::Launched{LaunchId{1}, "/usr/bin/google-chrome-stable --x", true});
    h.record().clear();
    h.send(ev::Exited{LaunchId{1}, false, 0});
    const auto sent = h.effects<do_send>();
    CHECK(sent.size() == 1 && sent.at(0).to == std::vector<HeadId>{head});
    const auto* n = sent.empty() ? nullptr : std::get_if<link::down::Notice>(&sent.at(0).message);
    CHECK(n && n->text.starts_with("google-chrome-stable opened nothing here"));
}

TEST(an_app_that_opened_a_window_exits_quietly) {
    H h;
    h.send(ev::OutputReady{output()});
    attach(h);
    h.send(ev::Launched{LaunchId{1}, "foot", true});
    h.send(ev::Mapped{wm::WindowId{1}, app("foot")});
    h.record().clear();
    h.send(ev::Exited{LaunchId{1}, false, 0});
    CHECK(h.effects<do_send>().empty());
}

TEST(a_failed_launch_says_so) {
    H h;
    h.send(ev::OutputReady{output()});
    attach(h);
    h.send(ev::Launched{LaunchId{1}, "nosuchapp", true});
    h.record().clear();
    h.send(ev::Exited{LaunchId{1}, false, 127});
    const auto sent = h.effects<do_send>();
    const auto* n = sent.empty() ? nullptr : std::get_if<link::down::Notice>(&sent.at(0).message);
    CHECK(n && n->text == "nosuchapp failed (exit 127)");
}

TEST(control_peers_hear_apps_and_notices_with_no_head_attached) {
    // A launcher or a script is a control peer (i4_control_v1): it needs no
    // head to be told what can be started, or that what it started died.
    H h;
    h.send(ev::OutputReady{output()});
    h.record().clear();
    h.send(ev::AppsFound{{link::App{"foot", "Foot", "Terminal", "foot", false}}});
    CHECK(h.effects<do_send>().empty());
    const auto apps = all<do_apps>(h);
    CHECK(apps.size() == 1 && apps.at(0).apps.size() == 1 && apps.at(0).apps.front().id == "foot");

    h.send(ev::Launched{LaunchId{1}, "nosuchapp", true});
    h.send(ev::Exited{LaunchId{1}, false, 127});
    CHECK(h.effects<do_send>().empty());
    auto said = all<do_notice>(h);
    CHECK(said.size() == 1 && said.at(0).text == "nosuchapp failed (exit 127)");

    // With a head attached both hear it, once each.
    attach(h);
    h.send(ev::Launched{LaunchId{2}, "other", false});
    said = h.effects<do_notice>();
    CHECK(said.size() == 1 && said.at(0).text == "could not start other");
    const auto sent = h.effects<do_send>();
    CHECK(std::ranges::count_if(sent, [](const auto& s) { return is<link::down::Notice>(s.message); }) == 1);
}

TEST(a_control_peer_tells_the_window_manager_in_i3s_words) {
    H h;
    h.send(ev::OutputReady{output()});
    h.send(ev::Mapped{wm::WindowId{1}, app("a")});
    h.send(ev::Mapped{wm::WindowId{2}, app("b")});
    h.record().clear();

    // With no head attached the command is run all the same, and answered
    // with nothing: nothing was wrong.
    h.send(ev::Tell{7, "command", "focus left"});
    auto told = h.effects<do_told>();
    CHECK(told.size() == 1 && told.at(0).ticket == 7 && told.at(0).body.empty());
    const auto focus = all<do_keyboard_focus>(h);
    CHECK(focus.size() == 1 && focus.at(0).window == wm::WindowId{1});

    h.send(ev::Tell{8, "get_tree", ""});
    told = all<do_told>(h);
    CHECK(told.size() == 1 && told.at(0).ticket == 8 && told.at(0).body.find("a*") != std::string::npos &&
          told.at(0).body.find('b') != std::string::npos);

    // A typo: said where, and none of it is run.
    h.send(ev::Tell{9, "command", "focus right; frobnicate"});
    CHECK(h.effects<do_keyboard_focus>().empty());
    told = all<do_told>(h);
    CHECK(told.size() == 1 && told.at(0).body.starts_with("at 13: "));

    // A command that cannot be done is named by its place; the rest ran.
    h.send(ev::Tell{10, "command", "focus right; workspace back_and_forth"});
    CHECK(h.effects<do_keyboard_focus>().size() == 1);
    told = all<do_told>(h);
    CHECK(told.size() == 1 && told.at(0).body == "2: no previous workspace");

    h.send(ev::Tell{11, "dance", ""});
    told = all<do_told>(h);
    CHECK(told.size() == 1 && told.at(0).ticket == 11 && told.at(0).body == "unknown message: dance");

    // A head hears of it as a change nobody there asked for.
    const auto head = attach(h);
    h.record().clear();
    h.send(ev::Tell{12, "command", "focus left"});
    const auto sent = h.effects<do_send>();
    const auto* applied = sent.empty() ? nullptr : std::get_if<link::down::Applied>(&sent.at(0).message);
    CHECK(sent.size() == 1 && sent.at(0).to == std::vector<HeadId>{head} && applied && !applied->by);
}

TEST(an_input_device_types_without_being_a_head) {
    // i4_input_v1: a device joins and types, and never says Hello. It is
    // shown nothing; what it types is routed as a head's is.
    H h;
    h.send(ev::OutputReady{output()});
    h.send(ev::Mapped{wm::WindowId{1}, app("a")});
    const HeadId device{7};
    h.send(ev::HeadJoined{device});
    h.record().clear();

    h.send(ev::HeadSaid{device, link::up::Keyboard{"its keymap", 40, 300}});
    const auto layout = all<do_keyboard>(h);
    CHECK(layout.size() == 1 && layout.at(0).keyboard.keymap == "its keymap" && layout.at(0).keyboard.rate == 40);
    h.send(ev::HeadSaid{device, link::up::Key{30, true, {}}});
    auto keys = all<do_key>(h);
    CHECK(keys.size() == 1 && keys.at(0).code == 30 && keys.at(0).pressed);

    // A frame is committed: the device is not a head to show it to.
    h.send(ev::Committed{wm::WindowId{1}, 1});
    CHECK(h.effects<do_share>().empty() && h.effects<do_send>().empty());
    CHECK(all<do_frames_done>(h).size() == 1);

    // It leaves with the key down: the key is let go.
    h.send(ev::HeadLeft{device});
    keys = all<do_key>(h);
    CHECK(keys.size() == 1 && keys.at(0).code == 30 && !keys.at(0).pressed);
}

TEST(presenters_are_told_the_scene_when_it_changes_and_only_then) {
    // fx::Scene is i4_output_v1's display list: a node per window, lowest
    // first, where the window manager put it.
    H h;
    h.send(ev::OutputReady{output()});
    h.record().clear();
    h.send(ev::Mapped{wm::WindowId{1}, app("a")});
    auto scene = all<do_scene>(h);
    CHECK(scene.size() == 1 && scene.at(0).nodes.size() == 1);
    if (scene.size() == 1 && scene.at(0).nodes.size() == 1) {
        const auto& n = scene.at(0).nodes.at(0);
        CHECK(n.window == wm::WindowId{1} && n.shown && n.border.argb != 0 && n.rect.size.width > 0 && n.rect.size.height > 0);
    }
    h.send(ev::Mapped{wm::WindowId{2}, app("b")});
    scene = all<do_scene>(h);
    CHECK(scene.size() == 1 && scene.at(0).nodes.size() == 2);
    if (scene.size() == 1 && scene.at(0).nodes.size() == 2) {
        const auto& n = scene.at(0).nodes;
        CHECK(n.at(0).rect != n.at(1).rect && n.at(0).border != n.at(1).border && n.at(0).shown && n.at(1).shown);
    }
    // New pixels move nothing: nothing is said.
    h.send(ev::Committed{wm::WindowId{1}, 1});
    CHECK(all<do_scene>(h).empty());
    // Another workspace: both are hidden, and still there (kept sized).
    h.send(ev::Tell{1, "command", "workspace 2"});
    scene = all<do_scene>(h);
    CHECK(scene.size() == 1 && scene.at(0).nodes.size() == 2 && !scene.at(0).nodes.at(0).shown && !scene.at(0).nodes.at(1).shown);
    h.send(ev::Unmapped{wm::WindowId{1}});
    scene = all<do_scene>(h);
    CHECK(scene.size() == 1 && scene.at(0).nodes.size() == 1 && scene.at(0).nodes.at(0).window == wm::WindowId{2});
}

TEST(the_cursor_goes_to_every_head_and_to_new_ones_at_once) {
    H h;
    h.send(ev::OutputReady{output()});
    const auto one = attach(h, 1);
    h.record().clear();
    const link::down::Cursor text{link::down::CursorShape{9}};
    h.send(ev::CursorChanged{text});
    auto sent = all<do_send>(h);
    CHECK(sent.size() == 1 && sent.at(0).to == std::vector<HeadId>{one} && sent.at(0).message == link::Down{text});
    h.send(ev::CursorChanged{text});
    CHECK(all<do_send>(h).empty());  // unchanged: nothing said
    const auto two = attach(h, 2);
    sent = all<do_send>(h);
    CHECK(std::ranges::any_of(sent, [&](const auto& s) { return s.to == std::vector<HeadId>{two} && s.message == link::Down{text}; }));
}

TEST(a_head_that_leaves_with_a_key_down_lets_go_of_it) {
    H h;
    h.send(ev::OutputReady{output()});
    h.send(ev::Mapped{wm::WindowId{1}, app("a")});
    const auto head = attach(h);
    h.send(ev::HeadSaid{head, link::up::Key{30, true, {}}});
    h.record().clear();
    h.send(ev::HeadLeft{head});
    const auto keys = h.effects<do_key>();
    CHECK(keys.size() == 1 && keys.at(0).code == 30 && !keys.at(0).pressed);
}

TEST(clients_get_the_keymap_of_the_head_that_types) {
    H h;
    h.send(ev::OutputReady{output()});
    const auto one = attach(h, 1), two = attach(h, 2);
    h.send(ev::HeadSaid{one, link::up::Keyboard{"us", 25, 600}});
    h.send(ev::HeadSaid{two, link::up::Keyboard{"de", 30, 300}});
    auto kb = all<do_keyboard>(h);
    CHECK(kb.size() == 1 && kb.at(0).keyboard.keymap == "us");  // the first is the typist
    h.send(ev::HeadSaid{two, link::up::Modifiers{1, 0, 0, 0}});
    CHECK(h.effects<do_modifiers>().empty());  // not typing: not its state
    h.send(ev::HeadSaid{two, link::up::Key{30, true, {}}});
    kb = h.effects<do_keyboard>();
    const auto mods = h.effects<do_modifiers>();
    CHECK(kb.size() == 1 && kb.at(0).keyboard.keymap == "de");
    CHECK(mods.size() == 1 && mods.at(0).mods.depressed == 1u);
}

TEST(when_the_last_head_leaves_no_client_waits_forever) {
    H h;
    h.send(ev::OutputReady{output()});
    h.send(ev::Mapped{wm::WindowId{1}, app("a")});
    const auto head = attach(h);
    h.send(ev::Committed{wm::WindowId{1}, 3});
    h.record().clear();
    h.send(ev::HeadLeft{head});
    const auto done = h.effects<do_frames_done>();
    CHECK(done.size() == 1 && done.at(0).generation == 3);
}
