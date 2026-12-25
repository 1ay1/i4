// src/server/host.cpp — the fds: Wayland, the link listener, each head.
#include "host.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>

#include <fcntl.h>
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include "../remote/frames.hpp"
#include "i4/base/match.hpp"

extern char** environ;

namespace i4::server {

namespace {

constexpr std::uint64_t kListener = 1;
constexpr std::uint64_t kRemoteListener = 2;
constexpr std::uint64_t kUdp = 3;
constexpr std::uint64_t kPeersListener = 4;
constexpr std::uint64_t kPeersUdp = 5;
constexpr std::uint64_t kClock = 6;
constexpr std::uint64_t kHeadBase = 1u << 16;     // + head id
constexpr std::uint64_t kLaunchBase = 1u << 20;   // + launch id
constexpr std::uint64_t kWaylandBase = 1u << 24;  // + i4::wl's key
constexpr std::uint64_t kPeersBase = 1ull << 40;  // + i4::wl's key, on the peers' socket

}  // namespace

Host::Host(Options options, transport::Fd link_listener)
    : options_(std::move(options)), listener_(std::move(link_listener)), encoder_(!options_.remote.empty() || !options_.peers_remote.empty()) {
    if (auto k = Keymap::compile(options_.keyboard_layout))
        keymap_.emplace(std::move(*k));
    else
        std::fprintf(stderr, "i4d: %s (keyboards get no keymap)\n", k.error().c_str());
    // The GPU clients render on, named in dmabuf feedback from the first
    // client on, so EGL loads the right driver even before a head attaches.
    for (const char* node : {"/dev/dri/renderD128", "/dev/dri/renderD129"}) {
        struct stat st{};
        if (::stat(node, &st) == 0) {
            main_device_ = st.st_rdev;
            break;
        }
    }
    if (!options_.remote.empty()) {
        if (auto l = transport::Channel::listen(options_.remote))
            remote_listener_ = std::move(*l);
        else
            std::fprintf(stderr, "i4d: cannot listen on %s\n", options_.remote.c_str());
        if (auto u = transport::DatagramSocket::bind(options_.remote))
            udp_.emplace(std::move(*u));
        else
            std::fprintf(stderr, "i4d: no UDP on %s: frames go over TCP\n", options_.remote.c_str());
    }
    if (!options_.peers_remote.empty()) {
        // Never a path: a socket that passes descriptors is the peers' own.
        if (auto l = transport::Channel::is_tcp(options_.peers_remote) ? transport::Channel::listen(options_.peers_remote)
                                                                       : std::unexpected(transport::ChannelError::io))
            peers_listener_ = std::move(*l);
        else
            std::fprintf(stderr, "i4d: cannot listen on %s\n", options_.peers_remote.c_str());
        if (peers_listener_) {
            if (auto u = transport::DatagramSocket::bind(options_.peers_remote))
                peers_udp_.emplace(std::move(*u));
            else
                std::fprintf(stderr, "i4d: no UDP on %s: peers' frames go over TCP\n", options_.peers_remote.c_str());
        }
    }
    display_.on_client_created([this](srv::Client& c) { greet(display_, c, &Host::forget); });
    publish_globals();
    peers_.on_client_created([this](srv::Client& c) { greet(peers_, c, &Host::forget_peer); });
    publish_peer_globals();
}

Host::~Host() {
    peers_.destroy_clients();
    display_.destroy_clients();
}

void Host::start() {
    // Every fd the display opens (listen socket, each client) is one jaal
    // registration; dropping it unwatches. No loop of our own.
    display_.on_watch([this](srv::Display::Watch w) {
        if (auto r = watch_(w.fd, jaal::interest::read, kWaylandBase + w.key)) wayland_.emplace(w.key, std::move(*r));
    });
    display_.on_unwatch([this](std::uint64_t key) { wayland_.erase(key); });
    peers_.on_watch([this](srv::Display::Watch w) {
        if (auto r = watch_(w.fd, jaal::interest::read, kPeersBase + w.key)) peer_regs_.emplace(w.key, std::move(*r));
    });
    peers_.on_unwatch([this](std::uint64_t key) {
        peer_regs_.erase(key);
        peers_writing_.erase(key);
    });
    if (listener_)
        if (auto r = watch_(listener_.get(), jaal::interest::read, kListener)) listener_reg_.emplace(std::move(*r));
    if (remote_listener_)
        if (auto r = watch_(remote_listener_.get(), jaal::interest::read, kRemoteListener))
            remote_listener_reg_.emplace(std::move(*r));
    if (peers_listener_)
        if (auto r = watch_(peers_listener_.get(), jaal::interest::read, kPeersListener))
            peers_listener_reg_.emplace(std::move(*r));
    if (udp_)
        if (auto r = watch_(udp_->fd(), jaal::interest::read, kUdp)) udp_reg_.emplace(std::move(*r));
    if (peers_udp_)
        if (auto r = watch_(peers_udp_->fd(), jaal::interest::read, kPeersUdp)) peers_udp_reg_.emplace(std::move(*r));
    if (peers_listener_) {
        clock_ = transport::Fd{::timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK)};
        if (auto r = watch_(clock_.get(), jaal::interest::read, kClock)) clock_reg_.emplace(std::move(*r));
    }
    // The output is the first thing the session hears, like any other event.
    emit(ev::OutputReady{options_.output});
}

