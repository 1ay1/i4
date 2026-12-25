// tests/test_brain.cpp — i3 as a peer, without the wire (src/manager/brain.hpp).
//
// How windows are arranged is the wm layer's (test_wm, test_arrange). Here:
// what the session is told of it, that nothing is said twice, and what one
// manager leaves for the next.
#include "check.hpp"
#include "manager/manager.hpp"

#include <algorithm>

#include "i4/wm/arrange.hpp"

using namespace i4;
using namespace i4::manager;

namespace {

using Desktop = space::Desktop;

template <class T>
std::vector<T> all(const Orders& orders) {
    std::vector<T> out;
    for (const auto& o : orders)
        if (const auto* x = std::get_if<T>(&o)) out.push_back(*x);
    return out;
}

Output screen(std::uint32_t id, std::string name, std::int32_t w = 800, std::int32_t h = 600) {
    Output o;
    o.id = id;
    o.name = std::move(name);
    o.size = {w, h};
    return o;
}
Window toplevel(std::uint32_t id, std::string app) {
    Window w;
    w.id = id;
    w.app_id = std::move(app);
    return w;
}

std::string tree(Brain& b) {
    auto t = b.answer("get_tree", "").text;
    while (t.ends_with(' ')) t.pop_back();
    return t;
}

/// One 800x600 output and these windows, taken over.
Brain managing(std::initializer_list<Window> windows) {
    Brain b;
    b.outputs.push_back(screen(1, "one"));
    (void)b.take_over();
    for (const auto& w : windows) {
        b.windows.push_back(w);
        (void)b.update();
    }
    return b;
}

/// What a manager leaves on the session, heard by the next.
Brain next_after(const Brain& last) {
    Brain b;
    b.outputs = last.outputs;
    b.windows = last.windows;
    b.properties = last.properties;
    return b;
}

}  // namespace

TEST(taking_over_an_empty_session_is_one_commit) {
    Brain b;
    b.outputs.push_back(screen(1, "one"));
    const auto said = b.take_over();
    CHECK_EQ(all<order::Commit>(said).size(), 1u);
    CHECK_EQ(all<order::Commit>(said).at(0).serial, 1u);
    // A window that opens now is configured once, at its size.
    CHECK((all<order::Expect>(said) == std::vector{order::Expect{{796, 596}}}));
    // Even with nothing to arrange on: bindings wait for that commit.
    CHECK_EQ(all<order::Commit>(Brain{}.take_over()).size(), 1u);
}

TEST(a_window_is_placed_and_nothing_is_said_twice) {
    auto b = managing({});
    b.windows.push_back(toplevel(7, "foot"));
    const auto said = b.update();
    CHECK((all<order::Place>(said) == std::vector{order::Place{7, 1, {{2, 2}, {796, 596}}}}));
    CHECK((all<order::Show>(said) == std::vector{order::Show{7, true}}));
    CHECK((all<order::Focus>(said) == std::vector{order::Focus{7}}));
    CHECK_EQ(all<order::Commit>(said).size(), 1u);
    CHECK(b.update().empty());

    // A title changes nothing the session has to hear, the kept tree included.
    b.window(7)->title = "vim";
    CHECK(b.update().empty());
}

TEST(only_what_changed_is_said) {
    auto b = managing({toplevel(1, "a"), toplevel(2, "b")});
    const auto said = b.answer("command", "focus left");
    CHECK_EQ(said.text, std::string{});
    CHECK(all<order::Place>(said.orders).empty() && all<order::Show>(said.orders).empty() && all<order::Raise>(said.orders).empty());
    CHECK((all<order::Border>(said.orders) ==
           std::vector{order::Border{1, 2, wm::kFocusedColour}, order::Border{2, 2, wm::kUnfocusedColour}}));
    CHECK((all<order::Focus>(said.orders) == std::vector{order::Focus{1}}));
}

