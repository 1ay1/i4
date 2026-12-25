// tests/test_stack.cpp — an ordinary desktop's window manager, without the wire
// (src/manager/stack.hpp).
#include "check.hpp"
#include "manager/stack.hpp"

#include <algorithm>

using namespace i4;
using namespace i4::manager;

namespace {

using At = Stack::Point;
using Area = Stack::Rect;

template <class T>
std::vector<T> all(const Orders& orders) {
    std::vector<T> out;
    for (const auto& o : orders)
        if (const auto* x = std::get_if<T>(&o)) out.push_back(*x);
    return out;
}

Window toplevel(std::uint32_t id, Size<space::Desktop> drew, std::uint32_t parent = 0) {
    Window w;
    w.id = id;
    w.app_id = "w" + std::to_string(id);
    w.drew = drew;
    w.own_frame = false;
    w.parent = parent;
    w.dialog = parent != 0;
    return w;
}

Orders batch(Stack& s, std::vector<Window> windows) { return s.hear(news::Batch{{{}, std::move(windows), {}}}); }

/// In charge of a screen of 1000x848: a work area of 1000x800.
Stack desk(std::vector<Window> windows = {}, Properties kept = {}) {
    Stack s;
    Output o;
    o.id = 1, o.name = "A", o.size = {1000, 848};
    CHECK((s.hear(news::Batch{{{o}, std::move(windows), std::move(kept)}}) == Orders{order::Claim{true}}));
    CHECK(!s.hear(news::Held{Holder::you}).empty());
    CHECK(s.mine());
    return s;
}

std::vector<std::uint32_t> order_of(const Stack& s) {
    std::vector<std::uint32_t> out;
    for (const auto& f : s.frames()) out.push_back(f.window);
    return out;
}

Area where(const Stack& s, std::uint32_t id) { return s.outer(*s.frame(id)); }

}  // namespace

TEST(a_window_is_placed_once_it_has_drawn) {
    auto s = desk();
    CHECK(all<order::Place>(batch(s, {toplevel(1, {})})).empty());
    const auto orders = batch(s, {toplevel(1, {400, 300})});
    // In the middle, under a title bar the application knows nothing of.
    CHECK((all<order::Place>(orders) == std::vector{order::Place{1, 1, {300, 267, 400, 300}}}));
    CHECK((all<order::Show>(orders) == std::vector{order::Show{1, true}}));
    CHECK((all<order::Focus>(orders) == std::vector{order::Focus{1}}));
    CHECK(std::holds_alternative<order::Commit>(orders.back()));
    CHECK(batch(s, {toplevel(1, {400, 300})}).empty());  // nothing is said twice
}

TEST(one_that_draws_its_own_title_bar_gets_no_other) {
    auto s = desk();
    auto w = toplevel(1, {400, 300});
    w.own_frame = true;
    // It is told it is maximized, or it draws a shadow that counts as window.
    CHECK((all<order::States>(batch(s, {w})) == std::vector{order::States{1, false, true}}));
    CHECK(s.content(*s.frame(1)) == where(s, 1));
    // So whatever it draws after, its size is not taken from that.
    const auto was = where(s, 1);
    w.drew = {452, 352};
    (void)batch(s, {w});
    CHECK(where(s, 1) == was);
    // And its button, which can only say "restore", goes both ways.
    w.asked = {{Ask::maximize, 0}};
    (void)batch(s, {w});
    CHECK(s.frame(1)->fill == Fill::maximized);
    (void)batch(s, {w});
    CHECK(where(s, 1) == was);
}

TEST(new_windows_keep_out_of_each_others_way) {
    auto s = desk({toplevel(1, {280, 180}), toplevel(2, {280, 180}), toplevel(3, {280, 180})});
    CHECK(!where(s, 1).intersects(where(s, 2)));
    CHECK(!where(s, 1).intersects(where(s, 3)));
    CHECK(!where(s, 2).intersects(where(s, 3)));
    for (std::uint32_t id = 4; id < 20; ++id) (void)batch(s, {toplevel(id, {900, 700})});
    for (const auto& a : s.frames()) {
        CHECK(where(s, a.window).intersected(s.work()) == where(s, a.window));
    }
}

TEST(a_window_too_big_for_the_screen_is_made_to_fit) {
    auto s = desk({toplevel(1, {4000, 3000})});
    CHECK((where(s, 1) == Area{0, 0, 1000, 800}));
}