void Host::release() {
    heads_.clear();
    wayland_.clear();
    peer_regs_.clear();
    listener_reg_.reset();
    remote_listener_reg_.reset();
    peers_listener_reg_.reset();
    udp_reg_.reset();
    peers_udp_reg_.reset();
    clock_reg_.reset();
    // Launched apps outlive the session's loop (they are the user's), but
    // their exit watches do not.
    for (auto& [id, r] : launches_) r.exit.reset();
    emit_ = nullptr;
    watch_ = nullptr;
}

void Host::ready(const jaal::readiness& r) {
    if (r.token >= kWaylandBase) {
        auto what = srv::Ready::readable;
        if (r.hangup) what = what | srv::Ready::hangup;
        if (r.error) what = what | srv::Ready::error;
        if (r.token >= kPeersBase) {
            peers_.ready(r.token - kPeersBase, what);
            settle_peers();
        } else {
            display_.ready(r.token - kWaylandBase, what);
        }
    } else if (r.token >= kLaunchBase) {
        reap(LaunchId{static_cast<std::uint32_t>(r.token - kLaunchBase)});
    } else if (r.token >= kHeadBase) {
        const HeadId id{static_cast<std::uint32_t>(r.token - kHeadBase)};
        auto it = heads_.find(id);
        if (it == heads_.end()) return;
        if (r.writable && !it->second.channel.flush()) {
            drop_head(id);
            return;
        }
        if (r.readable || r.hangup || r.error) read_head(id);
    } else if (r.token >= kSyncBase) {
        // A client's acquire point signalled: that commit is ready to show.
        auto it = waits_.find(r.token);
        if (it == waits_.end()) return;
        auto* s = it->second.surface;
        const auto n = it->second.commit;
        waits_.erase(it);
        if (auto st = s->staged.find(n); st != s->staged.end()) st->second.wait = 0;
        acquired(*s, n);
    } else if (r.token == kListener) {
        accept_head(listener_, nullptr);
    } else if (r.token == kRemoteListener) {
        accept_head(remote_listener_, &options_.remote_key);
    } else if (r.token == kUdp) {
        read_udp();
    } else if (r.token == kPeersListener) {
        accept_peer();
    } else if (r.token == kPeersUdp) {
        read_peers_udp();
    } else if (r.token == kClock) {
        tick();
    }
}

void Host::flush() {
    display_.flush_clients();
    peers_.flush_clients();
    settle_peers();
    // Clients have now been sent everything applied so far.
    if (!holding_) {
        for (auto& [id, h] : heads_) h.input_flushed = h.next_input - 1;
        for (auto& [device, d] : devices_) d.flushed = d.serial.value_or(0);
    }
    std::vector<HeadId> ids;
    for (const auto& [id, h] : heads_) ids.push_back(id);
    for (auto id : ids) {
        // Everything this turn had for a head on this machine, in one go.
        // What fails or does not fit is found again when its fd says so.
        if (auto it = heads_.find(id); it != heads_.end() && !it->second.writing && it->second.channel.wants_write())
            (void)it->second.channel.flush();
        // A remote head that skipped frames while the network was backed
        // up gets each window's NEWEST frame once it has drained.
        if (auto it = heads_.find(id); it != heads_.end() && !it->second.behind.empty() &&
                                       it->second.channel.unsent() < kBacklog) {
            const auto behind = std::exchange(it->second.behind, {});
            for (auto w : behind)
                if (!share_remote(id, it->second, w)) break;  // gone, and `it` with it
        }
        rewatch(id);
    }
}