TEST(a_dialog_waits_until_it_says_how_big_it_is) {
    auto b = managing({toplevel(1, "a")});
    auto d = toplevel(2, "ask");
    d.dialog = true;
    b.windows.push_back(d);
    CHECK(b.update().empty());
    b.window(2)->drew = {320, 200};
    const auto said = b.update();
    CHECK_EQ(all<order::Place>(said).size(), 1u);
    CHECK((all<order::Place>(said).at(0).rect.size == Size<Desktop>{320, 200}));
    CHECK_EQ(tree(b), std::string{"[1] H[a] | ask*"});
}

TEST(outputs_stand_in_a_row_and_each_has_its_own_origin) {
    auto b = managing({});
    b.outputs.push_back(screen(2, "two", 1000, 500));
    (void)b.update();
    CHECK_EQ(b.answer("command", "focus output two").text, std::string{});
    b.windows.push_back(toplevel(1, "a"));
    // At (802, 2) on the desktop; (2, 2) on its own output.
    CHECK((all<order::Place>(b.update()) == std::vector{order::Place{1, 2, {{2, 2}, {996, 496}}}}));
}

TEST(two_outputs_of_one_name_are_two) {
    auto b = managing({});
    b.outputs.push_back(screen(2, "one"));
    (void)b.update();
    CHECK_EQ(b.state().outputs.size(), 2u);
    CHECK(b.update().empty());
}

TEST(with_no_output_left_windows_are_hidden_and_come_back) {
    auto b = managing({toplevel(1, "a"), toplevel(2, "b")});
    b.outputs.at(0).removed = true;
    CHECK((all<order::Show>(b.update()) == std::vector{order::Show{1, false}, order::Show{2, false}}));
    CHECK(b.outputs.empty());
    b.outputs.push_back(screen(2, "again"));
    const auto said = b.update();
    CHECK((all<order::Show>(said) == std::vector{order::Show{1, true}, order::Show{2, true}}));
    CHECK_EQ(all<order::Place>(said).size(), 2u);
}

TEST(a_closed_window_is_forgotten_and_the_keyboard_goes_on) {
    auto b = managing({toplevel(1, "a"), toplevel(2, "b")});
    b.window(2)->closed = true;
    const auto said = b.update();
    CHECK((all<order::Focus>(said) == std::vector{order::Focus{1}}));
    CHECK(b.window(2) == nullptr);
    for (const auto& o : all<order::Place>(said)) CHECK_EQ(o.window, 1u);
}

TEST(the_next_manager_goes_on_from_the_same_tree) {
    auto b = managing({toplevel(1, "a"), toplevel(2, "b")});
    (void)b.answer("command", "focus left; split v");
    b.windows.push_back(toplevel(3, "c"));
    (void)b.update();
    const auto was = tree(b);
    CHECK_EQ(was, std::string{"[1] H[V[a c*] b]"});

    auto next = next_after(b);
    (void)next.take_over();
    CHECK_EQ(tree(next), was);

    // And with what happened in between: one closed, one opened.
    auto later = next_after(b);
    std::erase_if(later.windows, [](const auto& w) { return w.id == 2; });
    later.windows.push_back(toplevel(4, "d"));
    (void)later.take_over();
    CHECK_EQ(later.state().windows.size(), 3u);
    CHECK(!later.state().windows.contains(wm::WindowId{2}) && later.state().windows.contains(wm::WindowId{4}));
    CHECK(wm::check(later.state()).has_value());
}

TEST(a_tree_too_big_for_one_value_is_kept_in_several) {
    Brain b;
    b.outputs.push_back(screen(1, "one", 4000, 4000));
    (void)b.take_over();
    for (std::uint32_t i = 1; i <= 150; ++i) b.windows.push_back(toplevel(i, "w"));
    (void)b.update();
    CHECK(b.properties.contains("i3.1"));
    for (const auto& [key, value] : b.properties) CHECK(value.size() <= kLargest);
    (void)b.answer("command", "focus left");
    auto next = next_after(b);
    (void)next.take_over();
    CHECK_EQ(tree(next), tree(b));

    // Shrunk, what is left over is dropped.
    for (auto& w : b.windows) w.closed = w.id > 2;
    (void)b.update();
    CHECK_EQ(b.properties.size(), 1u);
}

