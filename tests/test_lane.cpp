// tests/test_lane.cpp — the datagram lane, with the network misbehaving.
#include "check.hpp"

#include <algorithm>
#include <random>

#include "remote/lane.hpp"

using namespace i4;
using Lane = remote::DatagramLane;
using Bytes = Lane::Bytes;
using namespace std::chrono_literals;

namespace {

const Lane::Time t0{};

/// One Wayland message of `size` bytes for object 7, filled with `n`.
Bytes message(std::uint32_t n, std::size_t size = 12) {
    Bytes out(size, static_cast<std::byte>(n));
    const std::uint32_t head[2] = {7, static_cast<std::uint32_t>(size << 16)};
    for (std::size_t i = 0; i < 8; ++i) out[i] = static_cast<std::byte>(head[i / 4] >> (8 * (i % 4)));
    return out;
}

Bytes packet(std::uint8_t lane, const Bytes& rest) {
    Bytes out{static_cast<std::byte>(lane)};
    out.insert(out.end(), rest.begin(), rest.end());
    return out;
}

Bytes noise(std::size_t n, std::uint32_t seed) {
    std::mt19937 r{seed};
    Bytes out(n);
    for (auto& b : out) b = static_cast<std::byte>(r());
    return out;
}

/// The control bytes among `packets`.
Bytes control(const std::vector<Bytes>& packets) {
    Bytes out;
    for (const auto& p : packets)
        if (p[0] == std::byte{0}) out.insert(out.end(), p.begin() + 1, p.end());
    return out;
}

/// A lane whose node 3 of output 9 has had its first frame, and so sends the
/// next by datagram; and the far end, which has it too.
struct Pair {
    Lane from, to;
    std::vector<Bytes> out;
    Pair() {
        const auto first = send(noise(100, 0), true);
        CHECK(first.datagrams.empty());  // it follows frames that were not numbered
        CHECK(to.stream(first.stream, t0, out) && out.size() == 1u);
        out.clear();
    }
    Lane::Sent send(const Bytes& record, bool alone = false, bool sure = false) { return from.frame(record, {9, 3, alone, sure}); }
    void all(const Lane::Sent& s, Lane::Time now = t0) {
        for (const auto& d : s.datagrams) CHECK(to.datagram(d, now, out));
    }
};

}  // namespace

TEST(control_bytes_arrive_once_whichever_way_comes_first) {
    Lane a, b;
    std::vector<Bytes> out;
    const auto one = message(1), two = message(2);
    a.control(one);
    CHECK(a.owes());
    CHECK(b.datagram(a.greeting(), t0, out));
    CHECK(control(out) == one && b.unsaid());
    a.control(two);
    CHECK(b.datagram(a.greeting(), t0, out));  // both, of which one is new
    CHECK(b.stream(packet(0, one), t0, out) && b.stream(packet(0, two), t0, out));
    auto both = one;
    both.insert(both.end(), two.begin(), two.end());
    CHECK(control(out) == both && out.size() == 2u);
    // Told so, there is nothing left to repeat.
    CHECK(a.datagram(b.greeting(), t0, out) && !a.owes() && !b.unsaid());
}

TEST(a_tail_beyond_what_is_here_waits_for_the_stream) {
    Lane a, b;
    std::vector<Bytes> out;
    const auto big = message(1, 4096), small = message(2);  // the first fits no datagram
    a.control(big);
    a.control(small);
    CHECK(!a.owes());
    CHECK(b.stream(packet(0, big), t0, out));
    CHECK(a.datagram(b.greeting(), t0, out) && a.owes());
    out.clear();
    CHECK(b.datagram(a.greeting(), t0, out) && control(out) == small);
}

TEST(a_tail_that_starts_past_what_is_here_is_not_spliced_in) {
    Lane a, b;
    std::vector<Bytes> out;
    Bytes said;
    // More than is remembered for repeating, and then one that is.
    for (std::uint32_t i = 0; i < 17; ++i) {
        const auto m = message(i, 4096);
        said.insert(said.end(), m.begin(), m.end());
        a.control(m);
    }
    CHECK(!a.owes());
    Lane c;
    c.control(said);  // at once: none of it is remembered
    const auto last = message(99);
    c.control(last);
    CHECK(c.owes());
    CHECK(b.datagram(c.greeting(), t0, out) && out.empty());
    CHECK(b.stream(packet(0, said), t0, out) && b.datagram(c.greeting(), t0, out));
    said.insert(said.end(), last.begin(), last.end());
    CHECK(control(out) == said);
}