// -- heads ---------------------------------------------------------------------

void Host::accept_head(const transport::Fd& listener, const transport::Key* key) {
    auto ch = transport::Channel::accept(listener, key);
    if (!ch) return;
    const auto id = next_head_;
    next_head_ = next_head_.next();
    if (ch->remote() && !ch->secure() && key == nullptr)
        std::fprintf(stderr, "i4d: head %u connected over the network (unencrypted)\n", id.value);
    HeadConn h{std::move(*ch)};
    if (auto r = watch_(h.channel.fd(), jaal::interest::read, kHeadBase + id.value)) h.reg.emplace(std::move(*r));
    heads_.emplace(id, std::move(h));
    emit(ev::HeadJoined{id});
}

void Host::read_head(HeadId id) {
    auto it = heads_.find(id);
    if (it == heads_.end()) return;
    auto packets = it->second.channel.receive();
    if (!packets) {
        drop_head(id);
        return;
    }
    for (auto& p : *packets) {
        auto up = link::decode<link::Up>(p.bytes);
        if (!up) {
            std::fprintf(stderr, "i4d: head %u: %s; disconnecting it\n", id.value,
                         std::string(link::describe(up.error())).c_str());
            drop_head(id);
            return;
        }
        if (const auto* caps = std::get_if<link::up::Caps>(&*up)) {
            it->second.video = caps->video && it->second.channel.remote();
            it->second.video_hw = caps->video_hw;
            it->second.scale = std::clamp(caps->scale, 1, 4);
            if (caps->video && !caps->video_hw)
                std::fprintf(stderr, "i4d: head %u decodes video in software: big changes go as GPU-read tiles\n",
                             id.value);
            rescale();
        }
        if (std::holds_alternative<link::up::Hello>(*up) && it->second.channel.secure()) {
            std::fprintf(stderr, "i4d: head %u connected over the network (encrypted, key verified)\n", id.value);
            // Frames will go by datagram once it says hello on UDP too.
            if (auto k = it->second.channel.datagram_keys(); k && udp_)
                it->second.udp.emplace(k->first, k->second);
        }
        if (const auto* r = std::get_if<link::up::Refresh>(&*up)) {
            // A frame was lost beyond repair: the next of that window stands
            // alone (a new stream starts with a keyframe), and goes now.
            // Tiles too: the shadow already holds the lost frame, so a diff
            // against it would never resend what only that frame changed and
            // the head would keep stale pixels there. Forgetting it makes
            // the next tile frame a keyframe.
            auto& h = it->second;
            for (auto& [w, s] : h.streams)
                if (s && (!r->window || *r->window == w)) encoder_.refresh(*s);
            std::erase_if(h.shadow, [&](const auto& kv) { return !r->window || *r->window == kv.first; });
            ++h.refreshes;
            if (std::getenv("I4D_TRACE") != nullptr)
                std::fprintf(stderr, "i4d: head %u asked to refresh %s\n", id.value,
                             r->window ? "a window" : "every window");
            // By id: sending can end the head, and a frame shown can close a window.
            std::vector<wm::WindowId> stale;
            for (const auto& [w, key] : windows_)
                if (!r->window || *r->window == w) stale.push_back(w);
            for (auto w : stale)
                if (!share_remote(id, h, w)) return;
            continue;
        }
        if (auto* s = std::get_if<link::up::Sequenced>(&*up)) {
            sequenced(id, it->second, std::move(*s));
            if (!heads_.contains(id)) return;
            continue;
        }
        // Input that came bare (a head on this machine) is numbered here as
        // the head numbers it: by counting.
        if (std::visit([]<class T>(const T& x) { return requires { link::up::Sequenced{0, x}; }; }, *up))
            ++it->second.next_input;
        emit(ev::HeadSaid{id, std::move(*up)});
        if (!heads_.contains(id)) return;  // the program dropped it
    }
}

void Host::drop_head(HeadId id) {
    if (heads_.erase(id) != 0) {
        emit(ev::HeadLeft{id});
        rescale();
    }
}

/// Watch for writability exactly while packets are queued.
void Host::rewatch(HeadId id) {
    auto it = heads_.find(id);
    if (it == heads_.end() || !it->second.reg) return;
    const bool want = it->second.channel.wants_write();
    if (want == it->second.writing) return;
    if (it->second.reg->modify(want ? jaal::interest::read_write : jaal::interest::read)) it->second.writing = want;
}

