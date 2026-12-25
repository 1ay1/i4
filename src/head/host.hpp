#pragma once
// src/head/host.hpp — i4-head's shell: mayag's window, plus the link.
//
// mayag's window_host is already a complete jaal host for a window (input,
// frame clock, drawing, image upload). This composes it with one more fd,
// the link to the session, rather than inventing a second loop: jaal sees
// one host, with one reactor, and each readiness goes to whichever part
// registered the token.
//
// Every hook jaal looks for is forwarded, so nothing mayag does is lost:
// attach / on_ready / present / release / wait_hint / owes_frame, the frame
// clock's start/stop_source, and every effect it handles. The link adds
// one effect of its own (do_say).

#include <mayag/mayag.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

#include <sys/mman.h>
#include <sys/stat.h>

#include "../transport/channel.hpp"
#include "../transport/datagram.hpp"
#include "../remote/frames.hpp"
#include "../remote/tiles.hpp"
#include "../remote/video.hpp"
#include "head.hpp"
#include "peer.hpp"
#include "pixels.hpp"

namespace i4::head {

template <class P, class W>
class Host {
public:
    using event_type = Events;
    using Window = mayag::window_host<P, W>;

    Host(W& window, mayag::AppConfig cfg, transport::Channel link)
        : window_(window, std::move(cfg)), link_(std::move(link)), native_(window) {}
    Host(W& window, mayag::AppConfig cfg, std::unique_ptr<Peer> peer)
        : window_(window, std::move(cfg)), peer_(std::move(peer)), native_(window) {}
    Host(const Host&) = delete;
    Host& operator=(const Host&) = delete;
    ~Host() {
        if (!trace_ || photon_.empty()) return;
        // Key down (kernel timestamp) to the first presented frame showing
        // a client's answer (wp_presentation): the whole path, including
        // the client's own time to draw.
        auto v = photon_;
        std::ranges::sort(v);
        auto at = [&](double q) { return v[std::min(v.size() - 1, static_cast<std::size_t>(q * static_cast<double>(v.size())))]; };
        std::fprintf(stderr, "i4-head: key->photon  n=%zu  p50 %.2f ms  p90 %.2f ms  p99 %.2f ms  min %.2f ms\n",
                     v.size(), at(0.5), at(0.9), at(0.99), v.front());
    }

    // -- the window's half, forwarded; the link's half, added ---------------

    template <class Cx>
    void attach(Cx& cx) {
        widen_ = [&cx](const mayag::window_events& e) -> std::size_t {
            // What mayag's window says that the head has no use for (a file
            // dropped, a key let go: the session hears keys raw) stops here.
            return std::visit(
                [&](const auto& x) -> std::size_t {
                    if constexpr (std::is_constructible_v<Events, decltype(x)>) return cx.emit(Events{x});
                    else return 0;
                },
                e);
        };
        stop_ = [&cx](int code) { cx.stop(code); };
        watch_ = [&cx](int fd, jaal::interest what, std::uint64_t token) { return cx.watch(fd, what, token); };
        emit_ = [&cx](Events e) { (void)cx.emit(e); };
        tap();
        window_.attach(narrow_);
        if (auto r = cx.watch(peer_ ? peer_->fd() : link_.fd(), jaal::interest::read, kLink)) reg_.emplace(std::move(*r));
        if (peer_) hear_peer();  // what it said while it was being bound
        if (udp_)
            if (auto r = cx.watch(udp_->fd(), jaal::interest::read, kUdp)) udp_reg_.emplace(std::move(*r));
        udp_hello();
    }

    /// Frames by datagram from a session across a network (the link must be
    /// secure: the datagrams' keys come from its handshake).
    void use_datagrams(transport::DatagramSocket s) {
        auto keys = link_.datagram_keys();
        if (!keys) return;
        udp_session_.emplace(keys->first, keys->second);
        udp_.emplace(std::move(s));
    }

    template <class Cx>
    void on_ready(Cx&, const jaal::readiness& r) {
        if (r.token == kUdp) {
            read_udp();
            flush_gpu_done();
            return;
        }
        if (r.token != kLink) {
            window_.on_ready(narrow_, r);
            return;
        }
        if (r.writable) peer_ ? peer_->flush() : void(link_.flush());
        if (!(r.readable || r.hangup || r.error)) return;
        if (peer_) return hear_peer();
        auto packets = link_.receive();
        if (!packets) return lost();
        for (auto& p : *packets) heard(p);
        flush_gpu_done();
    }

    void lost() {
        emit_(Lost{});
        reg_.reset();
    }

    void hear_peer() {
        auto said = peer_->receive();
        if (!said) return lost();
        for (auto& x : *said) {
            if (auto* p = std::get_if<Peer::Message>(&x)) {
                heard(Heard{std::move(p->message)}, p->fds ? std::span<const transport::Fd>{*p->fds} : std::span<const transport::Fd>{});
            } else if (auto* n = std::get_if<manager::News>(&x)) {
                emit_(std::move(*n));
            } else {
                emit_(std::move(std::get<Scene>(x)));
            }
        }
        flush_gpu_done();
    }

    /// Frames by datagram: fragments in, whole frames out (parity rebuilds
    /// most losses here); a frame lost beyond repair asks for a refresh.
    void read_udp() {
        if (!udp_) return;
        for (auto& [d, from] : udp_->receive()) {
            auto payload = udp_session_->open(d);
            if (!payload) continue;
            if (auto f = reassembly_.add(*payload)) {
                transport::Packet p{std::move(f->bytes), {}};
                heard(p);
            }
        }
        check_losses();
    }

