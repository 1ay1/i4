// tests/test_head.cpp — i4-head's decisions and its pixel conversion.
//
// The head program is pure, so it runs under jaal::headless: messages in,
// recorded effects out. No window, no GPU, no session.
#include <jaal/host/headless.hpp>

#include <algorithm>

#include "check.hpp"
#include "head/head.hpp"
#include "head/pixels.hpp"
#include "i4/base/match.hpp"

using namespace i4;
using namespace i4::head;

namespace {

using H = jaal::headless<Head>;

std::vector<link::Up> said(H& h) {
    std::vector<link::Up> out;
    for (const auto& s : h.effects<do_say>()) out.push_back(s.message);
    h.record().clear();
    return out;
}

/// A head welcomed into a session with one output and two windows.
void welcome(H& h) {
    link::Server server;
    (void)server.apply(wm::ev::OutputAdded{wm::OutputInfo{"A", {0, 0, 1000, 800}}});
    (void)server.apply(wm::ev::WindowMapped{wm::WindowId{1}, {"a", "a", {}, false}});
    (void)server.apply(wm::ev::WindowMapped{wm::WindowId{2}, {"b", "b", {}, false}});
    h.send(Heard{*server.receive(link::Replica::hello()).to_sender, std::nullopt});
}

std::vector<std::byte> bytes(std::initializer_list<int> xs) {
    std::vector<std::byte> v;
    for (int x : xs) v.push_back(static_cast<std::byte>(x));
    return v;
}

}  // namespace

// -- pixels --------------------------------------------------------------------------

TEST(shm_pixels_are_swizzled_and_unpremultiplied) {
    // Two pixels, little-endian BGRA: opaque red, and half-transparent white
    // (premultiplied: 128,128,128,128).
    const auto mem = bytes({0, 0, 255, 255, 128, 128, 128, 128});
    auto img = convert(mem, Layout{2, 1, 0, 8, true});
    CHECK(img.has_value());
    if (!img) return;
    CHECK((std::vector<int>(img->rgba.begin(), img->rgba.end()) == std::vector<int>{255, 0, 0, 255, 255, 255, 255, 128}));
}

TEST(xrgb_ignores_the_padding_byte) {
    const auto mem = bytes({10, 20, 30, 0});
    auto img = convert(mem, Layout{1, 1, 0, 4, false});
    CHECK(img && (std::vector<int>(img->rgba.begin(), img->rgba.end()) == std::vector<int>{30, 20, 10, 255}));
}

TEST(offset_and_stride_select_the_frame) {
    // A pool of 16 bytes: 4 of padding, then a 1x2 frame with an 8-byte stride.
    const auto mem = bytes({9, 9, 9, 9, /*row0*/ 1, 2, 3, 255, 9, 9, 9, 9, /*row1*/ 4, 5, 6, 255});
    auto img = convert(mem, Layout{1, 2, 4, 8, true});
    CHECK(img && (std::vector<int>(img->rgba.begin(), img->rgba.end()) == std::vector<int>{3, 2, 1, 255, 6, 5, 4, 255}));
}

TEST(a_frame_larger_than_its_pool_is_refused) {
    const auto mem = bytes({0, 0, 0, 0});
    CHECK(!convert(mem, Layout{2, 1, 0, 8, true}).has_value());
    CHECK(!convert(mem, Layout{1, 1, 4, 4, true}).has_value());
    CHECK(!convert(mem, Layout{1, 1, 0, 2, true}).has_value());  // stride shorter than a row
}

// -- the program ---------------------------------------------------------------------

TEST(the_head_says_hello_first) {
    H h;
    const auto s = said(h);
    CHECK(s.size() == 1 && s.front() == link::Replica::hello());
    h.send(GpuReady{{link::up::Format{0x34325241, 0}}});  // the GPU came up
    const auto c = said(h);
    CHECK(c.size() == 1 && is<link::up::Caps>(c.front()));
}

TEST(on_welcome_it_reports_its_screen) {
    H h;
    (void)said(h);
    welcome(h);
    const auto s = said(h);
    CHECK_EQ(s.size(), 1u);
    const auto* r = s.empty() ? nullptr : std::get_if<link::up::Request>(&s.front());
    CHECK(r && is<wm::ev::OutputChanged>(r->event));
}

