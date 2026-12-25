// src/server/host_presenter.cpp — i4_presenter_v1 on the peers' socket.
//
// A presenter owns a screen (protocols/i4/i4-presenter-v1.xml). Its output is
// sent a display list (a node per window, where the window manager put it)
// and each node's frames; it says when a frame was seen. To the session it
// is a head that said Hello.
//
// A frame goes in the first of the encodings the output named that it can
// travel in:
//   buffer  the application's own memory, in place: a wl_shm pool, or a GPU
//           buffer in a layout the output said it samples (`format`)
//   tiles   what changed since the output's last frame, lossless
//   hevc    a GPU buffer as lossless 4:4:4 video, encoded where it is
//   raw     every pixel, a copy (one zstd frame of it, across a network)
// with the application's damage since the output's last frame before it.
//
// A GPU buffer that does not go in place is read by the GPU encoder
// (encoder.hpp), which a session has when a peer or head may come over a
// network. An output that named both tiles and hevc is sent whichever suits
// the frame: video for one that is mostly new, if its decoder is hardware,
// and tiles for the rest. Video has no alpha, so it is only for windows that
// are opaque.
//
// Across a network memory is not shared, so `buffer` is never chosen; and an
// output whose link is full is sent nothing until there is room, then each
// window's newest frame.
//
// Not yet as the XML says:
//   * the one video produced is hevc, 8-bit 4:4:4 (an output that names
//     another is sent the next it named)
//   * without the encoder (no network, or no NVENC) a GPU buffer is read by
//     nobody here: one that cannot go in place is not shown
//   * the session has one output, whose size is the last mode any presenter
//     gave; every presenter shows all of it. Applications render at the
//     largest scale any of them gave, to the nearest whole one
//   * a way to take frames can be added by a later ready, never taken back
//   * the server keeps no frame clock: an application's frame callback
//     fires on `shown`, as with a head today, and the times are not used
//   * nodes are windows' main surfaces and popups only (no subsurface, layer or
//     decoration nodes: title bars are not drawn), `source` and `settled`
//     are never sent, and a border's colours are i3's defaults
//   * resume is not honoured: token is sent, and never accepted
//   * refresh ignores `have`: the node's frame is sent again, standing alone
//   * a frame's serial is the arrangement in force when it is sent, not the
//     one the application drew it for
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <utility>

#include <i4/wl/proto/i4_presenter_v1.hpp>

#include "../transport/carrier.hpp"
#include "host.hpp"
#include "i4/base/match.hpp"