void Host::handle(const fx::Send& e) {
    const auto bytes = link::encode(e.message);
    std::vector<HeadId> dead;
    for (auto id : e.to) {
        auto it = heads_.find(id);
        if (it == heads_.end()) continue;
        auto& ch = it->second.channel;
        if (!(ch.remote() ? ch.send(bytes) : ch.post(bytes, {}, nullptr))) dead.push_back(id);
    }
    for (auto id : dead) drop_head(id);
}

void Host::handle(const fx::Drop& e) {
    if (auto it = heads_.find(e.head); it != heads_.end()) {
        (void)it->second.channel.flush();  // let the refusal out first
        heads_.erase(it);
    }
}

void Host::handle(const fx::Share& e) {
    // A presenter's output takes it in an encoding of its own choosing
    // (host_presenter.cpp).
    for (auto& [output, o] : presenters_)
        if (o.ready && std::ranges::find(e.to, o.head) != e.to.end()) send_frame(output, o, e.window);

    auto* s = surface(e.window);
    if (!s || !s->toplevel || !s->content) return;
    auto b = buffers_.find({s->client, *s->content});
    if (b == buffers_.end()) return;

    // Zero copy either way: the client's own memory goes to the head (shm:
    // the pool; dmabuf: each plane), with where in it this frame is.
    // Nothing here maps or reads it, and it is finished (explicit sync's
    // acquire point has signalled before a buffer becomes content). The fds
    // are the buffer's own, lent to the queue by the copy of it kept there.
    const auto keep = std::make_shared<const AnyBuffer>(b->second);
    link::down::Content c{e.window, s->toplevel->generation, {}, link::down::ShmLayout{}};
    std::array<int, 4> fds{};  // a dmabuf has at most four planes
    std::size_t fd_count = 0;
    const bool ok = match(
        *keep,
        [&](const ShmBuffer& buf) {
            using F = wl::proto::wl_shm::format;
            if (buf.format != F::argb8888 && buf.format != F::xrgb8888) return false;
            c.size = {buf.width, buf.height};
            c.layout = link::down::ShmLayout{buf.offset, buf.stride, buf.format == F::argb8888};
            fds[fd_count++] = buf.pool->fd.get();
            return true;
        },
        [&](const DmabufBuffer& buf) {
            c.size = {buf.width, buf.height};
            link::down::DmabufLayout d{buf.id, buf.fourcc, buf.modifier, {}};
            if (buf.planes.size() > fds.size()) return false;
            for (const auto& p : buf.planes) {
                d.planes.push_back({p.offset, p.stride});
                fds[fd_count++] = p.fd->get();
            }
            c.layout = std::move(d);
            return true;
        });
    if (!ok) return;

    const auto bytes_for = [&](HeadId id) {
        if (auto in = s->toplevel->inputs.find(id); in != s->toplevel->inputs.end()) c.input = in->second;
        else c.input = 0;
        return link::encode(link::Down{c});
    };
    for (auto id : e.to) {
        auto it = heads_.find(id);
        if (it == heads_.end()) continue;
        if (it->second.channel.remote()) {
            (void)share_remote(id, it->second, e.window);  // `it` is not used again
            continue;
        }
        (void)it->second.channel.post(bytes_for(id), std::span{fds}.first(fd_count), keep);
    }
}

// -- heads across a network -------------------------------------------------------
//
// No fd reaches another machine, so here (and only here) i4d reads a frame:
// the client's finished buffer is mapped, diffed tile by tile against what
// this head already has, and the changed tiles go out compressed. Then the
// buffer is the client's again at once (the copy is ours), and its frame
// callback fires as soon as the bytes are on their way: the client draws at
// the rate the NETWORK takes frames. While the socket is backed up, frames
// are skipped, not queued, so a keystroke's frame never waits behind stale
// ones; the newest goes out when it drains (flush()).