TEST(a_bound_key_is_predicted_and_sent_as_a_request) {
    H h;
    welcome(h);
    (void)said(h);
    CHECK_EQ(wm::shape(h.model().replica.shown()), std::string("H[a b*]"));
    h.send(mayag::KeyEvent{mayag::Key::h, mayag::Mods{.alt = true}});
    // Shown at once, before any server has answered.
    CHECK_EQ(wm::shape(h.model().replica.shown()), std::string("H[a* b]"));
    const auto s = said(h);
    CHECK(s.size() == 1 && is<link::up::Request>(s.front()));
}

TEST(an_unbound_key_goes_to_the_client_as_evdev) {
    H h;
    welcome(h);
    (void)said(h);
    h.send(mayag::KeyEvent{mayag::Key::a, mayag::Mods{.shift = true}});
    const auto s = said(h);
    CHECK_EQ(s.size(), 2u);  // press, release
    if (s.size() != 2) return;
    const auto* down = std::get_if<link::up::Key>(&s[0]);
    const auto* up = std::get_if<link::up::Key>(&s[1]);
    CHECK(down && down->code == 30 && down->pressed && down->mods.has(wm::Mod::shift));
    CHECK(up && up->code == 30 && !up->pressed);
    CHECK_EQ(wm::shape(h.model().replica.shown()), std::string("H[a b*]"));
}

TEST(with_a_raw_keyboard_a_held_key_stays_held) {
    H h;
    welcome(h);
    (void)said(h);
    h.send(KeymapInput{"xkb_keymap { };"});
    CHECK((said(h) == std::vector<link::Up>{link::up::Keyboard{"xkb_keymap { };", 25, 600}}));
    const mayag::KeyEvent a{mayag::Key::a, {}};
    h.send(KeyInput{30, true, a});
    h.send(mayag::KeyEvent{a});  // mayag's own reading of the same press: not sent twice
    h.send(KeyInput{30, true, a});  // a platform repeat: the client repeats on its own
    auto s = said(h);
    CHECK_EQ(s.size(), 1u);
    CHECK((s.size() == 1 && s.front() == link::Up{link::up::Key{30, true, {}}}));
    h.send(KeyInput{30, false, a});
    s = said(h);
    CHECK((s.size() == 1 && s.front() == link::Up{link::up::Key{30, false, {}}}));
}

TEST(a_binding_key_never_reaches_the_client_not_even_its_release) {
    H h;
    welcome(h);
    (void)said(h);
    h.send(KeymapInput{"k"});
    (void)said(h);
    h.send(KeyInput{35, true, mayag::KeyEvent{mayag::Key::h, mayag::Mods{.alt = true}}});
    auto s = said(h);
    CHECK(s.size() == 1 && is<link::up::Request>(s.front()));
    h.send(KeyInput{35, false, mayag::KeyEvent{mayag::Key::h, mayag::Mods{.alt = true}}});
    CHECK(said(h).empty());
}

TEST(losing_the_keyboard_releases_what_is_held) {
    H h;
    welcome(h);
    (void)said(h);
    h.send(KeymapInput{"k"});
    h.send(KeyInput{42, true, mayag::KeyEvent{mayag::Key::unknown, mayag::Mods{.shift = true}}});
    h.send(ModsInput{{1, 0, 0, 0}});
    (void)said(h);
    h.send(KeyboardLeft{});
    const auto s = said(h);
    CHECK((s == std::vector<link::Up>{link::up::Key{42, false, {}}, link::up::Modifiers{0, 0, 0, 0}}));
}

TEST(a_frame_is_uploaded_and_acknowledged) {
    H h;
    welcome(h);
    (void)said(h);
    mayag::ImageData img;
    img.width = img.height = 1;
    img.rgba = {1, 2, 3, 255};
    h.send(Heard{link::down::Content{wm::WindowId{1}, 5, {1, 1}, link::down::ShmLayout{0, 4, true}},
                 jaal::shared<mayag::ImageData>::make(std::move(img))});
    CHECK_EQ(h.effects<mayag::upload_image>().size(), 1u);
    const auto s = said(h);
    // Copied, so the client's memory is free at once; shown, so it may draw.
    CHECK((s.size() == 2 && s.front() == link::Up{link::up::Released{wm::WindowId{1}, 5}}));
    CHECK((s.size() == 2 && s.back() == link::Up{link::up::Shown{wm::WindowId{1}, 5}}));
    CHECK(h.model().textures.contains(wm::WindowId{1}));
}

TEST(the_pointer_is_reported_in_desktop_pixels) {
    H h;
    welcome(h);
    (void)said(h);
    h.send(mayag::MouseMove{{100.0f, 100.0f + bar_height}});
    const auto s = said(h);
    CHECK((s.size() == 1 && s.front() == link::Up{link::up::Motion{{100, 100}}}));
}

