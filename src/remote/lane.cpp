// src/remote/lane.cpp — splice, fragment, order, notice what is missing.
#include "lane.hpp"

#include <algorithm>
#include <cstring>
#include <iterator>

namespace i4::remote {

namespace {

// The lanes (i4/wl/lanes.hpp), and a stream packet of this lane's own.
constexpr std::byte kControl{0}, kBlob{1}, kFrame{2};
// Sections of a datagram.
constexpr std::uint8_t kFragment = 1, kTail = 2, kAck = 3;
constexpr std::size_t kSection = 4;        // kind, 0, length
constexpr std::size_t kFramePacket = 17;   // kFrame, number, after, object, node
constexpr std::size_t kFragmentExtra = 8;  // after, object
constexpr std::size_t kChunk = DatagramLane::kPayload - kSection - kFragmentExtra - FragmentHeader::size;
/// `after`: that frame went on the stream, so it is late and not lost.
constexpr std::uint32_t kOnStream = 1u << 31;

/// Control bytes remembered for repeating. A peer this far behind is
/// waiting for the stream anyway.
constexpr std::size_t kMaxUnacked = 64u << 10;
/// Frames of a node kept behind a gap, and times a gap is reported.
constexpr std::size_t kMaxHeld = 64;
constexpr int kMaxAsks = 5;

void put(DatagramLane::Bytes& to, std::uint64_t v, std::size_t bytes) {
    for (std::size_t i = 0; i < bytes; ++i) to.push_back(static_cast<std::byte>(v >> (8 * i)));
}
std::uint64_t get(const std::byte* p, std::size_t bytes) {
    std::uint64_t v = 0;
    for (std::size_t i = 0; i < bytes; ++i) v |= std::to_integer<std::uint64_t>(p[i]) << (8 * i);
    return v;
}
std::uint32_t get32(const std::byte* p) { return static_cast<std::uint32_t>(get(p, 4)); }

void section(DatagramLane::Bytes& to, std::uint8_t kind, std::size_t length) {
    put(to, kind, 1);
    put(to, 0, 1);
    put(to, length, 2);
}

}  // namespace

// -- sending ---------------------------------------------------------------------

void DatagramLane::control(std::span<const std::byte> messages) {
    sent_ += messages.size();
    if (unacked_.size() + messages.size() > kMaxUnacked) unacked_.clear();
    else unacked_.insert(unacked_.end(), messages.begin(), messages.end());
}

void DatagramLane::record() {
    if (records_.empty() || records_.back() != sent_) records_.push_back(sent_);
}

void DatagramLane::acknowledged(std::uint64_t offset) {
    if (offset <= acked_ || offset > sent_) return;
    acked_ = offset;
    // Nothing past a record is repeated, so what the peer has of that came
    // on the stream, and the record before it.
    while (!records_.empty() && offset > records_.front()) records_.pop_front();
    const auto from = sent_ - unacked_.size();
    if (offset > from) unacked_.erase(unacked_.begin(), unacked_.begin() + static_cast<std::ptrdiff_t>(offset - from));
}

std::span<const std::byte> DatagramLane::tail() const {
    const auto from = sent_ - unacked_.size();
    const auto to = records_.empty() ? sent_ : records_.front();
    if (to <= from) return {};
    auto may = std::span{unacked_}.first(static_cast<std::size_t>(to - from));
    // As many whole messages as fit, beside an ack.
    constexpr std::size_t room = kPayload - (kSection + 8) - (kSection + 8);
    std::size_t n = 0;
    while (may.size() - n >= 8) {
        const std::size_t message = get32(may.data() + n + 4) >> 16;
        if (message < 8 || message > may.size() - n || n + message > room) break;
        n += message;
    }
    return may.first(n);
}

DatagramLane::Bytes DatagramLane::greeting() {
    Bytes out;
    section(out, kAck, 8);
    put(out, have_, 8);
    said_ = have_;
    if (const auto t = tail(); !t.empty()) {
        section(out, kTail, 8 + t.size());
        put(out, sent_ - unacked_.size(), 8);
        out.insert(out.end(), t.begin(), t.end());
    }
    return out;
}

DatagramLane::Sent DatagramLane::frame(std::span<const std::byte> record, const Frame& f) {
    const Node node{f.object, f.node};
    const auto last = last_.find(node);
    // The first of a node to be numbered follows others that were not, on
    // the stream: so does it.
    const bool on_stream = f.sure || record.size() > kLargest || last == last_.end();
    const std::uint32_t number = next_frame_++;
    const std::uint32_t after =
        f.alone || last == last_.end() ? 0 : last->second.number | (last->second.on_stream ? kOnStream : 0);
    last_[node] = {number, on_stream};

    Sent out;
    out.stream.reserve(kFramePacket + (on_stream ? record.size() : 0));
    out.stream.push_back(kFrame);
    put(out.stream, number, 4);
    put(out.stream, after, 4);
    put(out.stream, f.object, 4);
    put(out.stream, f.node, 4);
    if (on_stream) {
        out.stream.insert(out.stream.end(), record.begin(), record.end());
        return out;
    }
    for (const auto& piece : fragment(number, f.node, record, kChunk)) {
        auto& d = out.datagrams.emplace_back();
        d.reserve(kSection + kFragmentExtra + piece.size());
        section(d, kFragment, kFragmentExtra + piece.size());
        put(d, after, 4);
        put(d, f.object, 4);
        d.insert(d.end(), piece.begin(), piece.end());
    }
    return out;
}

// -- receiving -------------------------------------------------------------------

void DatagramLane::splice(std::uint64_t offset, std::span<const std::byte> messages, std::vector<Bytes>& out) {
    // Behind what is here already, or beyond it (the stream will fill that).
    if (offset > have_ || offset + messages.size() <= have_) return;
    const auto fresh = messages.subspan(static_cast<std::size_t>(have_ - offset));
    Bytes packet;
    packet.reserve(1 + fresh.size());
    packet.push_back(kControl);
    packet.insert(packet.end(), fresh.begin(), fresh.end());
    have_ += fresh.size();
    out.push_back(std::move(packet));
}

bool DatagramLane::stream(Bytes packet, Time now, std::vector<Bytes>& out) {
    if (packet.empty()) return false;
    if (packet[0] == kControl) {
        const auto offset = streamed_;
        streamed_ += packet.size() - 1;
        splice(offset, std::span<const std::byte>{packet}.subspan(1), out);
        return true;
    }
    if (packet[0] != kFrame) {  // a record, or nothing of ours: as it came
        out.push_back(std::move(packet));
        return true;
    }
    if (packet.size() < kFramePacket) return false;
    const auto number = get32(&packet[1]), after = get32(&packet[5]);
    auto& chain = chains_[{get32(&packet[9]), get32(&packet[13])}];
    const bool here = packet.size() > kFramePacket;
    heard_of(chain, number, after, here, now);
    if (!here) return true;
    packet.erase(packet.begin(), packet.begin() + (kFramePacket - 1));
    packet[0] = kBlob;
    arrived(chain, number, after, std::move(packet), now, out);
    return true;
}

bool DatagramLane::datagram(std::span<const std::byte> payload, Time now, std::vector<Bytes>& out) {
    while (!payload.empty()) {
        if (payload.size() < kSection) return false;
        const auto kind = std::to_integer<std::uint8_t>(payload[0]);
        const auto length = static_cast<std::size_t>(get(&payload[2], 2));
        payload = payload.subspan(kSection);
        if (length > payload.size()) return false;
        const auto body = payload.first(length);
        payload = payload.subspan(length);
        if (kind == kAck) {
            if (length != 8) return false;
            acknowledged(get(body.data(), 8));
        } else if (kind == kTail) {
            if (length < 8 || length % 4 != 0) return false;
            splice(get(body.data(), 8), body.subspan(8), out);
        } else if (kind == kFragment) {
            if (length < kFragmentExtra + FragmentHeader::size) return false;
            const auto after = get32(body.data()), object = get32(body.data() + 4);
            const auto piece = body.subspan(kFragmentExtra);
            const auto number = get32(piece.data()), node = get32(piece.data() + 4);
            auto& chain = chains_[{object, node}];
            if (number <= chain.newest) continue;  // a copy, or too late
            heard_of(chain, number, after, false, now);
            chain.since = now;  // still arriving
            if (auto whole = fragments_.add(piece)) {
                Bytes packet;
                packet.reserve(1 + whole->bytes.size());
                packet.push_back(kBlob);
                packet.insert(packet.end(), whole->bytes.begin(), whole->bytes.end());
                arrived(chain, number, after, std::move(packet), now, out);
            }
            (void)fragments_.expire(kMaxHeld);  // what it holds is bounded; losses are found here
        }  // any other: from a later version
    }
    return true;
}

void DatagramLane::heard_of(Chain& c, std::uint32_t number, std::uint32_t after, bool number_on_stream, Time now) {
    const auto before = after & ~kOnStream;
    c.known = std::max({c.known, number, before});
    if (number_on_stream) c.on_stream = std::max(c.on_stream, number);
    if (after & kOnStream) c.on_stream = std::max(c.on_stream, before);
    if (c.known > c.newest && !c.since) c.since = now;
}

void DatagramLane::arrived(Chain& c, std::uint32_t number, std::uint32_t after, Bytes packet, Time now, std::vector<Bytes>& out) {
    if (number <= c.newest) return;
    if (c.held.size() >= kMaxHeld) c.held.erase(c.held.begin());
    c.held.insert_or_assign(number, Chain::Held{after & ~kOnStream, std::move(packet)});
    const auto before = c.newest;
    for (auto it = c.held.begin(); it != c.held.end();) {
        if (it->second.after != 0 && it->second.after != c.newest) {
            ++it;
            continue;
        }
        c.newest = it->first;
        out.push_back(std::move(it->second.packet));
        it = c.held.erase(c.held.begin(), std::next(it));
    }
    if (c.newest == before) return;
    c.asks = 0;
    c.asked.reset();
    c.since.reset();
    if (c.known > c.newest) c.since = now;
}

std::vector<DatagramLane::Lost> DatagramLane::overdue(Time now) {
    std::vector<Lost> out;
    for (auto& [node, c] : chains_) {
        if (!c.missing() || !c.since || now - *c.since < kQuiet) continue;
        if (c.asked && now - *c.asked < kAgain * (1 << (c.asks - 1))) continue;
        if (c.asks == kMaxAsks) {
            // Nobody answers: the node is gone, or shown to somebody else.
            c.newest = c.known;
            c.held.clear();
            c.asks = 0;
            c.asked.reset();
            c.since.reset();
            continue;
        }
        ++c.asks;
        c.asked = now;
        out.push_back({node.first, node.second});
    }
    return out;
}

bool DatagramLane::gap() const {
    return std::ranges::any_of(chains_, [](const auto& c) { return c.second.missing(); });
}

}  // namespace i4::remote