namespace {

/// A mapping of `size` bytes of `fd`, unmapped on scope exit.
struct Mapped {
    void* p = MAP_FAILED;
    std::size_t size = 0;
    Mapped(int fd, std::size_t n) : p(::mmap(nullptr, n, PROT_READ, MAP_SHARED, fd, 0)), size(n) {}
    Mapped(const Mapped&) = delete;
    Mapped& operator=(const Mapped&) = delete;
    ~Mapped() {
        if (p != MAP_FAILED) ::munmap(p, size);
    }
    [[nodiscard]] std::span<const std::byte> bytes() const {
        return p == MAP_FAILED ? std::span<const std::byte>{} : std::span{static_cast<const std::byte*>(p), size};
    }
};

std::size_t file_size(int fd) {
    struct stat st{};
    return ::fstat(fd, &st) == 0 && st.st_size > 0 ? static_cast<std::size_t>(st.st_size) : 0;
}

}  // namespace

bool Host::send_frame(HeadConn& h, wm::WindowId window, const std::vector<std::byte>& bytes) {
    if (static const bool tr = std::getenv("I4D_TRACE") != nullptr; tr)
        std::fprintf(stderr, "i4d: t=%.3f sent window %u %zu bytes\n",
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(),
                     window.value, bytes.size());
    if (!h.udp || !h.udp_peer || !udp_) return static_cast<bool>(h.channel.send(bytes));
    // A datagram the kernel has no room for is a lost frame, not a dead
    // head: the head notices and asks for a refresh.
    static const double drop = [] {
        const char* d = std::getenv("I4_UDP_DROP");  // testing: drop this fraction of datagrams
        return d ? std::atof(d) : 0.0;
    }();
    for (const auto& f : remote::fragment(h.next_frame++, window.value, bytes)) {
        if (drop > 0 && static_cast<double>(::random() % 10000) < drop * 10000) continue;
        (void)udp_->send(h.udp->seal(f), &*h.udp_peer);
    }
    return true;
}

void Host::read_udp() {
    if (!udp_) return;
    for (auto& [d, from] : udp_->receive()) {
        const auto token = transport::DatagramSession::token_of(d);
        if (!token) continue;
        for (auto& [id, h] : heads_) {
            if (!h.udp || h.udp->token() != *token) continue;
            // Only an authenticated datagram tells us where the head is (a
            // forged one cannot redirect its frames).
            if (auto payload = h.udp->open(d)) {
                if (!h.udp_peer) {
                    std::fprintf(stderr, "i4d: head %u: frames by datagram (UDP, FEC)\n", id.value);
                    // From here on its frames stand alone until it has them.
                    h.streams.clear();
                }
                h.udp_peer = from;
                // Not a bare hello: numbered input, ahead of the link's copy.
                if (!payload->empty())
                    if (auto up = link::decode<link::Up>(*payload))
                        if (auto* s = std::get_if<link::up::Sequenced>(&*up)) sequenced(id, h, std::move(*s));
            }
            break;
        }
    }
}

void Host::sequenced(HeadId id, HeadConn& h, link::up::Sequenced s) {
    if (s.seq < h.next_input) return;  // the other path's copy already went in
    h.early.emplace(s.seq, std::move(s));
    // Apply every input now in order. A gap waits for the link's copy, which
    // is reliable and ordered, so it always comes.
    while (!h.early.empty() && h.early.begin()->first == h.next_input) {
        auto in = std::move(h.early.begin()->second.input);
        h.early.erase(h.early.begin());
        ++h.next_input;
        std::visit([&](auto&& x) { emit(ev::HeadSaid{id, link::Up{std::move(x)}}); }, std::move(in));
    }
    // A head that restarted its numbering (it never does mid-connection) or
    // a lost-forever gap must not hold input hostage: past 256 waiting, skip.
    if (h.early.size() > 256) {
        h.next_input = h.early.begin()->first;
        sequenced(id, h, std::move(h.early.begin()->second));
    }
}