namespace i4::server {

namespace {

using P = wl::proto::i4_presenter_v1;
using O = wl::proto::i4_output_v1;
using B = wl::proto::i4_buffer_v1;
using Out = srv::Resource<O, 1>;
using Shm = wl::proto::wl_shm::format;

/// Frames a presenter may leave unacknowledged before the oldest is forgotten.
constexpr std::size_t kUnshown = 64;
using Clock = std::chrono::steady_clock;
/// The DRM layouts whose fourth byte is alpha.
constexpr std::uint32_t kAr24 = 0x34325241, kAb24 = 0x34324241;
/// A window smaller than this, either way, is not worth a video encoder
/// (NVENC refuses the smallest): its tiles are few.
constexpr std::int32_t kFilmed = 256;

constexpr std::uint32_t code(O::encoding e) { return static_cast<std::uint32_t>(e); }

/// Pixels this server can read: 32 bits each, inside rows that hold them.
bool readable(const ShmBuffer& b) {
    return (b.format == Shm::argb8888 || b.format == Shm::xrgb8888) && b.width > 0 && b.height > 0 && b.offset >= 0 &&
           b.stride >= b.width * 4;
}

/// Rows y0..y1 of `b`, to where they are from its first pixel in `to` (a
/// copy of the buffer in its own stride). Read, not mapped: an application
/// that shrinks its pool meanwhile costs a frame, not a SIGBUS.
bool read_rows(const ShmBuffer& b, std::byte* to, std::int32_t y0, std::int32_t y1) {
    if (y0 >= y1) return true;
    const auto at = static_cast<std::size_t>(y0) * static_cast<std::size_t>(b.stride);
    auto left = static_cast<std::size_t>(y1 - y0 - 1) * static_cast<std::size_t>(b.stride) + static_cast<std::size_t>(b.width) * 4;
    auto* p = to + at;
    auto from = static_cast<off_t>(b.offset) + static_cast<off_t>(at);
    while (left > 0) {
        const auto n = ::pread(b.pool->fd.get(), p, left, from);
        if (n <= 0) return false;
        p += n, from += n, left -= static_cast<std::size_t>(n);
    }
    return true;
}

/// A file of `size` bytes that `fill` wrote, never to change again. Not a
/// file at all if it could not be made, or `fill` said no.
template <class F>
wl::OwnedFd file_of(std::size_t size, F fill) {
    wl::OwnedFd fd{::memfd_create("i4-frame", MFD_CLOEXEC | MFD_ALLOW_SEALING)};
    if (!fd || size == 0 || ::ftruncate(fd.get(), static_cast<off_t>(size)) != 0) return {};
    auto* px = static_cast<std::byte*>(::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd.get(), 0));
    if (px == MAP_FAILED) return {};
    const bool ok = fill(px);
    ::munmap(px, size);
    if (!ok) return {};
    ::fcntl(fd.get(), F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL);
    return fd;
}

/// A file of just these bytes.
wl::OwnedFd file_with(std::span<const std::byte> bytes) {
    return file_of(bytes.size(), [&](std::byte* px) {
        std::memcpy(px, bytes.data(), bytes.size());
        return true;
    });
}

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
            [out, &client](O::encoding e, O::chroma chroma, std::uint32_t depth, std::uint32_t w, std::uint32_t h, std::uint32_t hardware) {
                if (e == O::encoding::buffer && client.carried()) return;
                auto* o = out();
                if (!o) return;
                if (std::ranges::find(o->encodings, code(e)) == o->encodings.end()) o->encodings.push_back(code(e));
                if (e == O::encoding::hevc && chroma == O::chroma::yuv444 && depth >= 8) o->hevc = Output::Hevc{w, h, hardware != 0};
            });
        ol->on<O::requests::format>([out](std::uint32_t fourcc, std::uint32_t hi, std::uint32_t lo) {
            if (auto* o = out()) o->formats.push_back({fourcc, (std::uint64_t{hi} << 32) | lo});
        });
        ol->on<O::requests::ready>([this, out, output] {
            auto* o = out();
            if (!o) return;
            const Out r{output.first, output.second};
            const auto takes = [o](O::encoding e) { return std::ranges::find(o->encodings, code(e)) != o->encodings.end(); };
            if (!takes(O::encoding::raw)) return r.post_error(O::error::no_raw, "every presenter takes the raw encoding");
            // It is a head: the session sends it every window's frame, and
            // offers applications the GPU layouts it samples in place.
            const auto head = o->head;
            const Size<space::Desktop> size{o->width, o->height};
            const bool resized = size != std::exchange(o->applied, size);
            link::up::Caps caps{};
            // One that does not take them in place is sent what the encoder
            // reads off the GPU: applications may use what that can import.
            if (takes(O::encoding::buffer)) caps.formats = o->formats;
            else caps.video = encoder_.available();
            o->pace.refresh(o->period());
            if (!std::exchange(o->ready, true)) {
                o->id = next_output_++;
                r.send<O::events::id>(o->id);
                std::array<std::byte, 16> token{};
                (void)::getrandom(token.data(), token.size(), 0);
                r.send<O::events::token>(std::span<const std::byte>{token});
                send_scene(output, *o);
                emit(ev::HeadJoined{head, peer_of(*output.first)});
                emit(ev::HeadSaid{head, link::up::Hello{link::protocol}});
            }
            rescale();
            if (resized) emit(ev::Resized{size});
            emit(ev::HeadSaid{head, std::move(caps)});
        });
        ol->on<O::requests::shown>([this, out, output, window_of, unready](std::uint32_t node, std::uint32_t generation, std::uint32_t,
                                                                          std::uint32_t, std::uint32_t, std::uint32_t) {
            if (unready()) return;
            out()->pace.shown(node, generation, Clock::now());
            const auto w = window_of(node);
            if (!w) return;
            auto* o = out();
            auto& sent = o->nodes[*w].sent;
            const auto it = sent.find(generation);
            if (it == sent.end()) return;
            const auto content = it->second;
            sent.erase(sent.begin(), std::next(it));
            // (Across a network the clock has said so: tick.)
            if (!output.first->carried()) emit(ev::HeadSaid{o->head, link::up::Shown{*w, content}});
        });
        // Frames sent in place: the application's memory is its own again.
        // (A copy went back to it when it was sent.)
        ol->on<O::requests::released>([this, out, window_of, unready](std::uint32_t node, std::uint32_t generation) {
            if (unready()) return;
            const auto w = window_of(node);
            if (!w) return;
            auto* o = out();
            auto& told = o->nodes[*w];
            told.held.erase(told.held.begin(), told.held.upper_bound(generation));
            free_frames(*o, *w, told);
        });
        ol->on<O::requests::refresh>([this, out, output, window_of, unready](std::uint32_t node, std::uint32_t) {
            if (unready()) return;
            auto* o = out();
            std::vector<wm::WindowId> which;
            if (node == 0)
                for (const auto& [w, told] : o->nodes) which.push_back(w);
            else if (const auto w = window_of(node))
                which.push_back(*w);
            for (auto w : which) {
                // Whatever it had of the node, it has not now.
                o->nodes[w].seen.reset();
                o->nodes[w].base = Output::Told::Base::none;
                o->nodes[w].sure = true;
                o->pace.lost(w.value, Clock::now());
                send_frame(output, *o, w);
            }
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
    if (!o.ready) return;
    rescale();
    emit(ev::HeadLeft{o.head});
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
        auto& told = o.nodes[n.window];
        const bool fresh = !told.announced;
        const auto id = n.window.value;
        if (fresh) {
            // The window a popup is part of: up its line of popups.
            auto window = n.window;
            for (auto up = n.parent; up;) {
                window = *up;
                const auto it = std::ranges::find(scene_, window, &fx::Node::window);
                up = it == scene_.end() ? std::nullopt : it->parent;
            }
            r.send<O::events::node>(id, n.parent ? n.parent->value : 0u, window.value, n.parent ? O::kind::popup : O::kind::window);
        }
        if (fresh || told.node.rect != n.rect || told.order != order)
            r.send<O::events::geometry>(id, n.rect.origin.x, n.rect.origin.y, n.rect.size.width, n.rect.size.height, order);
        if (fresh || told.node.border != n.border)
            r.send<O::events::border>(id, static_cast<O::edges>(n.border.edges),
                                      static_cast<std::uint32_t>(std::max(0, n.border.width)), n.border.argb);
        if (fresh || told.node.shown != n.shown)
            r.send<O::events::visibility>(id, n.shown ? O::visibility::shown : O::visibility::hidden);
        changed = changed || fresh || told.node != n || told.order != order;
        told.node = n;
        told.order = order++;
        told.announced = true;
    }
    for (auto it = o.nodes.begin(); it != o.nodes.end();) {
        if (present.contains(it->first)) {
            ++it;
            continue;
        }
        if (it->second.announced) {
            r.send<O::events::remove>(it->first.value);
            changed = true;
        }
        it = o.nodes.erase(it);
    }
    if (changed) r.send<O::events::scene>(++o.serial);
}

