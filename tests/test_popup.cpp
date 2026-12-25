// tests/test_popup.cpp — where menus go, and when (src/server/popup.hpp, Desk).
#include <jaal/host/headless.hpp>

#include "check.hpp"
#include "server/popup.hpp"
#include "server/session.hpp"

using namespace i4;
using namespace i4::server;

namespace {

using H = jaal::headless<Session>;
using Area = Rect<space::Desktop>;
constexpr wm::WindowId kWindow{1}, kMenu{2}, kSub{3};

/// Below a button, to its right: a menu. (anchor bottom_left, gravity bottom_right)
Positioner menu(Area button, Size<space::Desktop> size, std::uint32_t adjust = 0) { return {size, button, 6, 8, adjust, {}}; }

/// A head on a session of 1000x800 with one window, all of it.
void start(H& h) {
    h.send(ev::OutputReady{wm::OutputInfo{"A", {0, 0, 1000, 800}}});
    h.send(ev::Mapped{kWindow, {"a", "a", {}, false}});
    h.send(ev::HeadJoined{HeadId{1}});
    h.send(ev::HeadSaid{HeadId{1}, link::Replica::hello()});
    h.send(ev::Committed{kWindow, 1, {1000, 800}});
    h.record().clear();
}
void open(H& h, wm::WindowId id, wm::WindowId parent, Area button, bool grab) {
    h.send(ev::PopupAsked{id, parent, menu(button, {200, 300}, 63), {}, grab});
    h.send(ev::Committed{id, 1, {220, 330}, 0, {10, 10}});
}
void press(H& h, Point<space::Desktop> at) {
    h.send(ev::HeadSaid{HeadId{1}, link::up::Motion{at}});
    h.send(ev::HeadSaid{HeadId{1}, link::up::Button{0x110, true}});
    h.send(ev::HeadSaid{HeadId{1}, link::up::Button{0x110, false}});
}

}  // namespace

TEST(a_menu_hangs_from_its_button) {
    const Area screen{0, 0, 1000, 800};
    CHECK((place(menu({100, 50, 60, 20}, {200, 300}), screen) == Area{100, 70, 200, 300}));
    // Flipped above it when there is no room below; slid in from the side.
    CHECK((place(menu({900, 700, 60, 20}, {200, 300}, 1 | 8), screen) == Area{800, 400, 200, 300}));
    // Nothing allowed: where it asked.
    CHECK((place(menu({900, 700, 60, 20}, {200, 300}), screen) == Area{900, 720, 200, 300}));
    // Taller than the screen: cut to it.
    CHECK((place(menu({0, 0, 60, 20}, {200, 2000}, 2 | 32), screen) == Area{0, 0, 200, 800}));
    // In the middle of its rectangle, by default.
    CHECK((place({{100, 100}, {0, 0, 500, 300}, 0, 0, 0, {5, 0}}, screen) == Area{205, 100, 100, 100}));
}

TEST(a_popup_is_shown_over_its_window_less_its_shadow) {
    H h;
    start(h);
    const auto at = h.model().desk.origin(kWindow);
    open(h, kMenu, kWindow, {100, 50, 60, 20}, true);
    const auto placed = h.effects<do_place_popup>();
    CHECK((placed.size() == 1 && placed[0].rect == Area{100, 70, 200, 300}));
    const auto& top = h.model().scene.back();
    CHECK((top.window == kMenu && top.parent == kWindow && top.shown));
    CHECK((top.rect == Area{at + Point<space::Desktop>{90, 60}, {220, 330}}));
    // It is typed to, and gone it is not.
    const auto to = h.effects<do_keyboard_focus>();
    CHECK((!to.empty() && to.back().window == kMenu));
    h.send(ev::Unmapped{kMenu});
    CHECK((h.effects<do_keyboard_focus>().back().window == kWindow));
    CHECK_EQ(h.model().scene.size(), 1u);
}

TEST(a_click_elsewhere_closes_menus_the_last_first) {
    H h;
    start(h);
    open(h, kMenu, kWindow, {100, 50, 60, 20}, true);
    open(h, kSub, kMenu, {200, 40, 10, 20}, true);
    h.record().clear();
    press(h, h.model().desk.origin(kSub) + Point<space::Desktop>{20, 20});
    CHECK(h.effects<do_dismiss>().empty());
    const auto in = h.effects<do_pointer_at>();
    CHECK((!in.empty() && in.back().window == kSub && in.back().at == Point<space::Surface>{20, 20}));
    press(h, {-50, -50});
    const auto gone = h.effects<do_dismiss>();
    CHECK((gone.size() == 2 && gone[0].window == kSub && gone[1].window == kMenu));
    press(h, {-50, -50});
    CHECK_EQ(h.effects<do_dismiss>().size(), 2u);  // told once
}

TEST(a_menu_goes_when_another_window_is_typed_to) {
    H h;
    start(h);
    open(h, kMenu, kWindow, {100, 50, 60, 20}, true);
    h.send(ev::Mapped{wm::WindowId{9}, {"b", "b", {}, false}});
    CHECK_EQ(h.effects<do_dismiss>().size(), 1u);
    // A tooltip has no grab: it is its application's to put away.
    open(h, wm::WindowId{10}, wm::WindowId{9}, {0, 0, 10, 10}, false);
    press(h, {-50, -50});
    CHECK_EQ(h.effects<do_dismiss>().size(), 1u);
    // Its window gone, it is nowhere; and then it goes too.
    h.send(ev::Unmapped{wm::WindowId{9}});
    CHECK((h.model().scene.size() == 2 && h.model().scene.back().window == kMenu));
    h.send(ev::Unmapped{wm::WindowId{10}});
    CHECK(!h.model().desk.popups.contains(wm::WindowId{10}));
}