    /// Frames given up on (beyond repair, or stalled past `quiet`) mark their
    /// windows broken and ask for them whole; a refresh nobody answered is
    /// asked again. Called after every read and every present.
    void check_losses() {
        auto lost = reassembly_.expire(1);
        // A frame that stops arriving mid-way is given up after `quiet`. Wi-Fi
        // stalls for tens of ms (power save, retries), so 3 ms declared big
        // keyframes lost while their fragments were still on the way, and
        // each refresh sent another big keyframe into the same stall.
        static const auto quiet_ms = [] {
            const char* q = std::getenv("I4_UDP_QUIET_MS");
            return std::chrono::milliseconds(q && *q ? std::atoi(q) : 25);
        }();
        auto quiet = reassembly_.expire_quiet(std::chrono::steady_clock::now(), quiet_ms);
        lost.windows.insert(lost.windows.end(), quiet.windows.begin(), quiet.windows.end());
        lost.unknown += quiet.unknown;
        // A lost frame may have been a video delta: every later delta of that
        // window references it, so they would decode to a smear (unchanged
        // blocks copy the wrong reference). Show none until a keyframe.
        for (auto w : lost.windows) broken_.insert(wm::WindowId{w});
        if (lost.unknown > 0)
            for (const auto& [w, d] : decoders_) broken_.insert(w);
        // A window still waiting on its keyframe (the keyframe itself may
        // have been lost) is asked again once its last ask is stale.
        for (const auto& w : broken_)
            if (std::ranges::find(lost.windows, w.value) == lost.windows.end()) lost.windows.push_back(w.value);
        ask_refresh(lost, false);
    }

    void refresh(wm::WindowId w) {
        remote::Reassembly::Lost lost;
        lost.windows.push_back(w.value);
        ask_refresh(lost);
    }

    /// Ask the session to resend windows whole. One ask per window stands
    /// until its keyframe arrives (or 250 ms pass): several loss reports in
    /// a burst would otherwise bring the same large keyframe several times,
    /// and on a lossy link each copy risks more losses.
    void ask_refresh(const remote::Reassembly::Lost& lost, bool report = true) {
        const auto now = std::chrono::steady_clock::now();
        constexpr auto again = std::chrono::milliseconds(250);
        auto due = [&](std::optional<std::chrono::steady_clock::time_point>& at) {
            if (at && now - *at < again) return false;
            at = now;
            return true;
        };
        std::size_t asked = 0;
        if (lost.unknown > 0) {
            if (due(asked_all_)) {
                (void)send_up(link::Up{link::up::Refresh{std::nullopt}});
                for (const auto& [w, d] : decoders_) asked_[w] = now;
                ++asked;
            }
        } else {
            for (auto w : lost.windows)
                if (due(asked_[wm::WindowId{w}])) {
                    (void)send_up(link::Up{link::up::Refresh{wm::WindowId{w}}});
                    ++asked;
                }
        }
        if (trace_ && (asked > 0 || (report && (lost.unknown > 0 || !lost.windows.empty()))))
            std::fprintf(stderr, "i4-head: frames lost beyond repair (%zu windows, %zu unknown): %s\n",
                         lost.windows.size(), lost.unknown, asked ? "refresh asked" : "refresh already pending");
    }

    /// Say hello on UDP (the session learns where frames go, and the NAT
    /// binding stays open), at once and then every 50 ms. The rate is for
    /// Wi-Fi: a client that sends nothing for a while dozes (power save,
    /// AWDL off-channel on a Mac), the access point buffers its frames, and
    /// it keeps only ~64: a keyframe of 700 datagrams lost all but 64, every
    /// time the Mac had been idle. Measured on an M1: bursts arrive whole
    /// with a datagram every 100 ms, 64 of 700 without. ~1 KB/s.
    static constexpr std::chrono::milliseconds kHello{50};
    void udp_hello() {
        if (!udp_) return;
        const auto now = std::chrono::steady_clock::now();
        if (last_hello_ && now - *last_hello_ < kHello) return;
        last_hello_ = now;
        (void)udp_->send(udp_session_->seal({}));
    }

    void heard(transport::Packet& p) {
        if (auto d = link::decode<link::Down>(p.bytes)) heard(Heard{std::move(*d)}, p.fds);
    }