TEST(the_one_used_last_is_on_top_and_only_it_is_raised) {
    auto s = desk({toplevel(1, {400, 300}), toplevel(2, {400, 300}), toplevel(3, {400, 300})});
    CHECK((order_of(s) == std::vector<std::uint32_t>{1, 2, 3}));
    const auto orders = s.activate(1);
    CHECK((order_of(s) == std::vector<std::uint32_t>{2, 3, 1}));
    CHECK((all<order::Raise>(orders) == std::vector{order::Raise{1}}));
    CHECK((all<order::Focus>(orders) == std::vector{order::Focus{1}}));
}

TEST(a_dialog_stays_above_its_window_and_in_the_middle_of_it) {
    auto s = desk({toplevel(1, {400, 300}), toplevel(2, {400, 300}), toplevel(3, {200, 100}, 1)});
    CHECK(where(s, 3).center() == where(s, 1).center());
    (void)s.activate(2);
    (void)s.activate(1);
    CHECK((order_of(s) == std::vector<std::uint32_t>{2, 1, 3}));
    (void)s.activate(2);
    (void)s.activate(3);
    CHECK((order_of(s) == std::vector<std::uint32_t>{2, 1, 3}));
    // And goes with it.
    (void)s.minimize(1);
    CHECK(s.frame(3)->minimized);
    (void)s.activate(1);
    CHECK(!s.frame(3)->minimized);
}

TEST(closing_and_minimizing_give_the_keyboard_to_the_one_below) {
    auto s = desk({toplevel(1, {400, 300}), toplevel(2, {400, 300}), toplevel(3, {400, 300})});
    auto gone = toplevel(3, {400, 300});
    gone.closed = true;
    (void)batch(s, {gone});
    CHECK_EQ(s.active(), 2u);
    const auto orders = s.minimize(2);
    CHECK((all<order::Show>(orders) == std::vector{order::Show{2, false}}));
    CHECK_EQ(s.active(), 1u);
    (void)s.minimize(1);
    CHECK_EQ(s.active(), 0u);
    (void)s.activate(2);
    CHECK_EQ(s.active(), 2u);
}

TEST(a_window_is_dragged_by_its_title) {
    auto s = desk({toplevel(1, {400, 300})});
    const auto was = where(s, 1);
    (void)s.begin_move(1, {400, 240});
    CHECK(s.drag({402, 241}).empty());  // a hand that shakes moves nothing
    const auto orders = s.drag({450, 260});
    CHECK((where(s, 1) == was.translated({50, 20})));
    CHECK_EQ(all<order::Place>(orders).size(), 1u);
    CHECK(all<order::Store>(orders).empty());  // kept when it is let go
    CHECK_EQ(all<order::Store>(s.drop()).size(), 1u);
    CHECK(!s.dragging());
    // Never where it could not be taken hold of again.
    (void)s.begin_move(1, {450, 260});
    (void)s.drag({500, 5000});
    (void)s.drop();
    CHECK(where(s, 1).top() <= 800 - 34);
}

TEST(the_edges_of_the_screen_take_a_window) {
    const auto dropped = [](At at) {
        auto s = desk({toplevel(1, {400, 300})});
        (void)s.begin_move(1, {500, 240});
        (void)s.drag(at);
        (void)s.drop();
        return std::pair{s.frame(1)->fill, where(s, 1)};
    };
    CHECK((dropped({0, 400}) == std::pair{Fill::left, Area{0, 0, 500, 800}}));
    CHECK((dropped({999, 400}) == std::pair{Fill::right, Area{500, 0, 500, 800}}));
    CHECK((dropped({500, 0}) == std::pair{Fill::maximized, Area{0, 0, 1000, 800}}));
    CHECK((dropped({0, 5}) == std::pair{Fill::top_left, Area{0, 0, 500, 400}}));
    CHECK((dropped({999, 840}) == std::pair{Fill::bottom_right, Area{500, 400, 500, 400}}));
    CHECK(dropped({500, 300}).first == Fill::none);
}

TEST(taken_off_an_edge_it_is_its_old_size_under_the_pointer) {
    auto s = desk({toplevel(1, {400, 300})});
    const auto was = where(s, 1);
    (void)s.toggle_maximize(1);
    CHECK((where(s, 1) == Area{0, 0, 1000, 800}));
    (void)s.begin_move(1, {900, 10});
    (void)s.drag({900, 200});
    CHECK(where(s, 1).size == was.size);
    CHECK((where(s, 1).contains({900, 200})));
    (void)s.cancel();
    CHECK(s.frame(1)->fill == Fill::maximized);
    (void)s.toggle_maximize(1);
    CHECK(where(s, 1) == was);
}