TEST(a_tree_half_written_or_not_a_tree_is_not_gone_on_from) {
    Brain b;
    b.outputs.push_back(screen(1, "one", 4000, 4000));
    (void)b.take_over();
    for (std::uint32_t i = 1; i <= 150; ++i) b.windows.push_back(toplevel(i, "w"));
    (void)b.update();
    (void)b.answer("command", "split v");
    const auto before = b.properties;
    (void)b.answer("command", "focus left");

    // The first value is new and the rest are still the old ones.
    auto torn = next_after(b);
    for (const auto& [key, value] : before)
        if (key != "i3.0") torn.properties[key] = value;
    (void)torn.take_over();
    CHECK_EQ(torn.state().windows.size(), 150u);
    CHECK(tree(torn) != tree(b));
    CHECK(wm::check(torn.state()).has_value());

    auto junk = next_after(b);
    for (auto& [key, value] : junk.properties) value = "nonsense that is long enough to have a header";
    (void)junk.take_over();
    CHECK_EQ(junk.state().windows.size(), 150u);
}

TEST(a_new_manager_numbers_its_trees_on_from_the_last) {
    // Were it to start at 1 again, its first tree and the last manager's first
    // would have one number, and half of each would pass for a whole.
    auto b = managing({toplevel(1, "a"), toplevel(2, "b")});
    (void)b.answer("command", "focus left");
    auto next = next_after(b);
    (void)next.take_over();
    (void)next.answer("command", "split v");
    // The header: 8 bytes of shape, then the revision.
    const auto revision = [](const Brain& x) {
        const auto& v = x.properties.at("i3.0");
        std::uint32_t r = 0;
        for (std::size_t i = 0; i < 4; ++i) r |= static_cast<std::uint32_t>(static_cast<unsigned char>(v.at(8 + i))) << (8 * i);
        return r;
    };
    CHECK(revision(next) > revision(b));
}

TEST(what_a_window_asked_of_another_manager_is_not_answered_again) {
    auto b = managing({toplevel(1, "a")});
    auto next = next_after(b);
    next.window(1)->fullscreen = true;  // heard, and answered by b
    next.watch();
    CHECK(all<order::States>(next.take_over()) == std::vector{(order::States{1, false})});

    // Asked of this one, it is.
    next.window(1)->fullscreen = true;
    const auto said = next.update();
    CHECK(all<order::States>(said) == std::vector{(order::States{1, true})});
    CHECK((all<order::Place>(said).at(0).rect.size == Size<Desktop>{800, 600}));
}

TEST(commands_answer_and_have_effects) {
    auto b = managing({toplevel(1, "a")});
    CHECK((all<order::Spawn>(b.answer("command", "exec foot").orders) == std::vector{order::Spawn{"foot", 1}}));
    CHECK((all<order::Close>(b.answer("command", "kill").orders) == std::vector{order::Close{1}}));
    CHECK(b.answer("command", "focus sideways").text.starts_with("at "));
    CHECK_EQ(b.answer("sing", "").text, std::string{"unknown message: sing"});
}

// -- who manages (manager.hpp) ---------------------------------------------------------

namespace {

/// Alt+h: focus left. The only binding.
Options one_binding() {
    return {.bindings = {*wm::parse_binding("$mod+h", "focus left", wm::Mod::alt)}};
}
news::Batch two_windows() { return {{{screen(1, "one")}, {toplevel(1, "a"), toplevel(2, "b")}, {}}}; }

/// Bound to a session that `by` manages, and told all there is.
Manager bound_to(Holder by) {
    Manager m{one_binding()};
    CHECK(m.hear(news::Held{by}).empty());
    (void)m.hear(two_windows());
    return m;
}
Manager in_charge() {
    auto m = bound_to(Holder::none);
    (void)m.hear(news::Held{Holder::you});
    return m;
}
const wm::Event kLeft = wm::ev::Run{*wm::parse("focus left")};

}  // namespace