TEST(a_scroll_moves_the_pixels_at_once_and_the_session_move_settles_it) {
    H h;
    welcome(h);
    (void)said(h);
    // A remote window with pixels, under the pointer.
    mayag::ImageData img;
    img.width = img.height = 1;
    img.rgba = {1, 2, 3, 255};
    h.send(Heard{link::down::Content{wm::WindowId{2}, 1, {1, 1}, link::down::ShmLayout{0, 4, true}},
                 jaal::shared<mayag::ImageData>::make(std::move(img))});
    const auto& tiles = h.model().arranged.screens.front().tiles;
    const auto it = std::ranges::find_if(tiles, [](const auto& t) { return t.window == wm::WindowId{2}; });
    CHECK(it != tiles.end());
    h.send(mayag::MouseMove{{static_cast<float>(it->frame.left() + 10), static_cast<float>(it->frame.top() + 10) + bar_height}});
    // Three notches down: 45 px predicted, and sent.
    link::up::Scroll s;
    s.dy = 45 * 256;
    h.send(ScrollInput{s});
    CHECK(h.model().shifts.contains(wm::WindowId{2}));
    CHECK(h.model().shifts.at(wm::WindowId{2}) == 45.0f);
    CHECK(std::ranges::any_of(said(h), [](const link::Up& u) { return is<link::up::Scroll>(u); }));
    // The session's move answers 30 px of it (scale 1): 15 still predicted.
    link::down::Encoded e;
    e.keyframe = false;
    e.scroll = link::down::Move{0, 0, 1, 1, 30};
    h.send(Heard{link::down::Content{wm::WindowId{2}, 2, {1, 1}, e}});
    CHECK(h.model().shifts.contains(wm::WindowId{2}) && h.model().shifts.at(wm::WindowId{2}) == 15.0f);
    // The rest: settled, nothing left to guess.
    e.scroll = link::down::Move{0, 0, 1, 1, 15};
    h.send(Heard{link::down::Content{wm::WindowId{2}, 3, {1, 1}, e}});
    CHECK(!h.model().shifts.contains(wm::WindowId{2}));
}

TEST(a_window_that_does_not_scroll_drops_the_guess) {
    H h;
    welcome(h);
    (void)said(h);
    mayag::ImageData img;
    img.width = img.height = 1;
    img.rgba = {1, 2, 3, 255};
    h.send(Heard{link::down::Content{wm::WindowId{2}, 1, {1, 1}, link::down::ShmLayout{0, 4, true}},
                 jaal::shared<mayag::ImageData>::make(std::move(img))});
    const auto& tiles = h.model().arranged.screens.front().tiles;
    const auto it = std::ranges::find_if(tiles, [](const auto& t) { return t.window == wm::WindowId{2}; });
    h.send(mayag::MouseMove{{static_cast<float>(it->frame.left() + 10), static_cast<float>(it->frame.top() + 10) + bar_height}});
    link::up::Scroll s;
    s.dy = 45 * 256;
    h.send(ScrollInput{s});
    CHECK(h.model().shifts.contains(wm::WindowId{2}));
    // htop ignores the wheel: frames keep coming, none of them a move.
    link::down::Encoded e;
    e.keyframe = false;
    for (std::uint64_t g = 2; g < 5; ++g) h.send(Heard{link::down::Content{wm::WindowId{2}, g, {1, 1}, e}});
    CHECK(!h.model().shifts.contains(wm::WindowId{2}));
}

TEST(i3_exit_quits) {
    H h;
    welcome(h);
    h.send(mayag::KeyEvent{mayag::Key::e, mayag::Mods{.shift = true, .alt = true}});
    CHECK(h.kernel().quitting());
}

// -- over the four roles: the window manager is in here ----------------------------------

