// src/server/host_presenter.cpp — i4_presenter_v1 on the peers' socket.
//
// A presenter owns a screen (protocols/i4/i4-presenter-v1.xml). Its output is
// sent a display list (a node per window, where the window manager put it)
// and each node's frames; it says when a frame was seen. To the session it
// is a head that said Hello and samples nothing in place.
//
// Served is the smallest whole presenter, the one every head can be: the
// raw encoding. Not yet as the XML says:
//   * every frame is raw, whole, a copy: no buffer, tiles or video encoding,
//     no damage events, and `format` is ignored
//   * while a presenter is attached applications are offered no GPU buffer
//     layout (a dmabuf frame is not read back): they draw into shm
//   * mode is recorded and changes nothing: the session's one output keeps
//     the size i4d was started with, and scale 1
//   * the server keeps no frame clock: an application's frame callback
//     fires on `shown`, as with a head today, and the times are not used
//   * nodes are windows' main surfaces only (no popup, subsurface, layer or
//     decoration nodes: title bars are not drawn), `source` and `settled`
//     are never sent, and a border's colours are i3's defaults
//   * resume is not honoured: token is sent, and never accepted
//   * refresh ignores `have`: the node's frame is sent again
//   * a frame's serial is the arrangement in force when it is sent, not the
//     one the application drew it for
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <unistd.h>

#include <algorithm>
#include <array>

#include <i4/wl/proto/i4_presenter_v1.hpp>

#include "host.hpp"
#include "i4/base/match.hpp"

