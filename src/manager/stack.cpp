// src/manager/stack.cpp — an ordinary desktop's window manager (stack.hpp).
//
// Everything changes `frames_`, and commit() then says what differs from what
// the session was last told.
#include "stack.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <sstream>
#include <utility>

#include "i4/base/match.hpp"

namespace i4::manager {

namespace {

/// The property the windows' places are kept in, for the next manager.
constexpr std::string_view kSaved = "desk.0";
/// Within this of the screen's edge, a window being moved snaps to it.
constexpr std::int32_t kSnap = 12;
/// A press on a title bar is a move only from here on.
constexpr std::int32_t kSlack = 5;
/// The least of a window that stays on the screen, and the least it is.
constexpr std::int32_t kGrip = 80;
constexpr Size<space::Desktop> kLeast{160, 60};
/// i4_manager_v1.capabilities: menu, maximize, fullscreen, minimize.
constexpr std::uint32_t kCapabilities = 1 | 2 | 4 | 8;

const char* name(Fill f) {
    switch (f) {
        case Fill::none: return "";
        case Fill::maximized: return " max";
        case Fill::left: return " left";
        case Fill::right: return " right";
        case Fill::top_left: return " top-left";
        case Fill::top_right: return " top-right";
        case Fill::bottom_left: return " bottom-left";
        case Fill::bottom_right: return " bottom-right";
    }
    return "";
}

}  // namespace

// -- what there is ------------------------------------------------------------------

const Window* Stack::window(std::uint32_t id) const {
    const auto it = std::ranges::find(windows_, id, &Window::id);
    return it == windows_.end() ? nullptr : &*it;
}
const Stack::Frame* Stack::frame(std::uint32_t id) const {
    const auto it = std::ranges::find(frames_, id, &Frame::window);
    return it == frames_.end() ? nullptr : &*it;
}
Stack::Frame* Stack::find(std::uint32_t id) { return const_cast<Frame*>(std::as_const(*this).frame(id)); }

Stack::Rect Stack::work() const { return {0, 0, screen_.width, std::max(0, screen_.height - look_.panel)}; }

Stack::Rect Stack::area(Fill fill) const {
    const auto w = work();
    const auto half_w = w.size.width / 2, half_h = w.size.height / 2;
    const Rect left{0, 0, half_w, w.size.height}, right{half_w, 0, w.size.width - half_w, w.size.height};
    const Rect top{0, 0, w.size.width, half_h}, bottom{0, half_h, w.size.width, w.size.height - half_h};
    switch (fill) {
        case Fill::none:
        case Fill::maximized: return w;
        case Fill::left: return left;
        case Fill::right: return right;
        case Fill::top_left: return left.intersected(top);
        case Fill::top_right: return right.intersected(top);
        case Fill::bottom_left: return left.intersected(bottom);
        case Fill::bottom_right: return right.intersected(bottom);
    }
    return w;
}

bool Stack::titled(const Frame& f) const {
    const auto* w = window(f.window);
    return w && !w->own_frame && !f.fullscreen;
}

Stack::Rect Stack::outer(const Frame& f) const {
    if (f.fullscreen) return {{}, screen_};
    return f.fill == Fill::none ? f.normal : area(f.fill);
}

Stack::Rect Stack::content(const Frame& f) const {
    auto r = outer(f);
    if (titled(f)) {
        r.origin.y += look_.title;
        r.size.height -= look_.title;
    }
    return {r.origin, {std::max(1, r.size.width), std::max(1, r.size.height)}};
}

std::string Stack::overview() const {
    std::string out = "[desktop]";
    for (const auto& f : frames_) {
        const auto* w = window(f.window);
        if (!w || !f.placed) continue;
        out += " " + w->app_id + to_string(outer(f)) + (f.fullscreen ? " full" : name(f.fill)) + (f.minimized ? " min" : "") +
               (f.window == active_ ? "*" : "");
    }
    return out;
}

// -- the session --------------------------------------------------------------------

Orders Stack::claim(bool replace) {
    if (mine() || !attached_ || std::exchange(claiming_, true)) return {};
    return {order::Claim{replace}};
}

Orders Stack::hear(News news) {
    return match(
        std::move(news),
        [&](news::Held h) -> Orders {
            const bool was = mine();
            holder_ = h.by;
            claiming_ = false;
            if (!was && mine()) return take_over();
            if (was) drag_.reset();
            return attached_ && h.by == Holder::none ? claim(false) : Orders{};
        },
        [&](news::Batch b) -> Orders {
            note(std::move(b.facts));
            if (!std::exchange(attached_, true)) return holder_ == Holder::you ? take_over() : claim(true);
            return mine() ? update() : Orders{};
        },
        [&](news::Interacted i) -> Orders { return mine() && active_ != i.window ? activate(i.window) : Orders{}; },
        [&](news::Chord c) -> Orders { return {order::Handled{c.asked}}; },
        [&](news::Message m) -> Orders {
            auto text = m.name == "get_tree"  ? overview()
                        : m.name == "command" ? std::string(m.body.empty() ? "" : "a desktop takes no commands")
                                              : "unknown message: " + m.name;
            return {order::Reply{m.asked, text.substr(0, kLargest)}};
        });
}

void Stack::note(Facts facts) {
    for (const auto& o : facts.outputs)
        if (!o.removed && (output_ == 0 || output_ == o.id)) {
            output_ = o.id;
            screen_ = o.size;
        } else if (o.removed && output_ == o.id) {
            output_ = 0;
        }
    for (auto& w : facts.windows) {
        const auto it = std::ranges::find(windows_, w.id, &Window::id);
        if (it == windows_.end()) windows_.push_back(std::move(w));
        else *it = std::move(w);
    }
    for (auto& [key, value] : facts.properties) properties_[key] = std::move(value);
}

Orders Stack::take_over() {
    told_.clear();
    told_order_.clear();
    told_focus_.reset();
    saved_.clear();
    serial_ = 0;
    drag_.reset();
    away_.clear();
    restore();
    auto out = update();
    out.insert(out.begin(), order::Capabilities{kCapabilities});
    if (!std::holds_alternative<order::Commit>(out.back())) out.push_back(order::Commit{++serial_});
    return out;
}

Orders Stack::update() {
    std::erase_if(windows_, [&](const Window& w) {
        if (!w.closed) return false;
        std::erase_if(frames_, [&](const Frame& f) { return f.window == w.id; });
        std::erase(away_, w.id);
        told_.erase(w.id);
        std::erase(told_order_, w.id);
        if (drag_ && drag_->window == w.id) drag_.reset();
        if (active_ == w.id) active_ = 0;
        return true;
    });
    if (active_ == 0 && away_.empty()) next_active();
    for (auto& w : windows_) {
        auto* f = find(w.id);
        if (!f) {
            f = &frames_.emplace_back();
            f->window = w.id;
        }
        // Where it goes depends on how big it is: once it has drawn.
        if (!f->placed) {
            if (w.drew.empty() || work().empty()) continue;
            put(*f);
            activated(w.id);
        } else if (f->own_size && f->fill == Fill::none && !f->fullscreen && !w.drew.empty()) {
            f->normal.size = {w.drew.width, w.drew.height + (titled(*f) ? look_.title : 0)};
        }
        asked(w);
        w.asked.clear();
    }
    for (auto& f : frames_) reachable(f.normal);
    return commit();
}

void Stack::asked(const Window& w) {
    for (const auto& a : w.asked) {
        auto* f = find(w.id);
        switch (a.what) {
            case Ask::fullscreen: f->fullscreen = a.value != 0; break;
            case Ask::maximize: {
                // One told that it always is (commit()) can only ask to leave:
                // its button is a toggle.
                const bool is = f->fill == Fill::maximized, to = w.own_frame && a.value == 0 ? !is : a.value != 0;
                if (to == is) break;
                f->fill = to ? Fill::maximized : Fill::none;
                f->own_size = false;
                break;
            }
            case Ask::minimize:
                minimized(*f, true);
                next_active();
                break;
            case Ask::attention: f->attention = active_ != w.id; break;
            case Ask::move:
            case Ask::resize:
            case Ask::menu: wishes_.push_back({w.id, a.what, a.value}); break;
        }
    }
}

/// Say what differs from what was said, in one commit; nothing if nothing does.
Orders Stack::commit() {
    Orders out;
    if (!mine() || output_ == 0) return out;
    std::vector<std::uint32_t> now;
    for (const auto& f : frames_) {
        if (!f.placed) continue;
        now.push_back(f.window);
        auto [it, fresh] = told_.try_emplace(f.window);
        auto& t = it->second;
        if (const auto c = content(f); fresh || t.content != c) out.push_back(order::Place{f.window, output_, t.content = c});
        const bool sizing = drag_ && drag_->window == f.window && drag_->edges != 0;
        // One that draws its own frame puts a margin of shadow around it, which
        // the session would take for the window. Only a maximized one does not.
        const bool bare = window(f.window)->own_frame;
        const order::States s{f.window, f.fullscreen, !f.fullscreen && (bare || f.fill == Fill::maximized), sizing};
        if (fresh || t.states != s) out.push_back(t.states = s);
        if (fresh || t.shown == f.minimized) out.push_back(order::Show{f.window, t.shown = !f.minimized});
    }
    // Those that are already in this order among each other stay; from the
    // first that is not, each goes on top.
    auto at = told_order_.begin();
    bool raising = false;
    for (const auto id : now) {
        if (!raising) {
            at = std::find(at, told_order_.end(), id);
            raising = at == told_order_.end();
            if (!raising) ++at;
        }
        if (raising) out.push_back(order::Raise{id});
    }
    told_order_ = std::move(now);
    if (told_focus_ != active_) out.push_back(order::Focus{*(told_focus_ = active_)});
    if (!drag_)
        if (auto s = packed(); s != saved_) out.push_back(order::Store{std::string(kSaved), saved_ = std::move(s)});
    if (!out.empty()) out.push_back(order::Commit{++serial_});
    return out;
}

// -- kept on the session, for the next one -----------------------------------------------

std::string Stack::packed() const {
    std::string out;
    // From the top: what does not fit is what was used longest ago.
    for (auto f = frames_.rbegin(); f != frames_.rend(); ++f) {
        if (!f->placed) continue;
        const auto& n = f->normal;
        const int flags = (f->fullscreen ? 1 : 0) | (f->minimized ? 2 : 0) | (f->own_size ? 4 : 0);
        std::ostringstream line;
        line << f->window << ' ' << n.origin.x << ' ' << n.origin.y << ' ' << n.size.width << ' ' << n.size.height << ' '
             << static_cast<int>(f->fill) << ' ' << flags << '\n';
        if (out.size() + line.str().size() > kLargest) break;
        out += line.str();
    }
    return out;
}

void Stack::restore() {
    frames_.clear();
    active_ = 0;
    const auto it = properties_.find(kSaved);
    if (it == properties_.end()) return;
    std::istringstream in(it->second);
    Frame f;
    int fill = 0, flags = 0;
    while (in >> f.window >> f.normal.origin.x >> f.normal.origin.y >> f.normal.size.width >> f.normal.size.height >> fill >> flags) {
        const auto* w = window(f.window);
        if (!w || w->closed || f.normal.empty() || frame(f.window)) continue;
        f.fill = fill >= 0 && fill <= static_cast<int>(Fill::bottom_right) ? static_cast<Fill>(fill) : Fill::none;
        f.fullscreen = (flags & 1) != 0, f.minimized = (flags & 2) != 0, f.own_size = (flags & 4) != 0;
        f.placed = true;
        frames_.insert(frames_.begin(), f);
    }
}

// -- which is above, and which is typed in ----------------------------------------------------

/// Its dialogs stay above it, and the window it is a dialog of comes along.
void Stack::raise(std::uint32_t id) {
    const auto parent = [&](std::uint32_t of) {
        const auto* w = window(of);
        return w ? w->parent : 0;
    };
    std::set<std::uint32_t> line;
    auto root = id;
    for (auto at = id; at != 0 && line.insert(at).second; at = parent(at)) root = at;
    // Each, then its dialogs; the one that leads to `id` after the others.
    std::vector<std::uint32_t> up;
    std::set<std::uint32_t> seen;
    const auto visit = [&](this const auto& self, std::uint32_t w) -> void {
        if (!seen.insert(w).second) return;
        up.push_back(w);
        std::uint32_t last = 0;
        for (const auto& f : frames_)
            if (parent(f.window) == w) {
                if (line.contains(f.window)) last = f.window;
                else self(f.window);
            }
        if (last != 0) self(last);
    };
    visit(root);
    for (const auto w : up) {
        const auto it = std::ranges::find(frames_, w, &Frame::window);
        if (it != frames_.end()) std::rotate(it, it + 1, frames_.end());
    }
}

/// With its dialogs. What is put away goes under everything.
void Stack::minimized(Frame& f, bool is) {
    const auto id = f.window;
    std::vector<std::uint32_t> family{id};
    for (const auto& w : windows_)
        if (w.parent == id) family.push_back(w.id);
    for (const auto w : family)
        if (auto* x = find(w)) {
            x->minimized = is;
            if (w == active_ && is) active_ = 0;
        }
    if (is) std::ranges::stable_partition(frames_, &Frame::minimized);
}

void Stack::activated(std::uint32_t id) {
    auto* f = find(id);
    if (!f) return;
    away_.clear();
    f->attention = false;
    if (f->minimized) minimized(*f, false);
    raise(id);
    active_ = id;
}

void Stack::next_active() {
    if (const auto* now = frame(active_); now && !now->minimized) return;
    active_ = 0;
    for (auto f = frames_.rbegin(); f != frames_.rend() && active_ == 0; ++f)
        if (f->placed && !f->minimized) active_ = f->window;
}

// -- where a new one goes -----------------------------------------------------------------------

/// Some of its title stays where the pointer can take it.
void Stack::reachable(Rect& r) const {
    const auto w = work();
    if (w.empty() || r.empty()) return;
    const auto grip = std::min(kGrip, r.size.width);
    r.origin.x = std::clamp(r.origin.x, grip - r.size.width, std::max(grip - r.size.width, w.size.width - grip));
    r.origin.y = std::clamp(r.origin.y, 0, std::max(0, w.size.height - look_.title));
}

/// Where it covers the least of the others, and of such places the one
/// nearest the middle. A dialog: in the middle of its window.
void Stack::put(Frame& f) {
    const auto* w = window(f.window);
    const auto all = work();
    Size size{w->drew.width, w->drew.height + (titled(f) ? look_.title : 0)};
    f.placed = true;
    if (size.width > all.size.width || size.height > all.size.height) {
        size = {std::min(size.width, all.size.width), std::min(size.height, all.size.height)};
        f.own_size = false;
    }
    if (w->own_frame) f.own_size = false;
    f.normal.size = size;
    const auto centred = [&](Rect in) { return Point{in.center().x - size.width / 2, in.center().y - size.height / 2}; };
    const auto held = [&](Point p) {
        return Point{std::clamp(p.x, 0, std::max(0, all.size.width - size.width)),
                     std::clamp(p.y, 0, std::max(0, all.size.height - size.height))};
    };
    if (const auto* parent = frame(w->parent); parent && parent->placed) {
        f.normal.origin = held(centred(outer(*parent)));
        return;
    }

    std::vector<Rect> others;
    for (const auto& o : frames_)
        if (o.placed && !o.minimized && o.window != f.window && o.fill == Fill::none && !o.fullscreen) others.push_back(outer(o));
    const auto middle = centred(all);
    std::vector<std::int32_t> xs{middle.x, 0, all.size.width - size.width}, ys{middle.y, 0, all.size.height - size.height};
    for (const auto& o : others) {
        xs.insert(xs.end(), {o.left() - size.width, o.right()});
        ys.insert(ys.end(), {o.top() - size.height, o.bottom()});
    }
    std::int64_t least = -1, nearest = 0;
    for (const auto x : xs)
        for (const auto y : ys) {
            const auto at = held({x, y});
            std::int64_t covers = 0;
            for (const auto& o : others) covers += Rect{at, size}.intersected(o).size.area();
            const std::int64_t dx = at.x - middle.x, dy = at.y - middle.y, far = dx * dx + dy * dy;
            if (least >= 0 && (covers > least || (covers == least && far >= nearest))) continue;
            least = covers, nearest = far;
            f.normal.origin = at;
        }
    // Never exactly over another: its title bar would be hidden.
    for (bool again = true; again;) {
        again = false;
        for (const auto& o : others)
            if (std::abs(o.left() - f.normal.left()) < 8 && std::abs(o.top() - f.normal.top()) < 8) {
                const auto next = held(f.normal.origin + Point{look_.title, look_.title});
                again = next != f.normal.origin && next.y != f.normal.origin.y;
                f.normal.origin = next;
            }
    }
}

// -- what a person does ------------------------------------------------------------------------------

Orders Stack::activate(std::uint32_t id) {
    activated(id);
    return commit();
}

Orders Stack::minimize(std::uint32_t id) {
    if (auto* f = find(id)) minimized(*f, true);
    next_active();
    return commit();
}

Orders Stack::fill(std::uint32_t id, Fill to) {
    if (auto* f = find(id)) {
        f->fill = to;
        f->fullscreen = false;
        f->own_size = false;
        activated(id);
    }
    return commit();
}

Orders Stack::toggle_maximize(std::uint32_t id) {
    const auto* f = frame(id);
    return f ? fill(id, f->fill == Fill::maximized && !f->fullscreen ? Fill::none : Fill::maximized) : Orders{};
}

Orders Stack::toggle_fullscreen(std::uint32_t id) {
    if (auto* f = find(id)) {
        f->fullscreen = !f->fullscreen;
        f->own_size = false;
        activated(id);
    }
    return commit();
}

Orders Stack::push(std::uint32_t id, Direction to) {
    const auto* f = frame(id);
    if (!f) return {};
    using enum Fill;
    using D = Direction;
    switch (f->fill) {
        case none:
            if (to == D::down) return minimize(id);
            return fill(id, to == D::up ? maximized : to == D::left ? left : right);
        case maximized: return fill(id, to == D::down ? none : to == D::up ? maximized : to == D::left ? left : right);
        case left: return fill(id, to == D::up ? top_left : to == D::down ? bottom_left : to == D::left ? left : none);
        case right: return fill(id, to == D::up ? top_right : to == D::down ? bottom_right : to == D::left ? none : right);
        case top_left: return fill(id, to == D::up ? maximized : to == D::down ? left : to == D::right ? top_right : top_left);
        case top_right: return fill(id, to == D::up ? maximized : to == D::down ? right : to == D::left ? top_left : top_right);
        case bottom_left: return to == D::down ? minimize(id) : fill(id, to == D::up ? left : to == D::right ? bottom_right : bottom_left);
        case bottom_right: return to == D::down ? minimize(id) : fill(id, to == D::up ? right : to == D::left ? bottom_left : bottom_right);
    }
    return {};
}

Orders Stack::show_desktop() {
    if (!away_.empty()) {
        for (const auto id : std::exchange(away_, {}))
            if (auto* f = find(id)) f->minimized = false;
        std::ranges::stable_partition(frames_, &Frame::minimized);
        next_active();
        return commit();
    }
    for (auto& f : frames_)
        if (f.placed && !f.minimized) {
            away_.push_back(f.window);
            f.minimized = true;
        }
    active_ = 0;
    return commit();
}

Orders Stack::spawn(std::string command) const {
    return mine() ? Orders{order::Spawn{std::move(command), output_}} : Orders{};
}

// -- moving and sizing ---------------------------------------------------------------------------------

Orders Stack::begin_move(std::uint32_t id, Point at) {
    activated(id);
    if (const auto* f = frame(id); f && !f->fullscreen) drag_ = Drag{id, 0, at, outer(*f), *f};
    return commit();
}

Orders Stack::begin_resize(std::uint32_t id, std::uint32_t edges, Point at) {
    activated(id);
    if (auto* f = find(id); f && !f->fullscreen && edges != 0) {
        const auto was = *f;
        f->normal = outer(*f);
        f->fill = Fill::none;
        f->own_size = false;
        drag_ = Drag{id, edges, at, f->normal, was, true};
    }
    return commit();
}

Orders Stack::drag(Point at) {
    if (!drag_) return {};
    auto& d = *drag_;
    auto* f = find(d.window);
    const auto by = at - d.from;
    if (d.edges != 0) {
        const auto* w = window(d.window);
        const auto title = titled(*f) ? look_.title : 0;
        const auto least_w = std::max(kLeast.width, w->min.width), least_h = std::max(kLeast.height, w->min.height) + title;
        const auto most_w = w->max.width > 0 ? std::max(least_w, w->max.width) : 1 << 15;
        const auto most_h = w->max.height > 0 ? std::max(least_h, w->max.height + title) : 1 << 15;
        auto r = d.start;
        if (d.edges & edge::right) r.size.width += by.x;
        if (d.edges & edge::left) r.size.width -= by.x;
        if (d.edges & edge::bottom) r.size.height += by.y;
        if (d.edges & edge::top) r.size.height -= std::max(by.y, -d.start.origin.y);
        r.size = {std::clamp(r.size.width, least_w, most_w), std::clamp(r.size.height, least_h, most_h)};
        // The side that is not held stays where it is.
        if (d.edges & edge::left) r.origin.x = d.start.right() - r.size.width;
        if (d.edges & edge::top) r.origin.y = d.start.bottom() - r.size.height;
        f->normal = r;
        return commit();
    }
    if (!d.moved) {
        if (std::abs(by.x) < kSlack && std::abs(by.y) < kSlack) return {};
        d.moved = true;
        if (f->fill != Fill::none) {
            // Off its edge, at its own size, still under the pointer.
            const auto across = static_cast<std::int64_t>(d.from.x - d.start.left()) * f->normal.size.width / std::max(1, d.start.size.width);
            f->fill = Fill::none;
            d.start = {{d.from.x - static_cast<std::int32_t>(across), d.start.top()}, f->normal.size};
        }
    }
    f->normal.origin = d.start.origin + by;
    reachable(f->normal);
    const bool l = at.x <= kSnap, r = at.x >= screen_.width - 1 - kSnap;
    const bool high = at.y < screen_.height / 4, low = at.y > screen_.height * 3 / 4;
    d.snap = l               ? high ? Fill::top_left : low ? Fill::bottom_left : Fill::left
             : r             ? high ? Fill::top_right : low ? Fill::bottom_right : Fill::right
             : at.y <= kSnap ? Fill::maximized
                             : Fill::none;
    return commit();
}

Orders Stack::drop() {
    if (!drag_) return {};
    const auto d = *std::exchange(drag_, std::nullopt);
    if (auto* f = find(d.window); f && d.snap != Fill::none) {
        // Taken off it again, it goes back to where the move began.
        f->normal = d.was.normal;
        f->fill = d.snap;
        f->own_size = false;
    }
    return commit();
}

Orders Stack::cancel() {
    if (!drag_) return {};
    const auto d = *std::exchange(drag_, std::nullopt);
    if (auto* f = find(d.window)) f->normal = d.was.normal, f->fill = d.was.fill, f->own_size = d.was.own_size;
    return commit();
}

}  // namespace i4::manager