    void heard(Heard h, std::span<const transport::Fd> fds) {
        {
            const auto* c = std::get_if<link::down::Content>(&h.message);
            // Datagrams may arrive late: an older frame of a window never
            // replaces a newer one. But a dropped delta's tiles are gone (the
            // session diffs against what it SENT), so ask for the window
            // whole again rather than keep its stale pixels.
            if (c) {
                auto& g = generation_[c->window];
                if (c->generation < g) {
                    // Dropped: if it was video, the decoder's chain is broken.
                    if (std::holds_alternative<link::down::Video>(c->layout)) broken_.insert(c->window);
                    refresh(c->window);
                    return;
                }
                g = c->generation;
            }
            if (c && std::holds_alternative<link::down::Video>(c->layout)) {
                // Across a network, encoded on the session's GPU: decoded here
                // by this platform's hardware decoder.
                const auto t0 = std::chrono::steady_clock::now();
                const auto& v = std::get<link::down::Video>(c->layout);
                // After a loss, a delta has no valid reference: skip it (the
                // refresh already asked for brings a keyframe).
                if (!v.keyframe && broken_.contains(c->window)) {
                    if (trace_) std::fprintf(stderr, "i4-head: video delta skipped (waiting for a keyframe)\n");
                    return;
                }
                if (v.keyframe) {
                    broken_.erase(c->window);
                    asked_.erase(c->window);  // the refresh is answered
                    asked_all_.reset();
                }
                auto& dec = decoders_[c->window];
                if (!dec) dec = std::make_unique<remote::Decoder>();
                if (auto pic = dec->decode(v, c->size.width, c->size.height)) {
                    // The platform refused this stream and FFmpeg decodes it in
                    // software (~50 ms a frame on an M1): tell the session once,
                    // and it sends this head lossless tiles instead of video.
                    if (dec->software() && !told_software_) {
                        told_software_ = true;
                        std::fprintf(stderr, "i4-head: video decodes in software here; asking for tiles instead\n");
                        emit_(SoftwareVideo{});
                    }
                    // Only what changed goes to the GPU; the whole picture
                    // rides along for the first frame or a resize.
                    auto& last = pictures_[c->window];
                    const auto td = std::chrono::steady_clock::now();
                    auto changes = remote::diff(last, *pic);
                    if (trace_)
                        std::fprintf(stderr, "i4-head: stage convert %.3f ms  diff %.3f ms  %zu rects %zu bytes\n",
                                     std::chrono::duration<double, std::milli>(td - t0).count(),
                                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - td).count(),
                                     changes.rects.size(), changes.packed.size());
                    mayag::PatchData pd;
                    pd.width = pic->width;
                    pd.height = pic->height;
                    pd.rects = std::move(changes.rects);
                    pd.pixels = std::move(changes.packed);
                    if (changes.whole || !patches()) {
                        mayag::ImageData img;
                        img.width = pic->width;
                        img.height = pic->height;
                        img.rgba = pic->rgba;
                        pd.whole = jaal::shared<mayag::ImageData>::make(std::move(img));
                        pd.rects.clear();
                    }
                    last = std::move(*pic);
                    h.patch = jaal::shared<mayag::PatchData>::make(std::move(pd));
                }
                if (trace_)
                    std::fprintf(stderr, "i4-head: video frame %dx%d  %s %zu bytes  %s  %.3f ms\n", c->size.width,
                                 c->size.height, v.keyframe ? "key" : "delta", v.data.size(), dec->name().c_str(),
                                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
            } else if (c && std::holds_alternative<link::down::Encoded>(c->layout)) {
                // Across a network: changed tiles onto this window's picture
                // (the head's copy of what its texture holds, shared with the
                // video path), and only those tiles re-uploaded.
                const auto t0 = std::chrono::steady_clock::now();
                auto& pic = pictures_[c->window];
                const auto& e = std::get<link::down::Encoded>(c->layout);
                std::vector<std::array<int, 4>> written;
                if (remote::apply_rgba(pic.rgba, c->size.width, c->size.height, e, written)) {
                    if (e.keyframe) {
                        broken_.erase(c->window);
                        asked_.erase(c->window);
                        asked_all_.reset();
                    }
                    pic.width = c->size.width;
                    pic.height = c->size.height;
                    mayag::PatchData pd;
                    pd.width = pic.width;
                    pd.height = pic.height;
                    // A move is done on the GPU where the window can (the pixels
                    // are already there); then only the new tiles go up. The
                    // whole picture rides along in case it cannot.
                    if (e.scroll && !written.empty()) {
                        pd.move = std::array<int, 5>{e.scroll->x, e.scroll->y, e.scroll->w, e.scroll->h, e.scroll->dy};
                        written.erase(written.begin());  // apply_rgba lists the move first
                    }
                    std::size_t rewritten = 0;
                    for (const auto& wr : written) rewritten += static_cast<std::size_t>(wr[2]) * static_cast<std::size_t>(wr[3]);
                    const bool most = rewritten * 2 > static_cast<std::size_t>(pic.width) * static_cast<std::size_t>(pic.height);
                    const bool patch = patches();
                    if (e.keyframe || !patch || most || (pd.move && !move_in_place)) {
                        mayag::ImageData img;
                        img.width = pic.width;
                        img.height = pic.height;
                        img.rgba = pic.rgba;
                        pd.whole = jaal::shared<mayag::ImageData>::make(std::move(img));
                    }
                    if (!e.keyframe && patch && !most) {
                        const auto pitch = static_cast<std::size_t>(pic.width) * 4;
                        for (const auto& wr : written)
                            for (int y = wr[1]; y < wr[1] + wr[3]; ++y) {
                                const auto* row = pic.rgba.data() + static_cast<std::size_t>(y) * pitch +
                                                  static_cast<std::size_t>(wr[0]) * 4;
                                pd.pixels.insert(pd.pixels.end(), row, row + static_cast<std::size_t>(wr[2]) * 4);
                            }
                        pd.rects = std::move(written);
                    } else {
                        pd.move.reset();  // the whole picture it is
                    }
                    h.patch = jaal::shared<mayag::PatchData>::make(std::move(pd));
                    check_gpu_.push_back(c->window);
                } else {
                    refresh(c->window);  // a delta without its base: start over
                }
                if (trace_)
                    std::fprintf(stderr, "i4-head: remote frame %dx%d  %zu tiles  %zu bytes  %.3f ms\n", c->size.width,
                                 c->size.height, e.tiles.size(), e.data.size(),
                                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
            } else if (c && !fds.empty()) {
                const auto t0 = std::chrono::steady_clock::now();
                if (const auto* dl = std::get_if<link::down::DmabufLayout>(&c->layout))
                    h.texture = import(*c, *dl, fds);
                else
                    h.pixels = frame(*c, std::get<link::down::ShmLayout>(c->layout), fds.front());
                if (trace_) {
                    const auto t1 = std::chrono::steady_clock::now();
                    auto ms = [](auto dt) { return std::chrono::duration<double, std::milli>(dt).count(); };
                    std::fprintf(stderr, "i4-head: frame %dx%d  %s %.3f ms  key->frame %.1f ms\n", c->size.width,
                                 c->size.height, h.texture != 0 ? "import" : "convert", ms(t1 - t0),
                                 last_key_ ? ms(t0 - *last_key_) : -1.0);
                    last_key_.reset();
                }
            }
            // I4_HEAD_VERIFY=1: hash the picture this head now holds for the
            // window (B,G,R per pixel, like i4d's I4D_VERIFY), per generation.
            if (static const bool verify = std::getenv("I4_HEAD_VERIFY") != nullptr; verify && c) {
                if (auto it = pictures_.find(c->window); it != pictures_.end() && !it->second.rgba.empty()) {
                    const auto& px = it->second.rgba;
                    std::uint64_t hash = 1469598103934665603ull;
                    for (std::size_t i = 0; i + 3 < px.size(); i += 4)
                        for (std::size_t k : {2u, 1u, 0u}) {
                            hash ^= px[i + k];
                            hash *= 1099511628211ull;
                        }
                    std::fprintf(stderr, "i4-head: verify window %u gen %llu %016llx\n", c->window.value,
                                 static_cast<unsigned long long>(c->generation), static_cast<unsigned long long>(hash));
                }
            }
            if (c && probe_sent_ && !probe_answered_) {
                probe_answered_ = true;
                const auto* e = std::get_if<link::down::Encoded>(&c->layout);
                std::fprintf(stderr, "i4-head: probe key->frame %.2f ms%s\n",
                             std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - *probe_sent_).count(),
                             e && e->scroll ? "  (move)" : "");
            }
            // The client answered: the next frame drawn shows it, and its
            // presentation closes the key's input-to-photon measurement.
            // Exactly: this frame was committed after the client had been
            // sent every press up to c->input, and the newest of those is
            // the one it is timed from (an older one may be a Shift that
            // drew nothing).
            if (c) {
                std::optional<double> down;
                while (!presses_.empty() && presses_.front().first <= c->input) {
                    down = presses_.front().second;
                    presses_.pop_front();
                }
                if (down) {
                    if constexpr (requires { native_.mark_input(0.0); }) native_.mark_input(*down);
                }
            }
            emit_(std::move(h));
        }
    }