namespace {

struct Roles {
    Roles() { options.peers = true; }
    ~Roles() { options.peers = false; }
    Roles(const Roles&) = delete;
    Roles& operator=(const Roles&) = delete;
};

manager::Orders ordered(H& h) {
    manager::Orders out;
    for (const auto& o : h.effects<do_order>()) out.insert(out.end(), o.orders.begin(), o.orders.end());
    h.record().clear();
    return out;
}
template <class T>
std::vector<T> all(const manager::Orders& orders) {
    std::vector<T> out;
    for (const auto& o : orders)
        if (const auto* x = std::get_if<T>(&o)) out.push_back(*x);
    return out;
}

/// Told of a session with one output and two windows, managed by `by`.
void told(H& h, manager::Holder by) {
    manager::Output o;
    o.id = 1, o.name = "one", o.size = {1000, 800};
    manager::Window a, b;
    a.id = 1, a.app_id = "a";
    b.id = 2, b.app_id = "b";
    h.send(manager::News{manager::news::Held{by}});
    h.send(manager::News{manager::news::Batch{{{o}, {a, b}, {}}}});
}
void managing(H& h) {
    told(h, manager::Holder::none);
    h.send(manager::News{manager::news::Held{manager::Holder::you}});
    h.record().clear();
}
const mayag::KeyEvent kAltH{mayag::Key::h, mayag::Mods{.alt = true}};

}  // namespace

TEST(over_the_roles_it_says_its_size_and_then_claims) {
    const Roles roles;
    H h;
    CHECK(said(h).empty());  // no hello: that is the link's
    h.send(mayag::KeyEvent{mayag::Key::a, {}});
    CHECK(said(h).empty());  // nothing to type into yet
    told(h, manager::Holder::none);
    const auto sizes = h.effects<do_resize>();
    CHECK(sizes.size() == 1 && sizes.front().size == (Size<space::Desktop>{1280, 800 - static_cast<std::int32_t>(bar_height)}));
    CHECK((ordered(h) == manager::Orders{manager::order::Claim{false}}));
    h.send(manager::News{manager::news::Held{manager::Holder::you}});
    CHECK_EQ(wm::shape(h.model().manager->brain().state()), std::string("H[a b*]"));
    CHECK_EQ(all<manager::order::Commit>(ordered(h)).size(), 1u);
}

TEST(over_the_roles_a_chord_is_decided_here_and_drawn_at_once) {
    const Roles roles;
    H h;
    managing(h);
    h.send(kAltH);
    CHECK_EQ(wm::shape(h.model().manager->brain().state()), std::string("H[a* b]"));
    CHECK(h.model().arranged.keyboard_focus == wm::WindowId{1});
    CHECK((all<manager::order::Focus>(ordered(h)) == std::vector{manager::order::Focus{1}}));
}

TEST(over_the_roles_a_click_focuses_before_it_arrives) {
    const Roles roles;
    H h;
    managing(h);
    h.send(mayag::MouseDown{{10.0f, 100.0f}});
    CHECK((all<manager::order::Focus>(ordered(h)) == std::vector{manager::order::Focus{1}}));
    h.send(mayag::MouseDown{{12.0f, 100.0f}});
    CHECK(ordered(h).empty());
}

TEST(over_the_roles_anothers_arrangement_is_drawn_until_somebody_types_here) {
    const Roles roles;
    H h;
    told(h, manager::Holder::other);
    CHECK(ordered(h).empty());
    h.send(Scene{{{wm::WindowId{2}, {{2, 2}, {496, 796}}, 0, true, 2, wm::kUnfocusedColour},
                  {wm::WindowId{1}, {{502, 2}, {496, 796}}, 1, true, 2, wm::kFocusedColour}}});
    const auto& tiles = h.model().arranged.screens.at(0).tiles;
    CHECK_EQ(tiles.size(), 2u);
    CHECK((tiles.at(1).frame == Rect<space::Desktop>{{500, 0}, {500, 800}}) && tiles.at(1).focused && tiles.at(1).label == "a");
    CHECK(!tiles.at(0).focused);
    h.send(kAltH);
    CHECK((ordered(h) == manager::Orders{manager::order::Claim{true}}));
    h.send(manager::News{manager::news::Held{manager::Holder::you}});
    CHECK_EQ(wm::shape(h.model().manager->brain().state()), std::string("H[a* b]"));
}

TEST(over_the_roles_a_closed_window_gives_its_textures_back) {
    const Roles roles;
    H h;
    managing(h);
    mayag::ImageData img;
    img.width = img.height = 1;
    img.rgba = {1, 2, 3, 255};
    h.send(Heard{link::down::Content{wm::WindowId{1}, 5, {1, 1}, link::down::ShmLayout{0, 4, true}},
                 jaal::shared<mayag::ImageData>::make(std::move(img))});
    CHECK(h.model().textures.contains(wm::WindowId{1}));
    manager::Window a;
    a.id = 1, a.closed = true;
    h.record().clear();
    h.send(manager::News{manager::news::Batch{{{}, {a}, {}}}});
    CHECK(!h.model().textures.contains(wm::WindowId{1}));
    CHECK_EQ(h.effects<do_forget>().size(), 1u);
}