void Host::free_frames(Output& o, wm::WindowId window, Output::Told& told) {
    // Every content older than the oldest it still reads in place.
    const auto oldest = told.held.empty() ? told.newest + 1 : told.held.begin()->second;
    const auto free = oldest == 0 ? 0 : oldest - 1;
    if (free <= told.freed) return;
    told.freed = free;
    emit(ev::HeadSaid{o.head, link::up::Released{window, free}});
}

id_t Host::describe(const Key& output, Output& o, const Key& buffer, const AnyBuffer& b) {
    if (const auto it = o.buffers.find(buffer); it != o.buffers.end()) return it->second;
    const auto* shm = std::get_if<ShmBuffer>(&b);
    const auto* gpu = std::get_if<DmabufBuffer>(&b);
    if (shm && !readable(*shm)) return 0;
    if (gpu && std::ranges::find(o.formats, link::up::Format{gpu->fourcc, gpu->modifier}) == o.formats.end()) return 0;

    const id_t id = Out{output.first, output.second}.send<O::events::buffer>();
    auto l = std::make_shared<srv::RequestListener<B>>();
    // Forgotten by the presenter: described again if it is used again.
    l->on<B::requests::destroy>([this, output, id] {
        if (const auto it = presenters_.find(output); it != presenters_.end())
            std::erase_if(it->second.buffers, [id](const auto& kv) { return kv.second == id; });
    });
    const auto r = srv::NewObject<B>{output.first, id, output.second}.bind<1>(l);
    if (shm) {
        r.send<B::events::shm>(wl::BorrowedFd{shm->pool->fd.get()}, shm->offset, shm->width, shm->height, shm->stride,
                               shm->format == Shm::argb8888 ? B::shm_format::argb8888 : B::shm_format::xrgb8888);
    } else {
        r.send<B::events::dmabuf>(gpu->width, gpu->height, gpu->fourcc, static_cast<std::uint32_t>(gpu->modifier >> 32),
                                  static_cast<std::uint32_t>(gpu->modifier));
        for (std::uint32_t i = 0; i < gpu->planes.size(); ++i)
            r.send<B::events::plane>(wl::BorrowedFd{gpu->planes[i].fd->get()}, i, gpu->planes[i].offset, gpu->planes[i].stride);
    }
    r.send<B::events::done>();
    o.buffers[buffer] = id;
    return id;
}

