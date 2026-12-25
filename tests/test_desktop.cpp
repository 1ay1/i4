// tests/test_desktop.cpp — i4-head --desktop, driven by a pointer and keys
// (src/head/desktop.hpp). No window, no GPU, no session.
#include <jaal/host/headless.hpp>

#include <algorithm>

#include "check.hpp"
#include "head/desktop.hpp"

using namespace i4;
using namespace i4::head;

namespace {

using H = jaal::headless<Desktop>;
using On = Desktop::Hit::On;
using At = Desktop::At;
namespace order = manager::order;

manager::Window toplevel(std::uint32_t id) {
    manager::Window w;
    w.id = id;
    w.app_id = "org.app.W" + std::to_string(id);
    w.drew = {400, 300};
    w.own_frame = false;
    return w;
}

/// A desktop of 1000x848 with two windows side by side.
void start(H& h, std::vector<manager::Window> windows = {toplevel(1), toplevel(2)}) {
    options.mod = wm::Mod::super;
    options.terminal = "foot";
    options.peers = true;
    mayag::ResizeEvent size;
    size.size = {1000, 848};
    h.send(size);
    manager::Output o;
    o.id = 1, o.size = {1000, 848};
    h.send(manager::News{manager::news::Batch{{{o}, std::move(windows), {}}}});
    h.send(manager::News{manager::news::Held{manager::Holder::you}});
    h.record().clear();
}

mayag::Vec2 vec(At p) { return {static_cast<float>(p.x), static_cast<float>(p.y)}; }
void move(H& h, At p) { h.send(mayag::MouseMove{.position = vec(p)}); }
void down(H& h, At p, mayag::MouseButton b = mayag::MouseButton::left, int clicks = 1) {
    h.send(mayag::MouseDown{.position = vec(p), .button = b, .click_count = clicks});
}
void up(H& h, At p, mayag::MouseButton b = mayag::MouseButton::left) { h.send(mayag::MouseUp{.position = vec(p), .button = b}); }
void click(H& h, At p) { down(h, p), up(h, p); }
void key(H& h, std::uint32_t code, mayag::Key k, mayag::Mods mods, bool pressed = true) {
    h.send(KeyInput{code, pressed, {.key = k, .mods = mods}});
}

template <class T>
std::vector<T> said(H& h) {
    std::vector<T> out;
    for (const auto& s : h.effects<do_say>())
        if (const auto* x = std::get_if<T>(&s.message)) out.push_back(*x);
    return out;
}
template <class T>
std::vector<T> ordered(H& h) {
    std::vector<T> out;
    for (const auto& o : h.effects<do_order>())
        for (const auto& x : o.orders)
            if (const auto* y = std::get_if<T>(&x)) out.push_back(*y);
    return out;
}

const manager::Stack::Frame& frame(H& h, std::uint32_t id) { return *h.model().stack.frame(id); }
Desktop::Area outer(H& h, std::uint32_t id) { return h.model().stack.outer(frame(h, id)); }
At title(H& h, std::uint32_t id) { return outer(h, id).origin + At{120, 15}; }

}  // namespace

TEST(what_is_drawn_as_a_button_is_one) {
    H h;
    start(h);
    const auto& m = h.model();
    const auto r = outer(h, 2);
    CHECK((Desktop::hit(m, Desktop::title_button(r, 0).center()).on == On::close));
    CHECK((Desktop::hit(m, Desktop::title_button(r, 1).center()).on == On::maximize));
    CHECK((Desktop::hit(m, Desktop::title_button(r, 2).center()).on == On::minimize));
    CHECK((Desktop::hit(m, r.center()) == Desktop::Hit{.on = On::client, .window = 2}));
    CHECK((Desktop::hit(m, {r.right() + 3, r.center().y}).edges == manager::edge::right));
    CHECK((Desktop::hit(m, {r.left() - 3, r.bottom() + 3}).edges == (manager::edge::left | manager::edge::bottom)));
    CHECK((Desktop::hit(m, {0, 847}).on == On::start));  // the very corner
    CHECK((Desktop::hit(m, {999, 847}).on == On::peek));
    CHECK((Desktop::hit(m, Desktop::task(m, 1).center()) == Desktop::Hit{.on = On::task, .window = 2}));
}