TEST(nothing_overtakes_a_record_on_the_stream) {
    Lane a, b;
    std::vector<Bytes> out;
    const auto one = message(1), two = message(2), three = message(3);
    a.control(one);
    a.record();  // a keymap, say
    a.control(two);
    CHECK(b.datagram(a.greeting(), t0, out) && control(out) == one);  // and not two
    CHECK(b.stream(packet(0, one), t0, out) && b.stream(packet(1, noise(20, 1)), t0, out) && b.stream(packet(0, two), t0, out));
    CHECK(out.size() == 3u && out[1][0] == std::byte{1});
    CHECK(a.datagram(b.greeting(), t0, out));
    a.control(three);  // the peer has the record: datagrams may lead again
    out.clear();
    CHECK(b.datagram(a.greeting(), t0, out) && control(out) == three);
}

TEST(a_frame_goes_by_datagram_and_only_its_number_on_the_stream) {
    Pair p;
    const auto record = noise(30000, 2);
    const auto s = p.send(record);
    CHECK(s.stream.size() < 20u && s.datagrams.size() > 27u);
    for (const auto& d : s.datagrams) CHECK(d.size() <= Lane::kPayload);
    p.all(s);
    CHECK(p.out.size() == 1u && p.out[0] == packet(1, record));
    CHECK(p.to.stream(s.stream, t0, p.out) && p.out.size() == 1u && !p.to.gap());
}

TEST(a_frame_that_builds_on_one_still_on_its_way_waits_for_it) {
    Pair p;
    const auto a = noise(400, 1), b = noise(400, 2);
    const auto sa = p.send(a), sb = p.send(b);
    p.all(sb);
    CHECK(p.out.empty() && p.to.gap() && p.to.overdue(t0 + 10ms).empty());
    p.all(sa);
    CHECK(p.out.size() == 2u && p.out[0] == packet(1, a) && p.out[1] == packet(1, b) && !p.to.gap());
}

TEST(a_frame_lost_whole_is_known_from_the_stream_alone) {
    Pair p;
    const auto s = p.send(noise(400, 1));  // no datagram of it arrives, and no frame follows
    CHECK(p.to.stream(s.stream, t0, p.out) && p.out.empty());
    CHECK(p.to.overdue(t0 + 24ms).empty());
    CHECK(p.to.overdue(t0 + 25ms) == (std::vector<Lane::Lost>{{9, 3}}));
    CHECK(p.to.overdue(t0 + 100ms).empty());  // asked already
    CHECK(p.to.overdue(t0 + 280ms).size() == 1u);
    // The answer stands alone, on the stream; the late frame is not drawn over it.
    const auto whole = noise(500, 2);
    CHECK(p.to.stream(p.send(whole, true, true).stream, t0 + 300ms, p.out));
    p.all(s, t0 + 301ms);
    CHECK(p.out.size() == 1u && p.out[0] == packet(1, whole) && !p.to.gap());
}

TEST(what_the_stream_still_carries_is_not_lost) {
    Pair p;
    const auto big = noise(Lane::kLargest + 1, 1), next = noise(100, 2);
    const auto sb = p.send(big, true), sn = p.send(next);
    CHECK(sb.datagrams.empty());
    p.all(sn);  // overtakes it
    CHECK(p.out.empty() && p.to.overdue(t0 + 10s).empty());
    CHECK(p.to.stream(sb.stream, t0 + 10s, p.out) && p.out.size() == 2u && p.out[1] == packet(1, next));
}

TEST(a_loss_nobody_answers_is_not_asked_about_forever) {
    Pair p;
    CHECK(p.to.stream(p.send(noise(400, 1)).stream, t0, p.out));
    std::size_t asked = 0;
    for (auto t = 0ms; t < 60s; t += 5ms) asked += p.to.overdue(t0 + t).size();
    CHECK(asked == 5u && !p.to.gap());
}