void Host::buffer_gone(const Key& buffer) {
    bool told = false;
    for (auto& [output, o] : presenters_)
        if (const auto it = o.buffers.find(buffer); it != o.buffers.end()) {
            srv::Resource<B, 1>{output.first, it->second}.send<B::events::gone>();
            o.buffers.erase(it);
            told = true;
        }
    // Nothing else may come of the request that destroyed it: the peers'
    // side is not otherwise written to until something does.
    if (told) {
        peers_.flush_clients();
        settle_peers();
    }
}

void Host::accept_peer() {
    auto ch = transport::Channel::accept(peers_listener_, &options_.remote_key);
    if (!ch) return;
    auto carrier = std::make_unique<transport::NetworkCarrier>(std::move(*ch), peers_udp_ ? &*peers_udp_ : nullptr);
    auto* c = carrier.get();
    carriers_[peers_.create_client(std::move(carrier))] = c;
}

void Host::read_peers_udp() {
    std::set<std::uint64_t> spoken;
    for (const auto& [d, from] : peers_udp_->receive())
        for (const auto& [client, carrier] : carriers_)
            if (carrier->heard(d, from)) {
                spoken.insert(client->key());
                break;
            }
    // By key: what one says may end another.
    for (const auto key : spoken) peers_.ready(key, srv::Ready::readable);
    settle_peers();
}

void Host::settle_peers() {
    bool sent = false;
    for (auto& [output, o] : presenters_) {
        if (o.behind.empty() || output.first->wants_write()) continue;
        if (output.first->carried() && !o.pace.open(Clock::now())) continue;
        for (auto w : std::exchange(o.behind, {})) send_frame(output, o, w);
        sent = true;
    }
    if (sent) peers_.flush_clients();
    set_clock();
    for (const auto& c : peers_.clients()) {
        const bool want = c->wants_write();
        if (want == peers_writing_.contains(c->key())) continue;
        const auto r = peer_regs_.find(c->key());
        if (r == peer_regs_.end() || !r->second.modify(want ? jaal::interest::read_write : jaal::interest::read)) continue;
        if (want) peers_writing_.insert(c->key());
        else peers_writing_.erase(c->key());
    }
}

