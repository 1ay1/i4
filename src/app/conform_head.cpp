// src/app/conform_head.cpp — a head with no screen, typing and timing.
//
// It speaks the link exactly as i4-head does (Hello, Caps, input numbered and
// sent twice by datagram across a network, frames reassembled from fragments,
// a refresh asked for when one is lost beyond repair) and draws nothing. What
// it measures is the definition in link::down::Content::input: the time from
// sending input n to holding the first whole frame whose `input` reaches n.

#include <poll.h>

#include <algorithm>
#include <random>

#include "../remote/frames.hpp"
#include "../transport/datagram.hpp"
#include "conform.hpp"
#include "i4/link/protocol.hpp"
#include "i4/link/wire.hpp"

namespace i4::conform {

namespace {

using Clock = std::chrono::steady_clock;

struct Head {
    transport::Channel link;
    std::optional<transport::DatagramSocket> udp;
    std::optional<transport::DatagramSession> session;
    remote::Reassembly reassembly;
    Measured& out;

    std::uint64_t sent = 0;        // inputs numbered so far
    std::uint64_t seen = 0;        // the furthest `input` any frame has named
    std::uint64_t generation = 0;  // the newest frame held
    std::optional<wm::WindowId> window = std::nullopt;
    bool lost = false;
    bool want_refresh = false;
    std::optional<Clock::time_point> hello = std::nullopt, asked = std::nullopt;

    /// As i4-head's send_up: input is numbered, and across a network goes by
    /// datagram twice and on the link. The number, or 0.
    std::uint64_t say(const link::Up& m) {
        std::optional<link::up::Sequenced> s;
        std::visit(
            [&]<class T>(const T& x) {
                if constexpr (requires { link::up::Sequenced{0, x}; }) s = link::up::Sequenced{++sent, x};
            },
            m);
        if (s && udp) {
            const auto bytes = link::encode(link::Up{*s});
            (void)udp->send(session->seal(bytes));
            (void)udp->send(session->seal(bytes));
            if (!link.send(bytes)) lost = true;
            return s->seq;
        }
        if (!link.send(link::encode(m))) lost = true;
        return s ? s->seq : 0;
    }

    void heard(std::span<const std::byte> bytes, bool by_datagram) {
        auto d = link::decode<link::Down>(bytes);
        if (!d) return;
        if (std::holds_alternative<link::down::Refused>(*d)) {
            out.error = "the session refused this head (another build of the link?)";
            lost = true;
            return;
        }
        const auto* c = std::get_if<link::down::Content>(&*d);
        if (!c) return;
        ++(by_datagram ? out.by_datagram : out.by_link);
        if (c->generation < generation) return;  // late: a newer frame is already held
        // A newer frame was committed later, so it cannot know less; and no
        // frame can know input that was never sent.
        if (c->input > sent || (c->generation > generation && c->input < seen)) ++out.incoherent;
        generation = c->generation;
        seen = std::max(seen, c->input);
        window = c->window;
        if (const auto* e = std::get_if<link::down::Encoded>(&c->layout); e && e->keyframe) {
            want_refresh = false;
            asked.reset();
        }
        if (!link.remote()) {
            // A head on the session's machine paces the client and gives its
            // buffers back; across a network the session does both itself.
            (void)say(link::up::Released{c->window, c->generation});
            (void)say(link::up::Shown{c->window, c->generation});
        }
    }