    template <class K>
    void present(K& k) {
        window_.present(k);
        // I4_HEAD_VERIFY: what the GPU holds (after in-place patches and GPU
        // moves) is byte for byte the picture this head decoded.
        if constexpr (requires { window_.window().read_image(1u); })
            if (static const bool verify = std::getenv("I4_HEAD_VERIFY") != nullptr; verify)
                for (auto w : std::exchange(check_gpu_, {})) {
                    const auto it = pictures_.find(w);
                    if (it == pictures_.end()) continue;
                    const auto gpu = window_.window().read_image(texture_of(w));
                    if (gpu.empty()) continue;
                    const bool same = gpu == it->second.rgba;
                    ++(same ? gpu_same_ : gpu_differ_);
                    if (!same && gpu_differ_ <= 3) {
                        std::size_t at = 0, n = 0;
                        const auto& cpu = it->second.rgba;
                        for (std::size_t i = 0; i < std::min(gpu.size(), cpu.size()); ++i)
                            if (gpu[i] != cpu[i]) {
                                if (n++ == 0) at = i;
                            }
                        const auto px = at / 4;
                        std::fprintf(stderr,
                                     "i4-head: verify gpu first diff at x %zu y %zu  gpu %u,%u,%u,%u cpu %u,%u,%u,%u  (%zu bytes differ, sizes %zu/%zu)\n",
                                     px % static_cast<std::size_t>(it->second.width), px / static_cast<std::size_t>(it->second.width),
                                     gpu[px * 4], gpu[px * 4 + 1], gpu[px * 4 + 2], gpu[px * 4 + 3], cpu[px * 4], cpu[px * 4 + 1],
                                     cpu[px * 4 + 2], cpu[px * 4 + 3], n, gpu.size(), cpu.size());
                    }
                    if (!same || (gpu_same_ + gpu_differ_) % 50 == 0)
                        std::fprintf(stderr, "i4-head: verify gpu window %u %s  (%llu same, %llu differ)\n", w.value,
                                     same ? "same" : "DIFFERS", static_cast<unsigned long long>(gpu_same_),
                                     static_cast<unsigned long long>(gpu_differ_));
                }
        if constexpr (local_gpu) {
            // Buffers the GPU has finished with go back to their clients now,
            // not at the next frame (which, on an idle screen, never comes).
            gpu_busy_ = window_.window().poll_gpu_retired();
            flush_gpu_done();
            // mayag adopts its GPU some frames in; the first present that finds
            // it importing tells the program what clients may render into.
            if (!gpu_announced_ && window_.window().can_import_images()) {
                gpu_announced_ = true;
                emit_(GpuReady{importable()});
            }
        } else if (!gpu_announced_) {
            // A head that cannot import client buffers (macOS, Windows): it
            // is a remote head, and takes video.
            gpu_announced_ = true;
            emit_(GpuReady{});
        }
        const bool want = peer_ ? peer_->wants_write() : link_.wants_write();
        if constexpr (requires { window_.window().display_timing(); })
            if (peer_)
                if (const auto t = window_.window().display_timing()) peer_->refreshes(t->period);
        udp_hello();
        probe();
        if (udp_) check_losses();
        if (reg_ && want != writing_ && reg_->modify(want ? jaal::interest::read_write : jaal::interest::read))
            writing_ = want;
    }