TEST(a_press_focuses_before_it_arrives) {
    H h;
    start(h);
    const auto p = outer(h, 1).center();
    click(h, p);
    CHECK_EQ(h.model().stack.active(), 1u);
    CHECK((ordered<order::Focus>(h) == std::vector{manager::order::Focus{1}}));
    CHECK((said<link::up::Button>(h) == std::vector{link::up::Button{0x110, true}, link::up::Button{0x110, false}}));
    // It comes back as news, and undoes nothing done since.
    (void)h.model();
    click(h, outer(h, 2).center());
    h.send(manager::News{manager::news::Interacted{1}});
    CHECK_EQ(h.model().stack.active(), 2u);
}

TEST(what_is_under_a_title_bar_does_not_feel_the_pointer) {
    H h;
    start(h);
    move(h, outer(h, 2).center());
    h.record().clear();
    move(h, title(h, 2));
    move(h, title(h, 2) + At{5, 0});
    const auto to = said<link::up::Motion>(h);
    CHECK_EQ(to.size(), 1u);  // once: it left
    CHECK(to.size() == 1 && to[0].at.x < -1000);
    click(h, title(h, 2));
    CHECK(said<link::up::Button>(h).empty());
}

TEST(title_bar_drag_double_click_and_buttons) {
    H h;
    start(h);
    const auto was = outer(h, 2);
    const auto from = title(h, 2);
    down(h, from);
    move(h, from + At{-60, 40});
    up(h, from + At{-60, 40});
    CHECK((outer(h, 2) == was.translated({-60, 40})));
    down(h, title(h, 2), mayag::MouseButton::left, 2);
    up(h, title(h, 2));
    CHECK(frame(h, 2).fill == manager::Fill::maximized);
    click(h, Desktop::title_button(outer(h, 2), 1).center());
    CHECK(frame(h, 2).fill == manager::Fill::none);
    // A press that slides off a button is taken back.
    h.record().clear();
    down(h, Desktop::title_button(outer(h, 2), 0).center());
    up(h, {5, 5});
    CHECK(ordered<order::Close>(h).empty());
    click(h, Desktop::title_button(outer(h, 2), 0).center());
    CHECK((ordered<order::Close>(h) == std::vector{manager::order::Close{2}}));
}

TEST(the_edge_sizes_and_shows_it) {
    H h;
    start(h);
    const auto was = outer(h, 2);
    const At grip{was.right() + 3, was.center().y};
    move(h, grip);
    CHECK_EQ(h.model().cursor, 26u);
    down(h, grip);
    move(h, grip + At{-70, 0});
    up(h, grip + At{-70, 0});
    CHECK_EQ(outer(h, 2).size.width, was.size.width - 70);
    // The application's cursor, only over the application.
    h.record().clear();
    move(h, {500, 790});
    h.send(Heard{link::down::Cursor{link::down::CursorShape{9}}});
    CHECK(std::ranges::none_of(h.effects<do_cursor>(), [](const auto& c) {
        return c.cursor == link::down::Cursor{link::down::CursorShape{9}};
    }));
    move(h, outer(h, 2).center());
    const auto shown = h.effects<do_cursor>();
    CHECK((!shown.empty() && shown.back().cursor == link::down::Cursor{link::down::CursorShape{9}}));
}

TEST(a_press_keeps_the_pointer_past_the_windows_edge) {
    H h;
    start(h);
    const auto c = h.model().stack.content(frame(h, 2));
    down(h, c.center());
    h.record().clear();
    move(h, {c.center().x, 847});
    const auto to = said<link::up::Motion>(h);
    CHECK((to.size() == 1 && to[0].at == At{c.center().x, c.bottom() - 1}));
    up(h, {c.center().x, 847});
    CHECK_EQ(said<link::up::Button>(h).size(), 1u);
}

TEST(an_application_that_draws_its_own_bar_is_dragged_by_it) {
    H h;
    auto w = toplevel(1);
    w.own_frame = true;
    start(h, {w});
    const auto was = outer(h, 1);
    down(h, was.origin + At{50, 10});
    w.asked = {{manager::Ask::move, 0}};
    h.send(manager::News{manager::news::Batch{{{}, {w}, {}}}});
    move(h, was.origin + At{80, 40});
    CHECK((outer(h, 1) == was.translated({30, 30})));
    up(h, was.origin + At{80, 40});
    CHECK(!h.model().stack.dragging());
    CHECK_EQ(said<link::up::Button>(h).size(), 2u);  // and it hears the release
}