    /// Serve the link until `done()` or `until`. False: time ran out, or the
    /// session is gone.
    template <class Done>
    bool serve(Clock::time_point until, Done done) {
        for (;;) {
            if (done()) return true;
            const auto now = Clock::now();
            if (lost || now >= until) return false;
            if (udp && (!hello || now - *hello >= std::chrono::milliseconds(50))) {
                hello = now;
                (void)udp->send(session->seal({}));
            }
            if (want_refresh && (!asked || now - *asked >= std::chrono::milliseconds(250))) {
                asked = now;
                ++out.refreshes;
                if (!link.send(link::encode(link::Up{link::up::Refresh{std::nullopt}}))) lost = true;
            }
            auto wait = std::chrono::duration_cast<std::chrono::nanoseconds>(until - now);
            if (udp) wait = std::min(wait, std::chrono::nanoseconds{reassembly.pending() || want_refresh ? 1'000'000 : 50'000'000});
            pollfd fds[2] = {{link.fd(), static_cast<short>(POLLIN | (link.wants_write() ? POLLOUT : 0)), 0},
                             {udp ? udp->fd() : -1, POLLIN, 0}};
            const timespec ts{static_cast<time_t>(wait.count() / 1'000'000'000), static_cast<long>(wait.count() % 1'000'000'000)};
            if (::ppoll(fds, 2, &ts, nullptr) < 0) continue;
            if ((fds[0].revents & POLLOUT) != 0) (void)link.flush();
            if ((fds[0].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
                auto packets = link.receive();
                if (!packets) {
                    lost = true;
                    continue;
                }
                for (auto& p : *packets) heard(p.bytes, false);
            }
            if (udp && (fds[1].revents & POLLIN) != 0)
                for (auto& [d, from] : udp->receive())
                    if (auto payload = session->open(d))
                        if (auto f = reassembly.add(*payload)) heard(f->bytes, true);
            if (udp) {
                // As i4-head: a frame with pieces missing and none arriving
                // for 25 ms, or overtaken by a newer one, is not coming.
                auto gone = reassembly.expire(1);
                const auto quiet = reassembly.expire_quiet(Clock::now(), std::chrono::milliseconds(25));
                if (gone.unknown + quiet.unknown > 0 || !gone.windows.empty() || !quiet.windows.empty()) want_refresh = true;
            }
        }
    }
};

}  // namespace

Measured measure(const std::string& address, const transport::Key* key, const Typing& typing) {
    Measured out;
    auto ch = transport::Channel::connect(address, key);
    if (!ch) {
        out.error = "no session at " + address;
        return out;
    }
    Head h{std::move(*ch), std::nullopt, std::nullopt, {}, out};
    if (key != nullptr) {
        auto keys = h.link.datagram_keys();
        auto u = transport::DatagramSocket::connect(address);
        if (keys && u) {
            h.udp.emplace(std::move(*u));
            h.session.emplace(keys->first, keys->second);
        }
    }
    (void)h.say(link::up::Hello{link::protocol});
    (void)h.say(link::up::Caps{});
    if (!h.serve(Clock::now() + std::chrono::seconds(5), [&] { return h.window.has_value(); })) {
        if (out.error.empty()) out.error = "no window was shown (is the app running?)";
        return out;
    }

    std::mt19937 rng{7};
    constexpr std::uint32_t kKeyA = 30;
    const auto type = [&]() -> std::optional<double> {
        const auto t0 = Clock::now();
        const auto n = h.say(link::up::Key{kKeyA, true, {}});
        (void)h.say(link::up::Key{kKeyA, false, {}});
        if (!h.serve(t0 + typing.patience, [&] { return h.seen >= n; })) return std::nullopt;
        const auto ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        // A typist's pause, never the same twice: no key lands in step with
        // anything periodic.
        const auto gap = typing.gap + std::chrono::microseconds(rng() % (1000 * static_cast<unsigned>(typing.gap.count()) + 1));
        (void)h.serve(Clock::now() + gap, [] { return false; });
        return ms;
    };

    // Warm up: caches, the first frame whole, and across a network the
    // datagram path (frames ride the link until the session has heard this
    // head's hello).
    for (int i = 0; i < typing.warm_up + 50 && !h.lost; ++i) {
        (void)type();
        if (i + 1 >= typing.warm_up && (!h.udp || out.by_datagram > 0)) break;
    }
    out.unanswered = out.refreshes = 0;
    for (int i = 0; i < typing.keys && !h.lost; ++i) {
        if (auto ms = type()) out.ms.push_back(*ms);
        else ++out.unanswered;
    }
    if (h.lost && out.error.empty()) out.error = "the session went away";
    return out;
}

}  // namespace i4::conform