    /// While a client buffer is retired but not yet free, ask to be woken
    /// again shortly: a fence check is all it costs.
    [[nodiscard]] auto wait_hint() const noexcept {
        auto hint = window_.wait_hint();
        if (gpu_busy_ || reassembly_.pending() || !broken_.empty()) {
            constexpr std::chrono::nanoseconds soon{1'000'000};
            hint = hint ? std::min(*hint, soon) : soon;
        }
        // Wake for the next hello: it keeps the radio awake (udp_hello).
        if (udp_) {
            const auto due = last_hello_ ? *last_hello_ + kHello - std::chrono::steady_clock::now()
                                         : std::chrono::steady_clock::duration::zero();
            const auto d = std::max(std::chrono::duration_cast<std::chrono::nanoseconds>(due), std::chrono::nanoseconds{0});
            hint = hint ? std::min(*hint, d) : d;
        }
        return hint;
    }
    [[nodiscard]] bool owes_frame() const noexcept { return window_.owes_frame() || gpu_busy_; }

    void release() {
        reg_.reset();
        window_.release();
    }


    template <class... A>
        requires requires(Window& w, A&&... a) { w.start_source(std::forward<A>(a)...); }
    void start_source(A&&... a) {
        window_.start_source(std::forward<A>(a)...);
    }
    template <class... A>
        requires requires(Window& w, A&&... a) { w.stop_source(std::forward<A>(a)...); }
    void stop_source(A&&... a) {
        window_.stop_source(std::forward<A>(a)...);
    }

    /// Every window effect (title, images, ...), and the link's own.
    template <class E>
        requires requires(Window& w, const E& e) { w.handle(e); }
    decltype(auto) handle(const E& e) {
        return window_.handle(e);
    }
    void handle(const Forget& f) { forget(f.window); }
    void handle(const Order& o) {
        if (peer_) peer_->carry_out(o.orders);
    }
    void handle(const Resize& r) {
        if (peer_) peer_->resize(r.size);
    }
    void handle(const ShowCursor& c) {
        if constexpr (requires { native_.set_cursor_shape_raw(1u); }) {
            std::visit(
                [&]<class T>(const T& look) {
                    if constexpr (std::is_same_v<T, link::down::CursorShape>)
                        native_.set_cursor_shape_raw(look.shape);
                    else if constexpr (std::is_same_v<T, link::down::CursorImage>)
                        native_.set_cursor_image(reinterpret_cast<const std::uint8_t*>(look.argb.data()), look.width,
                                                 look.height, look.width * 4, look.hot_x, look.hot_y);
                    else
                        native_.hide_cursor();
                },
                c.cursor.look);
        }
    }
    void handle(const Say& s) {
        const auto n = send_up(s.message);
        if (const auto* k = std::get_if<link::up::Key>(&s.message); k && k->pressed) {
            if (trace_ && !last_key_) last_key_ = std::chrono::steady_clock::now();
            // This press went to a client (a binding's never does): time its
            // answer from when the key went down, by the kernel's clock.
            if (key_down_at_) pressed(n, *key_down_at_);
        }
    }

    /// Input `n` was a press at `at` (s): its answer is the first frame
    /// whose `input` reaches n.
    void pressed(std::uint64_t n, double at) {
        if (presses_.size() >= 256) presses_.pop_front();  // a client that never draws
        presses_.emplace_back(n, at);
    }

    /// Up a message goes. Input is numbered (link::down::Content::input
    /// answers in these numbers); the number is returned, 0 for anything
    /// else. Input to a session across a network also travels numbered,
    /// by datagram twice (a lost one costs nothing, and none waits behind a
    /// TCP retransmission) and on the link (reliable, ordered: the session
    /// applies whichever copy is first). Everything else: the link.
    std::uint64_t send_up(const link::Up& m) {
        if (peer_) return peer_->send(m);
        std::optional<link::up::Sequenced> s;
        std::visit(
            [&]<class T>(const T& x) {
                if constexpr (requires { link::up::Sequenced{0, x}; }) s = link::up::Sequenced{++input_seq_, x};
            },
            m);
        if (s && udp_ && udp_session_) {
            const auto bytes = link::encode(link::Up{*s});
            const auto d = udp_session_->seal(bytes);
            (void)udp_->send(d);
            (void)udp_->send(udp_session_->seal(bytes));
            (void)link_.send(bytes);
            return s->seq;
        }
        (void)link_.send(link::encode(m));
        return s ? s->seq : 0;
    }