TEST(tasks_put_away_and_bring_back) {
    H h;
    start(h);
    const auto t = Desktop::task(h.model(), 1).center();
    click(h, t);  // it was the active one
    CHECK(frame(h, 2).minimized);
    CHECK_EQ(h.model().stack.active(), 1u);
    click(h, t);
    CHECK(!frame(h, 2).minimized);
    CHECK_EQ(h.model().stack.active(), 2u);
    down(h, t, mayag::MouseButton::right);
    CHECK(h.model().context.has_value());
    h.record().clear();
    click(h, Desktop::context_row(h.model(), Desktop::choices.size() - 1).center());
    CHECK((ordered<order::Close>(h) == std::vector{manager::order::Close{2}}));
    CHECK(!h.model().context);
}

TEST(alt_tab_goes_when_alt_does) {
    H h;
    start(h, {toplevel(1), toplevel(2), toplevel(3)});
    const mayag::Mods alt{.alt = true};
    h.send(ModsInput{{8, 0, 0, 0}});
    key(h, 15, mayag::Key::tab, alt);
    key(h, 15, mayag::Key::tab, alt, false);
    CHECK(h.model().switcher.has_value());
    CHECK_EQ(h.model().stack.active(), 3u);  // not yet
    key(h, 15, mayag::Key::tab, alt);
    key(h, 15, mayag::Key::tab, alt, false);
    h.send(ModsInput{{0, 0, 0, 0}});
    CHECK(!h.model().switcher);
    CHECK_EQ(h.model().stack.active(), 1u);
    // One tab: the one before this one.
    h.send(ModsInput{{8, 0, 0, 0}});
    key(h, 15, mayag::Key::tab, alt);
    h.send(ModsInput{{0, 0, 0, 0}});
    CHECK_EQ(h.model().stack.active(), 3u);
    CHECK(said<link::up::Key>(h).empty());
}

TEST(super_alone_opens_the_launcher_and_typing_finds) {
    H h;
    start(h);
    h.send(Heard{link::down::Apps{{{"a", "Files", "", "files", false}, {"b", "Firefox", "Browse", "firefox", false}}}});
    key(h, 125, mayag::Key::super, {});
    CHECK(!h.model().launcher.open);
    key(h, 125, mayag::Key::super, {}, false);
    CHECK(h.model().launcher.open);
    h.send(mayag::TextEvent{.text = "fire"});
    key(h, 28, mayag::Key::enter, {});
    CHECK((ordered<order::Spawn>(h) == std::vector{manager::order::Spawn{"firefox", 1}}));
    CHECK(!h.model().launcher.open);
    CHECK(said<link::up::Key>(h).empty());
    // With another key it is a chord.
    key(h, 125, mayag::Key::super, {});
    key(h, 105, mayag::Key::left, {.super = true});
    key(h, 125, mayag::Key::super, {}, false);
    CHECK(!h.model().launcher.open);
    CHECK(frame(h, 2).fill == manager::Fill::left);
}

TEST(an_applications_keys_are_its_own) {
    H h;
    start(h);
    key(h, 105, mayag::Key::left, {.alt = true});  // a browser's Back
    key(h, 16, mayag::Key::q, {.ctrl = true});
    CHECK_EQ(said<link::up::Key>(h).size(), 2u);
}

TEST(a_picture_of_every_state) {
    // view() of everything there is to see: that it draws, and settles.
    H h;
    start(h);
    (void)Desktop::view(h.model());
    down(h, title(h, 2));
    move(h, {0, 400});
    CHECK(h.model().preview.has_value());
    (void)Desktop::view(h.model());
    up(h, {0, 400});
    h.send(ModsInput{{8, 0, 0, 0}});
    key(h, 15, mayag::Key::tab, {.alt = true});
    (void)Desktop::view(h.model());
    key(h, 1, mayag::Key::escape, {.alt = true});
    down(h, title(h, 1), mayag::MouseButton::right);
    (void)Desktop::view(h.model());
    click(h, {2, 846});
    (void)Desktop::view(h.model());
    for (int i = 0; i < 300; ++i) h.send(Head::Tick{1.0 / 60});
    CHECK(std::ranges::none_of(h.model().moving, [](const auto& x) { return x.second.animating(); }));
    h.send(manager::News{manager::news::Held{manager::Holder::other}});
    (void)Desktop::view(h.model());
}