TEST(a_resize_moves_only_the_side_that_is_held) {
    auto w = toplevel(1, {400, 300});
    w.min = {200, 100};
    auto s = desk({w});
    const auto was = where(s, 1);
    CHECK((all<order::States>(s.begin_resize(1, edge::left | edge::top, was.origin)) ==
           std::vector{order::States{1, false, false, true}}));
    (void)s.drag(was.origin + At{-50, -30});
    CHECK((where(s, 1) == Area{was.left() - 50, was.top() - 30, was.size.width + 50, was.size.height + 30}));
    (void)s.drag({5000, 5000});  // no smaller than the application takes
    CHECK((where(s, 1).size == Size<space::Desktop>{200, 134}));
    CHECK(where(s, 1).right() == was.right() && where(s, 1).bottom() == was.bottom());
    const auto done = s.drop();
    CHECK((all<order::States>(done) == std::vector{order::States{1, false}}));
}

TEST(arrows_tile) {
    auto s = desk({toplevel(1, {400, 300})});
    const auto was = where(s, 1);
    (void)s.push(1, Direction::left);
    CHECK(s.frame(1)->fill == Fill::left);
    (void)s.push(1, Direction::up);
    CHECK(s.frame(1)->fill == Fill::top_left);
    (void)s.push(1, Direction::up);
    CHECK(s.frame(1)->fill == Fill::maximized);
    (void)s.push(1, Direction::down);
    CHECK(where(s, 1) == was);
    (void)s.push(1, Direction::down);
    CHECK(s.frame(1)->minimized);
}

TEST(applications_get_what_they_ask_for) {
    auto s = desk({toplevel(1, {400, 300})});
    const auto ask = [&](Ask what, std::uint32_t value) {
        auto w = toplevel(1, {400, 300});
        w.asked = {{what, value}};
        return batch(s, {w});
    };
    CHECK((all<order::States>(ask(Ask::maximize, 1)) == std::vector{order::States{1, false, true}}));
    const auto full = ask(Ask::fullscreen, 1);
    CHECK((all<order::Place>(full) == std::vector{order::Place{1, 1, {0, 0, 1000, 848}}}));  // over the panel, no title
    (void)ask(Ask::fullscreen, 0);
    CHECK((where(s, 1) == Area{0, 0, 1000, 800}));
    (void)ask(Ask::minimize, 0);
    CHECK(s.frame(1)->minimized);
    (void)ask(Ask::move, 0);
    CHECK_EQ(s.wishes().size(), 1u);
    CHECK(s.wishes().empty());
}

TEST(the_desktop_is_shown_and_put_back) {
    auto s = desk({toplevel(1, {400, 300}), toplevel(2, {400, 300}), toplevel(3, {400, 300})});
    (void)s.minimize(2);
    (void)s.show_desktop();
    CHECK(std::ranges::all_of(s.frames(), &Stack::Frame::minimized));
    CHECK_EQ(s.active(), 0u);
    (void)s.show_desktop();
    CHECK(s.frame(2)->minimized && !s.frame(1)->minimized && !s.frame(3)->minimized);
    CHECK_EQ(s.active(), 3u);
}

TEST(the_next_manager_goes_on_from_there) {
    auto s = desk({toplevel(1, {400, 300}), toplevel(2, {400, 300}), toplevel(3, {300, 200})});
    (void)s.fill(1, Fill::left);
    (void)s.minimize(2);
    const auto kept = all<order::Store>(s.activate(3));
    CHECK_EQ(kept.size(), 1u);
    auto next = desk({toplevel(1, {500, 766}), toplevel(3, {300, 200}), toplevel(2, {400, 300})}, {{kept[0].key, kept[0].value}});
    CHECK_EQ(next.overview(), s.overview());
    // What it cannot read, it does without.
    auto fresh = desk({toplevel(1, {400, 300})}, {{kept[0].key, "1 2 rubbish"}});
    CHECK(fresh.frame(1)->placed);
}

TEST(it_waits_when_another_takes_over) {
    auto s = desk({toplevel(1, {400, 300})});
    CHECK(s.hear(news::Held{Holder::other}).empty());
    CHECK(s.minimize(1).empty());
    CHECK((s.claim() == Orders{order::Claim{true}}));
    CHECK(s.claim().empty());  // asked once
    CHECK((s.hear(news::Held{Holder::none}) == Orders{order::Claim{false}}));
}