TEST(a_session_nobody_manages_is_claimed_once_all_of_it_is_known) {
    Manager m{one_binding()};
    CHECK(m.hear(news::Held{Holder::none}).empty() && !m.attached());
    CHECK((m.hear(two_windows()) == Orders{order::Claim{false}}));
    CHECK(m.attached() && !m.mine() && !m.manages());
    const auto said = m.hear(news::Held{Holder::you});
    CHECK(m.mine());
    CHECK((all<order::Bind>(said) == std::vector{order::Bind{0, {wm::Mod::alt, "h"}}}));
    CHECK_EQ(all<order::Place>(said).size(), 2u);
    CHECK_EQ(all<order::Commit>(said).size(), 1u);
}

TEST(one_that_somebody_manages_is_waited_for) {
    auto m = bound_to(Holder::other);
    CHECK(m.manages() == false);
    CHECK(m.hear(news::Batch{{{}, {toplevel(3, "c")}, {}}}).empty());
    CHECK((m.hear(news::Held{Holder::none}) == Orders{order::Claim{false}}));
    // Unless it is only here to listen.
    Manager listener{{.claims = false}};
    CHECK(listener.hear(news::Held{Holder::none}).empty() && listener.hear(two_windows()).empty() && listener.act(kLeft).empty());
}

TEST(a_command_given_here_takes_the_session_over_and_is_then_done) {
    auto m = bound_to(Holder::other);
    CHECK((m.act(kLeft) == Orders{order::Claim{true}}));
    CHECK(!m.manages());  // not settled, until that is answered
    CHECK(m.act(kLeft).empty());  // asked for once
    const auto said = m.hear(news::Held{Holder::you});
    // Both commands: left from the second of two, and left again, which wraps.
    CHECK((all<order::Focus>(said) == std::vector{order::Focus{2}, order::Focus{1}, order::Focus{2}}));
    // Done with: not again the next time.
    (void)m.hear(news::Held{Holder::other});
    CHECK(all<order::Focus>(m.hear(news::Held{Holder::you})).size() == 1);
}

TEST(a_chord_typed_elsewhere_is_done_and_always_answered) {
    auto m = in_charge();
    const auto said = m.hear(news::Chord{9, 0, true});
    CHECK((all<order::Focus>(said) == std::vector{order::Focus{1}}));
    CHECK((said.back() == Order{order::Handled{9}}));
    CHECK((m.hear(news::Chord{10, 0, false}) == Orders{order::Handled{10}}));
    CHECK((m.hear(news::Chord{11, 77, true}) == Orders{order::Handled{11}}));
    CHECK((bound_to(Holder::other).hear(news::Message{3, "command", "kill"}) == Orders{order::Reply{3, "not the window manager"}}));
}

TEST(a_click_focuses_a_window_once) {
    auto m = in_charge();
    CHECK((all<order::Focus>(m.hear(news::Interacted{1})) == std::vector{order::Focus{1}}));
    CHECK(m.hear(news::Interacted{1}).empty());
}

TEST(what_a_later_batch_does_not_mention_stands) {
    auto m = in_charge();
    auto a = toplevel(1, "a");
    a.title = "renamed";
    CHECK(m.hear(news::Batch{{{}, {a}, {}}}).empty());  // `told` survived: nothing is said twice
    a.closed = true;
    CHECK_EQ(all<order::Place>(m.hear(news::Batch{{{}, {a}, {}}})).size(), 1u);  // the other one, alone now
    CHECK_EQ(m.brain().windows.size(), 1u);
}
