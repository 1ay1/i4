// tests/test_transport.cpp — the network link: framing and the secure handshake.
#include "check.hpp"

#include <chrono>
#include <cstdio>
#include <ctime>
#include <future>
#include <thread>

#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "transport/channel.hpp"
#include "transport/datagram.hpp"

using namespace i4;
using namespace i4::transport;

namespace {

std::vector<std::byte> bytes(std::string_view s) {
    return {reinterpret_cast<const std::byte*>(s.data()), reinterpret_cast<const std::byte*>(s.data()) + s.size()};
}

/// Pump `ch` until it yields packets (or ~2 s pass).
std::expected<std::vector<Packet>, ChannelError> pump(Channel& ch) {
    for (int i = 0; i < 200; ++i) {
        pollfd p{ch.fd(), POLLIN, 0};
        ::poll(&p, 1, 10);
        auto r = ch.receive();
        if (!r || !r->empty()) return r;
        (void)ch.flush();
    }
    return std::vector<Packet>{};
}

Key key_of(std::uint8_t b) {
    Key k{};
    k.fill(b);
    return k;
}

struct Pair {
    Channel server, client;
    bool ok = false;
};

/// A listener on a free loopback port; a client connects with `ck` while the
/// server (keyed `sk`) pumps the handshake.
Pair connect_pair(const Key* sk, const Key* ck, int port) {
    Pair out;
    const std::string addr = "tcp:127.0.0.1:" + std::to_string(port);
    auto l = Channel::listen(addr);
    if (!l) return out;
    auto client = std::async(std::launch::async, [&] { return Channel::connect(addr, ck); });
    // Accept, then pump until the client finishes (or fails) its handshake.
    std::optional<Channel> server;
    for (int i = 0; i < 300 && !server; ++i) {
        if (auto a = Channel::accept(*l, sk)) server = std::move(*a);
        else std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (!server) return out;
    while (client.wait_for(std::chrono::milliseconds(5)) != std::future_status::ready) {
        (void)server->receive();
        (void)server->flush();
    }
    auto c = client.get();
    out.server = std::move(*server);
    if (!c) return out;
    out.client = std::move(*c);
    out.ok = true;
    return out;
}

}  // namespace

TEST(keys_round_trip_through_hex) {
    const auto k = key_of(0xab);
    CHECK(parse_key(key_hex(k)) == k);
    CHECK(!parse_key("nothex").has_value());
    CHECK(!parse_key(std::string(62, 'a')).has_value());
}

TEST(plain_tcp_frames_packets) {
    auto p = connect_pair(nullptr, nullptr, 47411);
    CHECK(p.ok);
    if (!p.ok) return;
    CHECK(p.client.remote() && !p.client.secure());
    (void)p.client.send(bytes("hello"));
    (void)p.client.send(bytes("world"));
    auto got = pump(p.server);
    std::vector<std::string> s;
    for (int i = 0; i < 5 && got && s.size() < 2; ++i) {
        for (auto& pk : *got) s.emplace_back(reinterpret_cast<const char*>(pk.bytes.data()), pk.bytes.size());
        if (s.size() < 2) got = pump(p.server);
    }
    CHECK((s == std::vector<std::string>{"hello", "world"}));
}

TEST(the_right_key_gets_an_encrypted_link_both_ways) {
    const auto k = key_of(7);
    auto p = connect_pair(&k, &k, 47412);
    CHECK(p.ok);
    if (!p.ok) return;
    CHECK(p.client.secure());
    (void)p.client.send(bytes("up"));
    auto got = pump(p.server);
    CHECK(got && got->size() == 1 && got->front().bytes == bytes("up"));
    CHECK(p.server.secure());
    (void)p.server.send(bytes("down"));
    got = pump(p.client);
    CHECK(got && got->size() == 1 && got->front().bytes == bytes("down"));
}

TEST(a_wrong_key_never_connects) {
    const auto k = key_of(7), wrong = key_of(8);
    auto p = connect_pair(&k, &wrong, 47413);
    CHECK(!p.ok);
}

TEST(datagrams_open_once_in_any_order_and_never_forged) {
    const auto a = key_of(1), b = key_of(2);
    DatagramSession tx{a, b}, rx{b, a};
    CHECK(tx.token() == rx.token());
    const auto d0 = tx.seal(bytes("zero")), d1 = tx.seal(bytes("one")), d2 = tx.seal(bytes("two"));
    CHECK(rx.open(d2).has_value());  // reordered: fine
    CHECK(rx.open(d0).has_value());
    CHECK(!rx.open(d0).has_value());  // replayed: dropped
    auto forged = d1;
    forged.back() ^= std::byte{1};
    CHECK(!rx.open(forged).has_value());
    const auto got = rx.open(d1);
    CHECK(got && *got == bytes("one"));
    DatagramSession stranger{key_of(3), key_of(4)};
    CHECK(!stranger.open(tx.seal(bytes("x"))).has_value());
}

TEST(a_tampered_packet_closes_the_link) {
    const auto k = key_of(9);
    auto p = connect_pair(&k, &k, 47414);
    CHECK(p.ok);
    if (!p.ok) return;
    (void)p.client.send(bytes("first"));
    CHECK(pump(p.server).has_value());
    // Raw bytes on the wire, not sealed with the session key: refused.
    const unsigned char forged[] = {20, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20};
    (void)::send(p.client.fd(), forged, sizeof(forged), 0);
    CHECK(!pump(p.server).has_value());
}

TEST(a_small_packet_on_a_local_link_costs_a_small_packet) {
    // Receiving once cleared room for the largest packet (4 MB) on every
    // call: over a millisecond added to every key on a head on the same
    // machine. In CPU time, so a busy machine does not change the answer.
    auto p = Channel::pair();
    CHECK(p.has_value());
    if (!p) return;
    const auto cpu_ms = [] {
        timespec t{};
        ::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
        return static_cast<double>(t.tv_sec) * 1e3 + static_cast<double>(t.tv_nsec) / 1e6;
    };
    const auto t0 = cpu_ms();
    std::size_t got = 0;
    for (int i = 0; i < 2000; ++i) {
        (void)p->first.send(bytes("key"));
        if (auto r = p->second.receive()) got += r->size();
    }
    const auto ms = cpu_ms() - t0;
    std::printf("  2000 packets sent and received in %.1f ms of CPU\n", ms);
    CHECK(got == 2000u);
    CHECK(ms < 60);  // about 5 here; clearing 4 MB each time is several hundred
}

TEST(posted_packets_wait_for_the_flush_and_keep_their_order_and_their_fds) {
    auto p = Channel::pair();
    CHECK(p.has_value());
    if (!p) return;
    int ends[2] = {-1, -1};
    CHECK(::pipe(ends) == 0);
    Fd write_end{ends[1]};
    // Lent, not given: held open by `keep` until sent, whoever else lets go.
    auto keep = std::make_shared<const Fd>(ends[0]);
    const std::weak_ptr<const Fd> held = keep;
    const int lent = keep->get();
    constexpr int kCount = 20;  // more than one system call moves
    for (int i = 0; i < kCount; ++i)
        CHECK(p->first.post(bytes(std::to_string(i)), std::span{&lent, i == 11 ? 1u : 0u}, i == 11 ? keep : nullptr).has_value());
    keep.reset();
    CHECK(!held.expired());
    auto none = p->second.receive();
    CHECK(none && none->empty());

    CHECK(p->first.flush().has_value());
    CHECK(!p->first.wants_write());
    CHECK(held.expired());
    auto got = p->second.receive();
    CHECK(got && got->size() == kCount);
    if (!got || got->size() != kCount) return;
    for (int i = 0; i < kCount; ++i) {
        const auto& packet = (*got)[static_cast<std::size_t>(i)];
        CHECK(packet.bytes == bytes(std::to_string(i)));
        CHECK(packet.fds.size() == (i == 11 ? 1u : 0u));
    }
    char c = 0;
    CHECK(::write(write_end.get(), "x", 1) == 1 && ::read((*got)[11].fds.front().get(), &c, 1) == 1 && c == 'x');
}

TEST(a_full_socket_keeps_what_did_not_fit_in_order) {
    auto p = Channel::pair();
    CHECK(p.has_value());
    if (!p) return;
    const std::string filler(8000, '.');
    int sent = 0;
    while (sent < 5000 && !p->first.wants_write()) CHECK(p->first.send(bytes(std::to_string(sent++) + filler)).has_value());
    CHECK(p->first.wants_write());
    for (int i = 0; i < 10; ++i) CHECK(p->first.post(bytes(std::to_string(sent++) + filler), {}, nullptr).has_value());
    int next = 0;
    for (int turn = 0; turn < 5000 && next < sent; ++turn) {
        auto got = p->second.receive();
        CHECK(got.has_value());
        if (!got) return;
        for (const auto& packet : *got) CHECK(packet.bytes == bytes(std::to_string(next++) + filler));
        CHECK(p->first.flush().has_value());
    }
    CHECK(next == sent);
    CHECK(!p->first.wants_write());
}