    /// I4_HEAD_PROBE=MS: every MS ms, type 'a' (press + release) into the
    /// focused window as if from the keyboard, and time the answer: until
    /// its frame arrives here (key->frame), and until that frame is on the
    /// glass (key->photon, from the presented handler). The whole remote
    /// loop, measured without hands. Run `cat` in a terminal to answer.
    void probe() {
        static const int every = [] {
            const char* p = std::getenv("I4_HEAD_PROBE");
            return p && *p ? std::atoi(p) : 0;
        }();
        if (every <= 0) return;
        const auto now = std::chrono::steady_clock::now();
        if (probe_sent_ && now - *probe_sent_ < std::chrono::milliseconds(every)) return;
        if (probe_sent_ && !probe_answered_) std::fprintf(stderr, "i4-head: probe unanswered\n");
        constexpr std::uint32_t kKeyA = 30;
        static const bool scroll = std::getenv("I4_HEAD_SCROLL_PROBE") != nullptr;
        if (scroll) {
            // The wheel goes to the window under the pointer: put it in the
            // middle of the screen (where a lone window is), once.
            if (!probe_pointed_) (void)send_up(link::Up{link::up::Motion{{400, 300}}});
            probe_pointed_ = true;
            // Three wheel notches down then back up, alternating: a page
            // that can scroll both ways forever.
            link::up::Scroll s;
            s.source = 0;
            s.dy = (probe_flip_ ? -1 : 1) * 3 * 15 * 256;  // 3 x 15 px
            s.dy120 = (probe_flip_ ? -1 : 1) * 3 * 120;
            probe_flip_ = !probe_flip_;
            pressed(send_up(link::Up{s}), std::chrono::duration<double>(now.time_since_epoch()).count());
        } else {
            pressed(send_up(link::Up{link::up::Key{kKeyA, true, {}}}),
                    std::chrono::duration<double>(now.time_since_epoch()).count());
            (void)send_up(link::Up{link::up::Key{kKeyA, false, {}}});
        }
        probe_sent_ = now;
        probe_answered_ = false;
    }

    [[nodiscard]] Window& window() { return window_; }
    /// For tests: does this platform take the local zero-copy path?
    static constexpr bool gpu_local_for_test() { return local_gpu; }
    static constexpr bool patch_in_place_for_test() { return patch_in_place; }

    /// What this head's GPU can sample in place, for up::Caps.
    [[nodiscard]] std::vector<link::up::Format> importable() {
        std::vector<link::up::Format> out;
        if constexpr (local_gpu)
            for (const auto& f : window_.window().importable_formats())
                out.push_back({static_cast<std::uint32_t>(f.format), static_cast<std::uint64_t>(f.modifier)});
        return out;
    }

private:
    static constexpr std::uint64_t kLink = 1u << 20;
    static constexpr std::uint64_t kUdp = (1u << 20) + 1;
    /// The platform imports client GPU buffers (Linux dmabuf): the local,
    /// zero-copy path. Elsewhere only remote frames (tiles, video) arrive.
    /// The platform's window rewrites part of an image in place (mayag's
    /// patch_image). Elsewhere every remote frame carries the whole picture.
    static constexpr bool patch_in_place =
        requires(Window& w, const std::vector<std::array<int, 4>>& r, const std::vector<std::uint8_t>& px) {
            w.window().update_image_regions(1u, 1, 1, r, px);
        };
    /// ... and it does now: a window that draws on the CPU (a machine with no
    /// GPU, or one that lost it) takes only whole pictures.
    [[nodiscard]] bool patches() {
        if constexpr (patch_in_place) return window_.window().gpu_active();
        else return false;
    }
    /// The platform's window moves rows of an image on the GPU (a scroll).
    static constexpr bool move_in_place = requires(Window& w) { w.window().move_image_rows(1u, 0, 0, 1, 1, 0); };
    static constexpr bool local_gpu = requires(Window& w, mayag::Dmabuf d) {
        w.window().import_image(1u, d, 1, 1, {});
        w.window().poll_gpu_retired();
        w.window().after_gpu([] {});
    };