// Across a network an application does not wait for `shown`: that would be a
// frame a round trip. It is let draw again a refresh of the output after it
// last was, or at once if that has passed; and not before its frame was sent,
// so what the path will not carry (Pace) is not drawn.
void Host::tick() {
    std::uint64_t ticks = 0;
    (void)!::read(clock_.get(), &ticks, sizeof ticks);
    clock_at_.reset();
    const auto now = Clock::now();
    for (auto& [output, o] : presenters_)
        for (auto& [window, told] : o.nodes) {
            if (!told.tick || told.tick->at > now) continue;
            const auto due = *std::exchange(told.tick, std::nullopt);
            // On time, whatever the timer was; but never two at once.
            told.ticked = std::max(due.at, now - o.period());
            emit(ev::HeadSaid{o.head, link::up::Shown{window, due.content}});
        }
    settle_peers();
}

void Host::set_clock() {
    if (!clock_reg_) return;
    std::optional<Clock::time_point> at;
    const auto sooner = [&at](Clock::time_point t) { at = std::min(at.value_or(t), t); };
    for (const auto& [output, o] : presenters_) {
        if (!output.first->carried()) continue;
        for (const auto& [window, told] : o.nodes)
            if (told.tick) sooner(told.tick->at);
        if (!o.behind.empty())
            if (const auto t = o.pace.reopens()) sooner(*t);
    }
    if (at == clock_at_) return;
    clock_at_ = at;
    itimerspec when{};
    if (at) {
        const auto ns = std::max<std::int64_t>(1, std::chrono::nanoseconds{*at - Clock::now()}.count());
        when.it_value = {static_cast<time_t>(ns / 1'000'000'000), static_cast<long>(ns % 1'000'000'000)};
    }
    (void)::timerfd_settime(clock_.get(), 0, &when, nullptr);
}