bool Host::share_remote(HeadId id, HeadConn& h, wm::WindowId window) {
    auto* s = surface(window);
    if (!s || !s->toplevel || !s->content) return true;
    if (!h.udp_peer && h.channel.unsent() >= kBacklog) {
        h.behind.insert(window);
        return true;
    }
    auto b = buffers_.find({s->client, *s->content});
    if (b == buffers_.end()) return true;
    const auto gen = s->toplevel->generation;
    const auto commit = s->content_commit;
    // The rows to read: what the client damaged since the frame this head
    // holds (I4D_NO_DAMAGE=1 reads every row, for a client suspected of
    // changing more than it says).
    std::optional<std::vector<remote::Rect>> damage;
    if (static const bool whole = std::getenv("I4D_NO_DAMAGE") != nullptr; !whole)
        if (auto at = h.seen.find(window); at != h.seen.end()) damage = s->damage.since(at->second, s->content_commit);
    const auto damaged = damage ? std::optional<std::span<const remote::Rect>>{*damage} : std::nullopt;
    const auto t0 = std::chrono::steady_clock::now();
    std::optional<link::down::Encoded> enc;
    std::optional<link::down::Video> video;
    bool nothing_changed = false;
    bool shadowed = false;  // the CPU tile path made this frame: h.shadow is what the head holds
    link::down::Content c{window, gen, {}, link::down::ShmLayout{}};
    if (auto in = s->toplevel->inputs.find(id); in != s->toplevel->inputs.end()) c.input = in->second;
    match(
        b->second,
        [&](const ShmBuffer& buf) {
            using F = wl::proto::wl_shm::format;
            if (buf.format != F::argb8888 && buf.format != F::xrgb8888) return;
            const Mapped m{buf.pool->fd.get(), file_size(buf.pool->fd.get())};
            c.size = {buf.width, buf.height};
            shadowed = true;
            enc = remote::encode(h.shadow[window], {m.bytes(), buf.width, buf.height, buf.offset, buf.stride,
                                                    buf.format == F::argb8888, damaged});
        },
        [&](const DmabufBuffer& buf) {
            if (h.video && encoder_.available()) {
                // On the GPU, start to finish: no CPU ever reads the frame.
                DmabufFrame f{buf.id, buf.width, buf.height, buf.fourcc, buf.modifier, {}};
                for (const auto& p : buf.planes) f.planes.push_back({p.fd->get(), p.offset, p.stride});
                auto& stream = h.streams[window];
                if (!stream) stream = encoder_.stream();
                c.size = {buf.width, buf.height};
                // What changed since the last frame this head got: per-row
                // hashes on the GPU, compared here (clients often damage
                // everything), with a scroll found where rows only moved.
                const auto ch = encoder_.changes(*stream, f);
                const auto t_changes = std::chrono::steady_clock::now();
                // I4D_VERIFY=1: hash the whole frame as read off the GPU (B,G,R
                // of each pixel), to compare with what the head ends up holding
                // (I4_HEAD_VERIFY). Costs a full readback: debugging only.
                if (static const bool verify = std::getenv("I4D_VERIFY") != nullptr; verify) {
                    if (auto all = encoder_.read(f, {{0, 0, buf.width, buf.height}})) {
                        std::uint64_t hash = 1469598103934665603ull;
                        for (std::size_t i = 0; i + 3 < all->size(); i += 4)
                            for (std::size_t k = 0; k < 3; ++k) {
                                hash ^= std::to_integer<std::uint8_t>((*all)[i + k]);
                                hash *= 1099511628211ull;
                            }
                        std::fprintf(stderr, "i4d: verify window %u gen %llu %016llx\n", window.value,
                                     static_cast<unsigned long long>(gen), static_cast<unsigned long long>(hash));
                    }
                }
                if (static const bool tr = std::getenv("I4D_TRACE") != nullptr; tr) {
                    std::size_t n = 0;
                    if (ch) for (auto x : ch->tiles) n += x;
                    std::fprintf(stderr, "i4d: gpu diff %s %zu of %zu tiles%s\n", ch ? "ok" : "none", n,
                                 ch ? ch->tiles.size() : 0, ch && ch->scroll ? "  + scroll" : "");
                }
                if (ch) {
                    std::vector<std::array<std::int32_t, 4>> changed;
                    const int cols = (buf.width + 63) / 64;
                    for (std::size_t i = 0; i < ch->tiles.size(); ++i)
                        if (ch->tiles[i])
                            changed.push_back({static_cast<std::int32_t>(i % cols) * 64,
                                               static_cast<std::int32_t>(i / cols) * 64, 64, 64});
                    const auto r = remote::runs(buf.width, buf.height, changed);
                    if (r.tiles.empty() && !ch->scroll) {
                        nothing_changed = true;
                        return;
                    }
                    const auto total = static_cast<std::uint64_t>(buf.width) * static_cast<std::uint64_t>(buf.height);
                    // Lossless tiles (and a move) unless most of the window is
                    // new and the head decodes video in hardware: then NVENC.
                    // A software decoder (an M1 on 4:4:4) always gets tiles.
                    if (ch->fresh || r.area * 4 < total || !h.video_hw) {
                        constexpr std::uint32_t ar24 = 0x34325241, ab24 = 0x34324241;
                        if (r.tiles.empty()) {
                            enc = link::down::Encoded{};
                            enc->keyframe = false;
                            enc->alpha = buf.fourcc == ar24 || buf.fourcc == ab24;
                        } else if (auto px = encoder_.read(f, r.rects)) {
                            const auto t_read = std::chrono::steady_clock::now();
                            enc = remote::pack(r, *px, buf.fourcc == ar24 || buf.fourcc == ab24);
                            if (static const bool tr = std::getenv("I4D_TRACE") != nullptr; tr) {
                                auto ms = [](auto d) { return std::chrono::duration<double, std::milli>(d).count(); };
                                std::fprintf(stderr, "i4d: split changes %.3f  read %.3f  pack %.3f ms  (%zu rects)\n",
                                             ms(t_changes - t0), ms(t_read - t_changes),
                                             ms(std::chrono::steady_clock::now() - t_read), r.rects.size());
                            }
                        }
                        if (enc) {
                            enc->keyframe = ch->fresh;
                            if (ch->scroll)
                                enc->scroll = link::down::Move{ch->scroll->x, ch->scroll->y, ch->scroll->w,
                                                               ch->scroll->h, ch->scroll->dy};
                            if (!ch->fresh || !h.video_hw) return;
                            enc.reset();  // a first frame for a hardware decoder: video below
                        }
                    }
                }
                // Most of it changed: video, on NVENC.
                video = encoder_.encode(*stream, f, ch && ch->fresh);
                return;
            }
            // A LINEAR single-plane 8888 buffer reads straight from the CPU:
            // a remote head asks clients for exactly that, so they keep
            // rendering on the GPU. The read is bracketed by DMA_BUF_IOCTL_SYNC
            // (cache coherence; and it waits out an implicit-sync client's
            // rendering, which is already done for an explicit-sync one).
            constexpr std::uint32_t ar24 = 0x34325241, xr24 = 0x34325258;
            if (buf.modifier != 0 || buf.planes.size() != 1 || (buf.fourcc != ar24 && buf.fourcc != xr24)) return;
            const auto& p = buf.planes.front();
            const int fd = p.fd->get();
            const auto size = static_cast<std::size_t>(::lseek(fd, 0, SEEK_END));
            const Mapped m{fd, size};
            if (m.bytes().empty()) return;
            dma_buf_sync sync{DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
            (void)::ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
            c.size = {buf.width, buf.height};
            shadowed = true;
            enc = remote::encode(h.shadow[window], {m.bytes(), buf.width, buf.height, static_cast<std::int32_t>(p.offset),
                                                    static_cast<std::int32_t>(p.stride), buf.fourcc == ar24, damaged});
            sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
            (void)::ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
        });
    if (video) {
        if (static const bool trace = std::getenv("I4D_TRACE") != nullptr; trace)
            std::fprintf(stderr, "i4d: video encode %dx%d  %s %zu bytes  %.3f ms\n", c.size.width, c.size.height,
                         video->keyframe ? "key" : "delta", video->data.size(),
                         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        c.layout = std::move(*video);
        if (!send_frame(h, window, link::encode(link::Down{c}))) {
            drop_head(id);
            return false;
        }
        emit(ev::HeadSaid{id, link::up::Released{window, gen}});
        emit(ev::HeadSaid{id, link::up::Shown{window, gen}});
        return heads_.contains(id);
    }
    if (!enc) {
        // Could not be read or encoded (or the client damaged nothing): the
        // head keeps its last frame, but the client must never wait on a
        // frame that will not be shown.
        (void)nothing_changed;
        emit(ev::HeadSaid{id, link::up::Released{window, gen}});
        emit(ev::HeadSaid{id, link::up::Shown{window, gen}});
        return heads_.contains(id);
    }
    // The shadow is this commit now: damage counts from here.
    if (shadowed) h.seen[window] = commit;
    // I4D_VERIFY on the CPU tile path: the shadow is exactly what the head
    // should now hold (B,G,R per pixel; see I4_HEAD_VERIFY).
    if (static const bool verify = std::getenv("I4D_VERIFY") != nullptr; verify && shadowed)
        if (auto sh = h.shadow.find(window); sh != h.shadow.end() && !sh->second.pixels.empty()) {
            std::uint64_t hash = 1469598103934665603ull;
            const auto& px = sh->second.pixels;
            for (std::size_t i = 0; i + 3 < px.size(); i += 4)
                for (std::size_t k = 0; k < 3; ++k) {
                    hash ^= std::to_integer<std::uint8_t>(px[i + k]);
                    hash *= 1099511628211ull;
                }
            std::fprintf(stderr, "i4d: verify window %u gen %llu %016llx\n", window.value,
                         static_cast<unsigned long long>(gen), static_cast<unsigned long long>(hash));
        }
    if (static const bool trace = std::getenv("I4D_TRACE") != nullptr; trace)
        std::fprintf(stderr, "i4d: remote encode %dx%d  %zu tiles  %zu bytes  %.3f ms  (%s)\n", c.size.width,
                     c.size.height, enc->tiles.size(), enc->data.size(),
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(),
                     !shadowed ? "read off the GPU" : damage ? "damaged rows read" : "every row read");
    const bool nothing = enc->tiles.empty();
    if (!nothing) {
        c.layout = std::move(*enc);
        if (!send_frame(h, window, link::encode(link::Down{c}))) {
            drop_head(id);
            return false;
        }
    }
    // The pixels are ours now and on their way: the buffer goes back to the
    // client and its frame callback fires, without waiting a round trip.
    emit(ev::HeadSaid{id, link::up::Released{window, gen}});
    emit(ev::HeadSaid{id, link::up::Shown{window, gen}});
    return heads_.contains(id);
}

Event Host::handle(const fx::Spawn& e) {
    // `exec` is a shell command (as in i3), so it runs under sh -c; argv is
    // explicit, never re-parsed. The environment says THIS session is the
    // display, and nothing else is:
    //   * WAYLAND_DISPLAY is ours
    //   * DISPLAY is removed: i4 has no Xwayland yet, and a toolkit that fell
    //     back to X11 would open on whatever X server the parent knew about,
    //     on another screen, silently
    //   * XDG_SESSION_TYPE=wayland, so Chromium/Electron's ozone "auto"
    //     picks Wayland
    namespace pf = jaal::platform;
    pf::process_spec spec;
    spec.env_is_complete = true;
    for (char** env = environ; *env != nullptr; ++env) {
        const std::string_view kv = *env;
        const auto eq = kv.find('=');
        if (eq == std::string_view::npos) continue;
        const auto key = kv.substr(0, eq);
        if (key == "DISPLAY" || key == "WAYLAND_DISPLAY" || key == "WAYLAND_SOCKET" || key == "XDG_SESSION_TYPE")
            continue;
        spec.env.emplace_back(std::string(key), std::string(kv.substr(eq + 1)));
    }
    spec.env.emplace_back("WAYLAND_DISPLAY", options_.wayland_display);
    spec.env.emplace_back("XDG_SESSION_TYPE", "wayland");
    spec.stdin_from = pf::stream_to::null;
    spec.stdout_to = pf::stream_to::inherit;
    spec.stderr_to = pf::stream_to::inherit;

    const auto id = next_launch_;
    next_launch_ = next_launch_.next();
    // An app's own chatter (Chrome's sandbox notices, a terminal's parser
    // complaints) is the app's, not the session's: it goes to a log, one
    // per session, rather than into i4d's terminal.
    spec.argv = {"sh", "-c", "exec >>\"$I4_APP_LOG\" 2>&1; exec " + e.command};
    spec.env.emplace_back("I4_APP_LOG", options_.app_log);
    auto p = pf::native_process::spawn(spec);
    if (!p) {
        std::fprintf(stderr, "i4d: cannot run: %s\n", e.command.c_str());
        return ev::Launched{id, e.command, false};
    }
    Running r{std::move(*p), std::nullopt};
    // Its exit is one more readiness on the same reactor, reaped there:
    // nothing is left a zombie, and the session hears how it ended.
    if (auto reg = watch_(r.process.exit_handle().get(), jaal::interest::read, kLaunchBase + id.value))
        r.exit.emplace(std::move(*reg));
    launches_.emplace(id, std::move(r));
    return ev::Launched{id, e.command, true};
}

void Host::reap(LaunchId id) {
    auto it = launches_.find(id);
    if (it == launches_.end()) return;
    auto status = it->second.process.reap();
    if (!status) return;  // not ended yet (a spurious wake): keep watching
    launches_.erase(it);
    emit(ev::Exited{id, status->how == jaal::platform::exit_status::kind::signalled, status->code});
}

}  // namespace i4::server