TEST(malformed_payloads_are_refused) {
    Lane l;
    std::vector<Bytes> out;
    CHECK(!l.datagram(Bytes(3), t0, out));
    CHECK(!l.datagram(Bytes{std::byte{3}, std::byte{0}, std::byte{200}, std::byte{0}}, t0, out));
    CHECK(!l.datagram(Bytes{std::byte{1}, std::byte{0}, std::byte{1}, std::byte{0}, std::byte{0}}, t0, out));
    CHECK(!l.stream({}, t0, out) && !l.stream(Bytes(5, std::byte{2}), t0, out));
    CHECK(l.datagram(Bytes{std::byte{99}, std::byte{0}, std::byte{0}, std::byte{0}}, t0, out) && out.empty());
}

// A thousand frames of three nodes and as many messages, with a fifth of the
// datagrams lost, some twice, all out of order, and the stream 60 ms behind.
TEST(under_heavy_loss_every_byte_is_in_order_and_no_frame_is_drawn_on_the_wrong_one) {
    for (std::uint32_t seed = 1; seed <= 20; ++seed) {
        std::mt19937 r{seed};
        Lane a, b;
        struct Travelling {
            Lane::Time at;
            bool stream, back;
            Bytes bytes;
        };
        std::vector<Travelling> air;
        std::map<std::uint32_t, std::uint32_t> made, shown;  // by node: the newest frame
        std::map<std::uint32_t, bool> refresh;
        Bytes said, heard;
        std::size_t by_datagram = 0;
        // A record here: node, its number, the number it was drawn on (0: none).
        const auto frame = [&](Lane::Time now, std::uint32_t node) {
            const bool alone = refresh[node] || made[node] == 0;
            const auto n = made[node] + 1;
            Bytes record = noise(12 + r() % 6000, n);
            const std::uint32_t head[3] = {node, n, alone ? 0 : made[node]};
            for (std::size_t i = 0; i < 12; ++i) record[i] = static_cast<std::byte>(head[i / 4] >> (8 * (i % 4)));
            const auto s = a.frame(record, {9, node, alone, refresh[node]});
            made[node] = n;
            refresh[node] = false;
            air.push_back({now + 60ms, true, false, s.stream});
            for (const auto& d : s.datagrams)
                for (int copy = r() % 10 == 0 ? 2 : 1; copy > 0; --copy)
                    if (r() % 5 != 0) air.push_back({now + std::chrono::milliseconds(r() % 15), false, false, d}), ++by_datagram;
        };
        auto now = t0;
        for (int step = 0; step < 3000; ++step, now += 1ms) {
            if (step < 2000 && step % 2 == 0) {
                const auto m = message(static_cast<std::uint32_t>(step), 12 + 4 * (r() % 8));
                said.insert(said.end(), m.begin(), m.end());
                a.control(m);
                air.push_back({now + 60ms, true, false, packet(0, m)});
                if (r() % 5 != 0) air.push_back({now + std::chrono::milliseconds(r() % 15), false, false, a.greeting()});
                frame(now, static_cast<std::uint32_t>(1 + r() % 3));
            }
            if (step % 10 == 0 && r() % 5 != 0) air.push_back({now + 5ms, false, true, b.greeting()});
            std::vector<Bytes> out;
            for (std::size_t i = 0; i < air.size();) {
                if (air[i].at > now) {
                    ++i;
                    continue;
                }
                const auto t = std::move(air[i]);
                air.erase(air.begin() + static_cast<std::ptrdiff_t>(i));
                std::vector<Bytes> none;
                CHECK(t.back ? a.datagram(t.bytes, now, none) : t.stream ? b.stream(t.bytes, now, out) : b.datagram(t.bytes, now, out));
            }
            for (const auto& p : out) {
                if (p[0] == std::byte{0}) {
                    heard.insert(heard.end(), p.begin() + 1, p.end());
                    continue;
                }
                std::uint32_t head[3] = {};
                for (std::size_t i = 0; i < 12; ++i) head[i / 4] |= std::to_integer<std::uint32_t>(p[1 + i]) << (8 * (i % 4));
                CHECK(head[1] > shown[head[0]]);
                CHECK(head[2] == 0 || head[2] == shown[head[0]]);
                shown[head[0]] = head[1];
            }
            for (const auto& l : b.overdue(now)) refresh[l.node] = true, frame(now, l.node);
        }
        CHECK(heard == said);
        CHECK(shown == made);  // the last of each is on screen
        CHECK(by_datagram > 1000u);
    }
}