namespace i4::server {

namespace {

using P = wl::proto::i4_presenter_v1;
using O = wl::proto::i4_output_v1;
using Out = srv::Resource<O, 1>;

/// i3's client.focused and client.unfocused border colours.
constexpr std::uint32_t kFocused = 0xff4c7899, kUnfocused = 0xff333333;
/// Frames a presenter may leave unacknowledged before the oldest is forgotten.
constexpr std::size_t kUnshown = 64;

}  // namespace

void Host::bind_presenter(srv::Client& client, std::uint32_t version, id_t id) {
    auto l = std::make_shared<srv::RequestListener<P>>();
    l->on<P::requests::destroy>([] {});
    l->on<P::requests::create_output>([this, &client](srv::NewObject<O> made, std::string_view name, std::span<const std::byte>) {
        const Key output{&client, made.id()};
        const auto out = [this, output]() -> Output* {
            const auto it = presenters_.find(output);
            return it == presenters_.end() ? nullptr : &it->second;
        };
        const auto window_of = [out](std::uint32_t node) -> std::optional<wm::WindowId> {
            auto* o = out();
            const wm::WindowId w{node};
            return o && o->nodes.contains(w) ? std::optional{w} : std::nullopt;
        };
        // Acknowledging a frame before there is an output to have shown it on.
        const auto unready = [out, output] {
            if (auto* o = out(); o && o->ready) return false;
            Out{output.first, output.second}.post_error(O::error::not_ready, "a frame was acknowledged before ready");
            return true;
        };

        auto ol = std::make_shared<srv::RequestListener<O>>();
        ol->on<O::requests::destroy>([this, output] { drop_output(output); });
        ol->on<O::requests::mode>([out](std::int32_t w, std::int32_t h, std::uint32_t scale, std::uint32_t refresh) {
            if (auto* o = out()) o->width = w, o->height = h, o->scale = scale, o->refresh = refresh;
        });
        ol->on<O::requests::encoding>(
            [out](O::encoding e, O::chroma, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t) {
                if (auto* o = out(); o && e == O::encoding::raw) o->raw = true;
            });
        ol->on<O::requests::format>([](std::uint32_t, std::uint32_t, std::uint32_t) {});
        ol->on<O::requests::ready>([this, out, output] {
            auto* o = out();
            if (!o || o->ready) return;  // a later ready: nothing it changes is applied yet
            const Out r{output.first, output.second};
            if (!o->raw) return r.post_error(O::error::no_raw, "every presenter takes the raw encoding");
            o->ready = true;
            o->id = next_output_++;
            r.send<O::events::id>(o->id);
            std::array<std::byte, 16> token{};
            (void)::getrandom(token.data(), token.size(), 0);
            r.send<O::events::token>(std::span<const std::byte>{token});
            send_scene(output, *o);
            // Now it is a head: the session sends it every window's frame.
            const auto head = o->head;
            emit(ev::HeadJoined{head});
            emit(ev::HeadSaid{head, link::up::Hello{link::protocol}});
            emit(ev::HeadSaid{head, link::up::Caps{}});
        });
        ol->on<O::requests::shown>([this, out, window_of, unready](std::uint32_t node, std::uint32_t generation, std::uint32_t,
                                                                  std::uint32_t, std::uint32_t, std::uint32_t) {
            if (unready()) return;
            const auto w = window_of(node);
            if (!w) return;
            auto* o = out();
            auto& sent = o->nodes[*w].sent;
            const auto it = sent.find(generation);
            if (it == sent.end()) return;
            const auto content = it->second;
            sent.erase(sent.begin(), std::next(it));
            emit(ev::HeadSaid{o->head, link::up::Shown{*w, content}});
        });
        // A raw frame is a copy: its memory went back to the application
        // when it was sent.
        ol->on<O::requests::released>([unready](std::uint32_t, std::uint32_t) { (void)unready(); });
        ol->on<O::requests::refresh>([this, out, output, window_of, unready](std::uint32_t node, std::uint32_t) {
            if (unready()) return;
            auto* o = out();
            std::vector<wm::WindowId> which;
            if (node == 0)
                for (const auto& [w, told] : o->nodes) which.push_back(w);
            else if (const auto w = window_of(node))
                which.push_back(*w);
            for (auto w : which) send_frame_raw(output, *o, w);
        });

        made.bind<1>(ol);
        auto& o = presenters_[output];
        o.head = next_head_;
        next_head_ = next_head_.next();
        o.name = std::string(name);
    });
    client.bind_resource<P, 1>(id, l, version);
}

void Host::drop_output(const Key& output) {
    const auto it = presenters_.find(output);
    if (it == presenters_.end()) return;
    const auto o = std::move(it->second);
    presenters_.erase(it);
    if (o.ready) emit(ev::HeadLeft{o.head});
}

void Host::handle(const fx::Scene& e) {
    scene_ = e.nodes;
    for (auto& [output, o] : presenters_)
        if (o.ready) send_scene(output, o);
}

void Host::send_scene(const Key& output, Output& o) {
    const Out r{output.first, output.second};
    bool changed = o.serial == 0;  // the first is sent even when empty
    std::int32_t order = 0;
    std::set<wm::WindowId> present;
    for (const auto& n : scene_) {
        present.insert(n.window);
        const auto known = o.nodes.find(n.window);
        const bool fresh = known == o.nodes.end();
        auto& told = o.nodes[n.window];
        const auto id = n.window.value;
        if (fresh) r.send<O::events::node>(id, 0u, id, O::kind::window);
        if (fresh || told.node.rect != n.rect || told.order != order)
            r.send<O::events::geometry>(id, n.rect.origin.x, n.rect.origin.y, n.rect.size.width, n.rect.size.height, order);
        if (fresh || told.node.border != n.border || told.node.focused != n.focused)
            r.send<O::events::border>(id, O::edges::top | O::edges::bottom | O::edges::left | O::edges::right,
                                      static_cast<std::uint32_t>(std::max(0, n.border)), n.focused ? kFocused : kUnfocused);
        if (fresh || told.node.shown != n.shown)
            r.send<O::events::visibility>(id, n.shown ? O::visibility::shown : O::visibility::hidden);
        changed = changed || fresh || told.node != n || told.order != order;
        told.node = n;
        told.order = order++;
    }
    for (auto it = o.nodes.begin(); it != o.nodes.end();) {
        if (present.contains(it->first)) {
            ++it;
            continue;
        }
        r.send<O::events::remove>(it->first.value);
        it = o.nodes.erase(it);
        changed = true;
    }
    if (changed) r.send<O::events::scene>(++o.serial);
}

void Host::send_frame_raw(const Key& output, Output& o, wm::WindowId window) {
    auto* s = surface(window);
    if (!s || !s->toplevel || !s->content) return;
    const auto content = s->toplevel->generation;
    // Whatever becomes of the frame, the application never waits on one
    // that will not be shown, and a copy holds nothing of its memory.
    const auto done = [&](bool shown) {
        emit(ev::HeadSaid{o.head, link::up::Released{window, content}});
        if (shown) emit(ev::HeadSaid{o.head, link::up::Shown{window, content}});
    };
    const auto b = buffers_.find({s->client, *s->content});
    const auto* buf = b == buffers_.end() ? nullptr : std::get_if<ShmBuffer>(&b->second);
    using F = wl::proto::wl_shm::format;
    if (!buf || (buf->format != F::argb8888 && buf->format != F::xrgb8888) || buf->width <= 0 || buf->height <= 0 ||
        buf->offset < 0 || buf->stride < buf->width * 4)
        return done(true);

    // The pixels, rows tight, in a file of their own. Read, not mapped: an
    // application that shrinks its pool meanwhile costs a short frame, not
    // a SIGBUS.
    const auto row = static_cast<std::size_t>(buf->width) * 4, size = row * static_cast<std::size_t>(buf->height);
    const wl::OwnedFd fd{::memfd_create("i4-frame", MFD_CLOEXEC | MFD_ALLOW_SEALING)};
    if (!fd || ::ftruncate(fd.get(), static_cast<off_t>(size)) != 0) return done(true);
    auto* px = static_cast<char*>(::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd.get(), 0));
    if (px == MAP_FAILED) return done(true);
    bool whole = true;
    for (std::int32_t y = 0; whole && y < buf->height; ++y) {
        const auto from = static_cast<off_t>(buf->offset) + static_cast<off_t>(y) * buf->stride;
        whole = ::pread(buf->pool->fd.get(), px + static_cast<std::size_t>(y) * row, row, from) == static_cast<ssize_t>(row);
    }
    ::munmap(px, size);
    if (!whole) return done(true);
    ::fcntl(fd.get(), F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL);

    // How far into this connection's own devices the application had been
    // sent when it drew.
    std::uint64_t input = 0;
    for (const auto& [device, d] : devices_)
        if (device.first == output.first)
            if (const auto in = s->toplevel->inputs.find(d.id); in != s->toplevel->inputs.end()) input = std::max(input, in->second);

    auto& told = o.nodes[window];
    const auto generation = ++told.generation;
    told.sent[generation] = content;
    while (told.sent.size() > kUnshown) told.sent.erase(told.sent.begin());
    auto flags = O::flags::exact | O::flags::alone;
    if (buf->format == F::argb8888) flags |= O::flags::alpha;
    Out{output.first, output.second}.send<O::events::frame>(
        window.value, generation, o.serial, static_cast<std::uint32_t>(input), buf->width, buf->height,
        static_cast<std::uint32_t>(120 * std::max(1, s->buffer_scale)), O::encoding::raw, flags, wl::BorrowedFd{fd.get()},
        static_cast<std::uint32_t>(size));
    done(false);
}

}  // namespace i4::server