void Host::send_frame(const Key& output, Output& o, wm::WindowId window) {
    auto* s = surface(window);
    if (!s || !s->toplevel || !s->content) return;
    const auto content = s->toplevel->generation;
    auto& told = o.nodes[window];
    using Base = Output::Told::Base;
    const bool far = output.first->carried();
    if (output.first->wants_write() || (far && !o.pace.open(Clock::now()))) {
        // Still sending an older frame, or the path has its fill. This one is
        // skipped, not queued, and the application's memory is held for
        // nothing older than it.
        if (std::ranges::find(o.behind, window) == o.behind.end()) o.behind.push_back(window);
        if (content > 0) told.newest = std::max(told.newest, content - 1);
        free_frames(o, window, told);
        return;
    }
    const Key buffer{s->client, *s->content};
    const auto b = buffers_.find(buffer);
    const auto* shm = b == buffers_.end() ? nullptr : std::get_if<ShmBuffer>(&b->second);
    const auto* gpu = b == buffers_.end() ? nullptr : std::get_if<DmabufBuffer>(&b->second);
    if (shm && !readable(*shm)) shm = nullptr;
    const std::int32_t width = shm ? shm->width : gpu ? gpu->width : 0, height = shm ? shm->height : gpu ? gpu->height : 0;

    // What the application changed since the frame this output has of the
    // node. Not known: all of it.
    std::optional<std::vector<remote::Rect>> damage;
    if (told.seen) damage = s->damage.since(*told.seen, s->content_commit);

    struct Carried {
        O::encoding encoding;
        O::flags flags;
        wl::OwnedFd bytes;
        std::uint32_t size = 0;
        id_t buffer = 0;
    };
    const auto in_place = [&]() -> std::optional<Carried> {
        const id_t id = describe(output, o, buffer, b->second);
        if (id == 0) return std::nullopt;
        auto flags = O::flags::exact | O::flags::alone;
        if (shm ? shm->format == Shm::argb8888 : gpu->fourcc == kAr24 || gpu->fourcc == kAb24) flags |= O::flags::alpha;
        return Carried{O::encoding::buffer, flags, {}, 0, id};
    };
    const auto as_tiles = [&]() -> std::optional<Carried> {
        const auto bytes = static_cast<std::size_t>(shm->stride) * static_cast<std::size_t>(shm->height - 1) +
                           static_cast<std::size_t>(shm->width) * 4;
        // Its last frame went another way, or was lost: this one stands alone.
        if (told.base != Base::shadow) told.shadow = {};
        // Only the damaged rows are read, when everything else is known to
        // be what was read before.
        const bool rows = told.base == Base::shadow && damage && told.read.size() == bytes && told.shadow.width == shm->width &&
                          told.shadow.height == shm->height;
        bool ok = true;
        if (!rows) {
            told.read.resize(bytes);
            ok = read_rows(*shm, told.read.data(), 0, shm->height);
        } else {
            for (const auto& r : *damage) {
                const auto y0 = std::clamp<std::int64_t>(r[1], 0, shm->height);
                const auto y1 = std::clamp<std::int64_t>(std::int64_t{r[1]} + r[3], 0, shm->height);
                ok = ok && read_rows(*shm, told.read.data(), static_cast<std::int32_t>(y0), static_cast<std::int32_t>(y1));
            }
        }
        std::optional<link::down::Encoded> enc;
        if (ok)
            enc = remote::encode(told.shadow, {told.read, shm->width, shm->height, 0, shm->stride, shm->format == Shm::argb8888,
                                               rows ? std::optional<std::span<const remote::Rect>>{*damage} : std::nullopt});
        const auto packed = enc ? remote::to_bytes(*enc) : std::vector<std::byte>{};
        auto fd = file_with(packed);
        if (!fd) {
            told.base = Base::none;  // the shadow is not what the presenter holds
            return std::nullopt;
        }
        auto flags = O::flags::exact;
        if (enc->keyframe) flags |= O::flags::alone;
        if (enc->alpha) flags |= O::flags::alpha;
        return Carried{O::encoding::tiles, flags, std::move(fd), static_cast<std::uint32_t>(packed.size()), 0};
    };

    // A GPU buffer, read where it is: the encoder finds what differs from
    // the last frame it read for this output, which is what the presenter
    // holds if that one was sent. Asked once a frame.
    struct Look {
        DmabufFrame frame;
        Encoder::Changes changes;
    };
    std::optional<std::optional<Look>> looked;
    const bool gpu_alpha = gpu && (gpu->fourcc == kAr24 || gpu->fourcc == kAb24) && !s->covered(width, height);
    const auto look = [&]() -> const Look* {
        if (!looked) {
            looked.emplace();
            if (encoder_.available()) {
                Look l{{gpu->id, width, height, gpu->fourcc, gpu->modifier, {}}, {}};
                for (const auto& p : gpu->planes) l.frame.planes.push_back({p.fd->get(), p.offset, p.stride});
                if (!told.stream) told.stream = encoder_.stream();
                else if (told.base != Base::stream || told.alpha != gpu_alpha) encoder_.refresh(*told.stream);
                if (auto ch = encoder_.changes(*told.stream, l.frame)) {
                    l.changes = std::move(*ch);
                    *looked = std::move(l);
                }
            }
        }
        return *looked ? &**looked : nullptr;
    };
    const auto as_gpu = [&]() -> std::optional<Carried> {
        const auto* l = look();
        if (!l) return std::nullopt;
        const auto& ch = l->changes;
        std::vector<remote::Rect> changed;
        const auto cols = static_cast<std::size_t>((width + 63) / 64);
        for (std::size_t i = 0; i < ch.tiles.size(); ++i)
            if (ch.tiles[i]) changed.push_back({static_cast<std::int32_t>(i % cols) * 64, static_cast<std::int32_t>(i / cols) * 64, 64, 64});
        const auto runs = remote::runs(width, height, changed);

        const auto tiles = [&]() -> std::optional<Carried> {
            std::optional<link::down::Encoded> enc;
            if (runs.tiles.empty()) enc.emplace();
            else if (const auto px = encoder_.read(l->frame, runs.rects)) enc = remote::pack(runs, *px, gpu_alpha);
            if (!enc) return std::nullopt;
            enc->alpha = gpu_alpha;
            enc->keyframe = ch.fresh;
            if (ch.scroll) enc->scroll = link::down::Move{ch.scroll->x, ch.scroll->y, ch.scroll->w, ch.scroll->h, ch.scroll->dy};
            const auto packed = remote::to_bytes(*enc);
            auto fd = file_with(packed);
            if (!fd) return std::nullopt;
            auto flags = O::flags::exact;
            if (ch.fresh) flags |= O::flags::alone;
            if (gpu_alpha) flags |= O::flags::alpha;
            return Carried{O::encoding::tiles, flags, std::move(fd), static_cast<std::uint32_t>(packed.size()), 0};
        };
        const auto video = [&]() -> std::optional<Carried> {
            const auto v = encoder_.encode(*told.stream, l->frame, false);
            if (!v) return std::nullopt;
            auto fd = file_with(std::as_bytes(std::span{v->data}));
            if (!fd) {
                encoder_.refresh(*told.stream);  // the next is not predicted from one never sent
                return std::nullopt;
            }
            auto flags = O::flags::exact;
            if (v->keyframe) flags |= O::flags::alone;
            return Carried{O::encoding::hevc, flags, std::move(fd), static_cast<std::uint32_t>(v->data.size()), 0};
        };
        const bool takes_tiles = std::ranges::find(o.encodings, code(O::encoding::tiles)) != o.encodings.end();
        const bool takes_video = o.hevc && !gpu_alpha && width >= kFilmed && height >= kFilmed &&
                                 static_cast<std::uint32_t>(width) <= o.hevc->max_width &&
                                 static_cast<std::uint32_t>(height) <= o.hevc->max_height;
        const bool mostly_new = ch.fresh || runs.area * 4 >= static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height);
        const bool video_first = !takes_tiles || (o.hevc && o.hevc->hardware && mostly_new);
        std::optional<Carried> made;
        if (takes_video && video_first) made = video();
        if (!made && takes_tiles) made = tiles();
        if (!made && takes_video && !video_first) made = video();
        return made;
    };

    const auto as_raw = [&]() -> std::optional<Carried> {
        const auto row = static_cast<std::size_t>(width) * 4, size = row * static_cast<std::size_t>(height);
        const auto read = [&](std::byte* px) {
            if (gpu) {
                const auto* l = look();
                const auto all = l ? encoder_.read(l->frame, {{0, 0, width, height}}) : std::nullopt;
                if (!all || all->size() != size) return false;
                std::memcpy(px, all->data(), size);
                return true;
            }
            bool whole = true;
            for (std::int32_t y = 0; whole && y < shm->height; ++y) {
                const auto from = static_cast<off_t>(shm->offset) + static_cast<off_t>(y) * shm->stride;
                whole = ::pread(shm->pool->fd.get(), px + static_cast<std::size_t>(y) * row, row, from) == static_cast<ssize_t>(row);
            }
            return whole;
        };
        auto flags = O::flags::exact | O::flags::alone;
        if (gpu ? gpu_alpha : shm->format == Shm::argb8888) flags |= O::flags::alpha;
        if (output.first->carried()) {
            std::vector<std::byte> px(size);
            const auto packed = read(px.data()) ? remote::squeeze(px) : std::nullopt;
            if (!packed) return std::nullopt;
            auto fd = file_with(std::as_bytes(std::span{*packed}));
            if (!fd) return std::nullopt;
            return Carried{O::encoding::raw, flags | O::flags::zstd, std::move(fd), static_cast<std::uint32_t>(packed->size()), 0};
        }
        auto fd = file_of(size, read);
        if (!fd) return std::nullopt;
        return Carried{O::encoding::raw, flags, std::move(fd), static_cast<std::uint32_t>(size), 0};
    };

    std::optional<Carried> c;
    for (std::size_t i = 0; !c && i < o.encodings.size(); ++i) {
        const auto e = static_cast<O::encoding>(o.encodings[i]);
        if (e == O::encoding::buffer && (shm || gpu)) c = in_place();
        else if ((e == O::encoding::tiles || e == O::encoding::hevc) && gpu) c = as_gpu();
        else if (e == O::encoding::tiles && shm) c = as_tiles();
        else if (e == O::encoding::raw && (shm || gpu)) c = as_raw();
    }
    told.newest = std::max(told.newest, content);
    if (!c) {
        // It travels in nothing this output takes. The application never
        // waits on a frame that will not be shown.
        told.seen.reset();
        told.base = Base::none;
        free_frames(o, window, told);
        emit(ev::HeadSaid{o.head, link::up::Shown{window, content}});
        return;
    }

    // How far into this connection's own devices the application had been
    // sent when it drew.
    std::uint64_t input = 0;
    for (const auto& [device, d] : devices_)
        if (device.first == output.first)
            if (const auto in = s->toplevel->inputs.find(d.id); in != s->toplevel->inputs.end()) input = std::max(input, in->second);

    const Out r{output.first, output.second};
    const auto generation = ++told.generation;
    told.sent[generation] = content;
    while (told.sent.size() > kUnshown) told.sent.erase(told.sent.begin());
    output.first->together(output.second,
                           wl::FrameHint{window.value, any(c->flags & O::flags::alone), std::exchange(told.sure, false)});
    if (damage)
        for (const auto& d : *damage) {
            const auto x0 = std::clamp<std::int64_t>(d[0], 0, width), x1 = std::clamp<std::int64_t>(std::int64_t{d[0]} + d[2], 0, width);
            const auto y0 = std::clamp<std::int64_t>(d[1], 0, height), y1 = std::clamp<std::int64_t>(std::int64_t{d[1]} + d[3], 0, height);
            if (x0 < x1 && y0 < y1)
                r.send<O::events::damage>(window.value, static_cast<std::int32_t>(x0), static_cast<std::int32_t>(y0),
                                          static_cast<std::int32_t>(x1 - x0), static_cast<std::int32_t>(y1 - y0));
        }
    const auto scale = static_cast<std::uint32_t>(120 * std::max(1, s->buffer_scale));
    if (c->encoding == O::encoding::buffer) {
        told.held[generation] = content;
        while (told.held.size() > kUnshown) told.held.erase(told.held.begin());
        r.send<O::events::frame_buffer>(window.value, generation, o.serial, static_cast<std::uint32_t>(input), scale, c->flags,
                                        wl::NonNull<B>::unchecked(wl::Ref<B>{c->buffer}));
    } else {
        r.send<O::events::frame>(window.value, generation, o.serial, static_cast<std::uint32_t>(input), width, height, scale,
                                 c->encoding, c->flags, wl::BorrowedFd{c->bytes.get()}, c->size);
    }
    told.seen = s->content_commit;
    told.base = looked && *looked ? Base::stream : c->encoding == O::encoding::tiles ? Base::shadow : Base::none;
    told.alpha = gpu_alpha;
    if (far) {
        const auto now = Clock::now();
        o.pace.sent(window.value, generation, c->size, now);
        if (const auto next = told.ticked + o.period(); next > now) {
            told.tick = {next, content};
        } else {
            told.ticked = now;
            told.tick.reset();
            emit(ev::HeadSaid{o.head, link::up::Shown{window, content}});
        }
    }
    // A copy holds nothing of the application's memory.
    free_frames(o, window, told);
}

}  // namespace i4::server
