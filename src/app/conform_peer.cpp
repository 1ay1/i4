// src/app/conform_peer.cpp — the typist of conform_head.cpp, over the four roles.
//
// An input device and a presenter on one connection to the peers' socket:
// it draws nothing, says every frame is shown, and asks for a refresh when
// one is lost. The measure is the same: from sending input n to holding the
// first frame whose `input` reaches n.

#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <random>

#include <i4/wl/affine.hpp>
#include <i4/wl/proto/i4_input_v1.hpp>
#include <i4/wl/proto/i4_presenter_v1.hpp>
#include <i4/wl/proto/wayland.hpp>
#include <i4/wl/registry.hpp>

#include "../transport/carrier.hpp"
#include "conform.hpp"

namespace i4::conform {

namespace {

using namespace i4::wl;
using namespace i4::wl::proto;
using Clock = std::chrono::steady_clock;
using P = i4_presenter_v1;
using O = i4_output_v1;
using I = i4_input_v1;
using D = i4_input_device_v1;

struct Core {
    using wl_display = proto::wl_display;
    using wl_registry = proto::wl_registry;
};

}  // namespace

Measured measure(const Peers& peers, const Typing& typing) {
    Measured out;
    transport::NetworkCarrier* link = nullptr;
    const auto conn = dial(peers, &link);
    if (!conn) {
        out.error = "no session at " + peers.address;
        return out;
    }
    auto globals = Registry<Core>::discover(*conn, Proxy<wl_display>{conn.get(), 1});
    auto presenter = globals.bind<P, 1>();
    auto input = globals.bind<I, 1>();
    if (!presenter || !input) {
        out.error = "the session does not serve i4_presenter_v1 and i4_input_v1";
        return out;
    }
    auto screen = own(*presenter);
    auto hands = own(*input);
    auto output = own(screen.send<P::requests::create_output>("conform", std::span<const std::byte>{}));
    auto device = own(hands.send<I::requests::get_device>(0u));

    std::uint32_t sent = 0, seen = 0;
    bool shown = false;
    output.on<O::events::frame>([&](std::uint32_t node, std::uint32_t generation, std::uint32_t, std::uint32_t of, std::int32_t, std::int32_t,
                                    std::uint32_t, O::encoding, O::flags, BorrowedFd fd, std::uint32_t) {
        if (fd.get() >= 0) ::close(fd.get());
        if (of > sent || of < seen) ++out.incoherent;
        seen = std::max(seen, of);
        shown = true;
        output.send<O::requests::shown>(node, generation, 0u, 0u, 0u, 0u);
    });
    output.send<O::requests::mode>(800, 600, 120u, 60000u);
    for (const auto e : {O::encoding::tiles, O::encoding::raw}) output.send<O::requests::encoding>(e, O::chroma::none, 0u, 0u, 0u, 0u);
    output.send<O::requests::ready>();

    const auto serve = [&](Clock::time_point by, auto done) {
        (void)conn->flush();
        while (!done()) {
            const auto left = by - Clock::now();
            if (conn->error() || left <= Clock::duration::zero()) return false;
            const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(left).count();
            const timespec ts{static_cast<time_t>(ns / 1'000'000'000), static_cast<long>(ns % 1'000'000'000)};
            pollfd p{conn->fd(), POLLIN, 0};
            if (::ppoll(&p, 1, &ts, nullptr) <= 0) continue;
            (void)conn->ready();
            if (!link) continue;
            for (const auto& l : link->lost()) {
                ++out.refreshes;
                if (l.object == output.id()) output.send<O::requests::refresh>(l.node, 0u);
            }
            (void)conn->flush();
        }
        return true;
    };
    if (!serve(Clock::now() + std::chrono::seconds(5), [&] { return shown; })) {
        out.error = "no window was shown (is the app running?)";
        return out;
    }

    std::mt19937 rng{7};
    constexpr std::uint32_t kKeyA = 30;
    const auto type = [&]() -> std::optional<double> {
        const auto t0 = Clock::now();
        const auto n = ++sent;
        device.send<D::requests::key>(n, 0u, kKeyA, D::state::pressed);
        device.send<D::requests::key>(++sent, 0u, kKeyA, D::state::released);
        if (!serve(t0 + typing.patience, [&] { return seen >= n; })) return std::nullopt;
        const auto ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        const auto gap = typing.gap + std::chrono::microseconds(rng() % (1000 * static_cast<unsigned>(typing.gap.count()) + 1));
        (void)serve(Clock::now() + gap, [] { return false; });
        return ms;
    };
    for (int i = 0; i < typing.warm_up + 50 && !conn->error(); ++i) {
        (void)type();
        if (i + 1 >= typing.warm_up && (!link || !link->datagrams() || link->by_datagram() > 0)) break;
    }
    out.unanswered = out.refreshes = 0;
    for (int i = 0; i < typing.keys && !conn->error(); ++i) {
        if (const auto ms = type()) out.ms.push_back(*ms);
        else ++out.unanswered;
    }
    if (link) out.by_datagram = static_cast<int>(link->by_datagram());
    if (conn->error()) out.error = "the session went away";
    return out;
}

}  // namespace i4::conform