    /// The platform's raw seat (Wayland): real key-up, xkb state, the axis
    /// stream. Wired only where the platform has it; elsewhere the program
    /// falls back to mayag's events.
    void tap() {
#if ((defined(__linux__) || defined(__FreeBSD__)) && defined(MAYAG_WITH_WAYLAND)) || defined(__APPLE__)
        if constexpr (requires { native_.set_raw_input([](const mayag::platform::RawInput&) {}); }) {
            // The head's own events do not start the photon clock: what
            // counts is when a CLIENT's answer to a key reaches the glass.
            [this](auto& n) {
                if constexpr (requires { n.set_photon_manual(true); }) {
                    n.set_photon_manual(true);
                    n.set_photon_sink([this](double ms) {
                        photon_.push_back(ms);
                        if (trace_) std::fprintf(stderr, "i4-head: key->photon %.2f ms\n", ms);
                    });
                }
            }(native_);
            native_.set_raw_input([this](const mayag::platform::RawInput& in) {
                namespace r = mayag::platform::raw;
                if (!emit_) return;
                std::visit(
                    [&]<class T>(const T& e) {
                        if constexpr (std::is_same_v<T, r::Key>) {
                            if (e.pressed && trace_) last_key_ = std::chrono::steady_clock::now();
                            // From when the head got the key: event stamps
                            // from synthetic input (hyprctl, wtype) can be
                            // stale, which would inflate every sample.
                            if (e.pressed)
                                key_down_at_ = std::chrono::duration<double>(
                                                   std::chrono::steady_clock::now().time_since_epoch())
                                                   .count();
                            emit_(KeyInput{e.code, e.pressed, mayag::KeyEvent{e.key, e.mods, false}});
                        } else if constexpr (std::is_same_v<T, r::Keymap>) {
                            emit_(KeymapInput{e.text});
                        } else if constexpr (std::is_same_v<T, r::Repeat>) {
                            emit_(RepeatInput{e.rate, e.delay});
                        } else if constexpr (std::is_same_v<T, r::Modifiers>) {
                            emit_(ModsInput{{e.depressed, e.latched, e.locked, e.group}});
                        } else if constexpr (std::is_same_v<T, r::KeyboardFocus>) {
                            if (!e.in) emit_(KeyboardLeft{});
                        } else if constexpr (std::is_same_v<T, r::Axis>) {
                            (e.axis == 0 ? scroll_.dy : scroll_.dx) += e.value;
                            scrolled_ = true;
                        } else if constexpr (std::is_same_v<T, r::AxisValue120>) {
                            (e.axis == 0 ? scroll_.dy120 : scroll_.dx120) += e.value120;
                            scrolled_ = true;
                        } else if constexpr (std::is_same_v<T, r::AxisSource>) {
                            scroll_.source = e.source;
                        } else if constexpr (std::is_same_v<T, r::AxisStop>) {
                            (e.axis == 0 ? scroll_.stop_y : scroll_.stop_x) = true;
                            scrolled_ = true;
                        } else if constexpr (std::is_same_v<T, r::Frame>) {
                            if (scrolled_) emit_(ScrollInput{scroll_});
                            scroll_ = {};
                            scrolled_ = false;
                        }
                    },
                    in);
            });
        }
#endif
    }

    /// What the window sees as its context: its own event type, routed into
    /// ours. A member, because the window keeps a reference to its context
    /// (it captures it in lambdas it calls later) for as long as it runs.
    struct Narrow {
        using reactor = jaal::platform::native_reactor;
        Host* h;
        std::size_t emit(const mayag::window_events& e) { return h->widen_(e); }
        void stop(int code) { h->stop_(code); }
        jaal::result<jaal::platform::native_reactor::registration> watch(int fd, jaal::interest what,
                                                                         std::uint64_t token) {
            return h->watch_(fd, what, token);
        }
    };

    /// Map the client's memory, convert this frame, unmap. The fd closes
    /// when the packet does: the head never holds a client's shm.
    static std::optional<jaal::shared<mayag::ImageData>> frame(const link::down::Content& c,
                                                               const link::down::ShmLayout& l,
                                                               const transport::Fd& fd) {
#if defined(__unix__) || defined(__APPLE__)
        struct stat st{};
        if (::fstat(fd.get(), &st) != 0 || st.st_size <= 0) return std::nullopt;
        const auto size = static_cast<std::size_t>(st.st_size);
        void* p = ::mmap(nullptr, size, PROT_READ, MAP_SHARED, fd.get(), 0);
        if (p == MAP_FAILED) return std::nullopt;
        auto img = convert(std::span<const std::byte>(static_cast<const std::byte*>(p), size),
                           Layout{c.size.width, c.size.height, l.offset, l.stride, l.alpha});
        ::munmap(p, size);
        if (!img) return std::nullopt;
        return jaal::shared<mayag::ImageData>::make(std::move(*img));
#else
        (void)c, (void)l, (void)fd;
        return std::nullopt;
#endif
    }

    /// A GPU buffer, shown where it is: zero copies, nothing mapped.
    ///
    /// Each client buffer is imported ONCE (vkCreateImage + memory import)
    /// and kept: clients cycle two or three, so after the first frames a new
    /// frame costs a texture rebind and nothing else. Returns the texture
    /// that shows it, or 0.
    ///
    /// The buffer it replaces on screen is free for the client to write
    /// again once the frames already submitted (which may sample it) have
    /// finished on the GPU: after_gpu -> GpuDone -> up::Released.
    std::uint32_t import(const link::down::Content& c, const link::down::DmabufLayout& l,
                         std::span<const transport::Fd> fds) {
        if constexpr (!local_gpu) {
            (void)c, (void)l, (void)fds;
            return 0;
        } else {
        auto& win = windows_[c.window];
        auto cached = std::ranges::find(win.cache, l.buffer, &Imported::buffer);
        if (cached == win.cache.end()) {
            if (l.planes.empty() || l.planes.size() > 4 || fds.size() < l.planes.size()) return 0;
            mayag::Dmabuf d;
            d.n_planes = static_cast<int>(l.planes.size());
            d.format = static_cast<mayag::Fourcc>(l.fourcc);
            d.modifier = static_cast<mayag::Modifier>(l.modifier);
            for (std::size_t i = 0; i < l.planes.size(); ++i)
                d.planes[i] = {fds[i].get(), l.planes[i].offset, l.planes[i].stride};
            const auto tex = next_texture_++;
            if (auto r = window_.window().import_image(tex, d, c.size.width, c.size.height, {}); !r) {
                if (trace_) std::fprintf(stderr, "i4-head: dmabuf import failed (%d)\n", static_cast<int>(r.error()));
                return 0;
            }
            if (trace_)
                std::fprintf(stderr, "i4-head: window %u buffer %llu imported: %.4s modifier 0x%016llx, stride %u\n",
                             c.window.value, static_cast<unsigned long long>(l.buffer),
                             reinterpret_cast<const char*>(&l.fourcc), static_cast<unsigned long long>(l.modifier),
                             l.planes[0].stride);
            // Bounded: a client that reallocates (a resize) leaves its old
            // buffers behind; the least recently shown go.
            constexpr std::size_t keep = 4;
            if (win.cache.size() >= keep) {
                window_.window().release_texture(win.cache.front().texture);
                win.cache.erase(win.cache.begin());
            }
            win.cache.push_back({l.buffer, tex});
            cached = std::prev(win.cache.end());
        } else {
            // Most recently used last.
            std::rotate(cached, std::next(cached), win.cache.end());
            cached = std::prev(win.cache.end());
        }
        // The frame on screen until now: free once the GPU is done with it
        // (the session then gives the buffer back, or signals the client's
        // release point under explicit sync).
        if (win.shown != 0)
            window_.window().after_gpu([this, w = c.window, g = win.shown] { gpu_done_.push_back({w, g}); });
        win.shown = c.generation;
        return cached->texture;
        }
    }

    /// A window is gone: its imported buffers go with it.
    void forget(wm::WindowId w) {
        canvases_.erase(w);
        decoders_.erase(w);
        pictures_.erase(w);
        broken_.erase(w);
        asked_.erase(w);
        auto it = windows_.find(w);
        if (it == windows_.end()) return;
        if constexpr (local_gpu)
            for (const auto& i : it->second.cache) window_.window().release_texture(i.texture);
        windows_.erase(it);
    }

    /// Reclaimer callbacks only record; the events go out here, on the loop.
    void flush_gpu_done() {
        for (auto& d : std::exchange(gpu_done_, {})) emit_(std::move(d));
    }

    Window window_;
    transport::Channel link_;
    std::unique_ptr<Peer> peer_;  // instead of link_, over the four roles
    std::optional<transport::DatagramSocket> udp_;
    std::optional<transport::DatagramSession> udp_session_;
    std::optional<jaal::platform::native_reactor::registration> udp_reg_;
    remote::Reassembly reassembly_;
    std::optional<std::chrono::steady_clock::time_point> last_hello_;
    std::map<wm::WindowId, std::uint64_t> generation_;  // newest frame shown, per window
    std::function<std::size_t(const mayag::window_events&)> widen_;
    std::function<void(int)> stop_;
    std::function<jaal::result<jaal::platform::native_reactor::registration>(int, jaal::interest, std::uint64_t)> watch_;
    std::function<void(Events)> emit_;
    Narrow narrow_{this};
    W& native_;
    link::up::Scroll scroll_;  // the pointer frame being gathered
    bool scrolled_ = false;
    bool trace_ = std::getenv("I4_HEAD_TRACE") != nullptr;
    std::optional<std::chrono::steady_clock::time_point> last_key_;
    std::optional<double> key_down_at_;  // the newest key press, kernel time (s)
    std::optional<std::chrono::steady_clock::time_point> probe_sent_;  // I4_HEAD_PROBE
    bool probe_answered_ = true;
    bool probe_flip_ = false;
    bool probe_pointed_ = false;
    std::uint64_t input_seq_ = 0;  // inputs sent: each one's number
    std::deque<std::pair<std::uint64_t, double>> presses_;  // (input number, key down (s)) not yet answered by a frame
    std::vector<double> photon_;          // key -> photon samples (ms)
    struct Imported {
        std::uint64_t buffer;   // the client's buffer (DmabufLayout::buffer)
        std::uint32_t texture;  // where it is on the GPU
    };
    struct WindowGpu {
        std::vector<Imported> cache;  // least recently shown first
        std::uint64_t shown = 0;      // generation on screen
    };
    std::map<wm::WindowId, WindowGpu> windows_;
    std::map<wm::WindowId, remote::Canvas> canvases_;  // remote frames, as they stand
    std::map<wm::WindowId, std::unique_ptr<remote::Decoder>> decoders_;  // remote video, per window
    std::map<wm::WindowId, remote::Picture> pictures_;  // the last decoded picture, to diff against
    std::set<wm::WindowId> broken_;  // a video frame was lost: deltas wait for a keyframe
    bool told_software_ = false;     // the session knows video decodes in software here
    std::vector<wm::WindowId> check_gpu_;  // I4_HEAD_VERIFY: textures to compare after the next present
    std::uint64_t gpu_same_ = 0, gpu_differ_ = 0;
    /// Refreshes asked and not yet answered by a keyframe (see ask_refresh).
    std::map<wm::WindowId, std::optional<std::chrono::steady_clock::time_point>> asked_;
    std::optional<std::chrono::steady_clock::time_point> asked_all_;
    std::uint32_t next_texture_ = 0x2000'0000u;
    std::vector<GpuDone> gpu_done_;
    bool gpu_busy_ = false;
    bool gpu_announced_ = false;
    std::optional<jaal::platform::native_reactor::registration> reg_;
    bool writing_ = false;
};

}  // namespace i4::head
