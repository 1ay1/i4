#pragma once
// src/remote/lane.hpp — the datagram lane beside a stream, as bytes.
//
// protocols/i4/README.md, "The datagram lane", is the contract. One of these
// at each end of a peer's connection. The stream (TCP) carries every control
// byte and can carry everything; datagrams only get there first:
//
//   control  what the peer has not acknowledged is repeated in datagrams (the
//            tail), and spliced in by offset: a lost packet does not hold up
//            the ones after it
//   frames   go in fragments with parity (frames.hpp), and are not sent
//            again. Each says which frame of its node it builds on, so a gap
//            is never drawn over: what follows it waits, and after a while
//            is reported, for the peer to ask for one that stands alone
//
// Pure: no sockets, no keys, no clock (transport/carrier.hpp has those), so
// tests/test_lane.cpp loses, repeats and reorders what it likes.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "frames.hpp"

namespace i4::remote {

class DatagramLane {
public:
    using Bytes = std::vector<std::byte>;
    using Time = std::chrono::steady_clock::time_point;

    /// What a datagram's payload may be: 1200 bytes on the wire, less the seal.
    static constexpr std::size_t kPayload = 1200 - 32;
    /// A larger record goes on the stream: with its parity, this is about
    /// what a socket holds that was given no more than the usual room.
    static constexpr std::size_t kLargest = 128u << 10;
    /// A gap this old, with nothing of it still arriving, is a loss. (Wi-Fi
    /// stalls for tens of ms, and what it held then comes.)
    static constexpr std::chrono::milliseconds kQuiet{25};
    /// A loss is reported again after this long, then twice as long, ...
    static constexpr std::chrono::milliseconds kAgain{250};

    // -- sending ---------------------------------------------------------------

    /// Control bytes went on the stream: whole Wayland messages.
    void control(std::span<const std::byte> messages);
    /// A blob record went on the stream. Control bytes after it are not
    /// repeated in datagrams until the peer has it: they may depend on it.
    void record();

    struct Frame {
        std::uint32_t object;  // the output it is for
        std::uint32_t node;
        bool alone;  // needs no earlier frame
        bool sure;   // must arrive: on the stream
    };
    struct Sent {
        Bytes stream;                  // a packet, always: the frame, or that there is one
        std::vector<Bytes> datagrams;  // payloads
    };
    /// Send a blob record (without its lane byte) that holds a frame.
    [[nodiscard]] Sent frame(std::span<const std::byte> record, const Frame& f);

    /// A payload that says how far this end has read, and repeats what the
    /// peer is not known to have.
    [[nodiscard]] Bytes greeting();
    /// The peer has not been told how far this end has read.
    [[nodiscard]] bool unsaid() const { return have_ != said_; }
    /// There is something to repeat.
    [[nodiscard]] bool owes() const { return !tail().empty(); }

    // -- receiving -------------------------------------------------------------
    //
    // Both append to `out` the packets (lane byte first) now to be read, in
    // order. false: not of this protocol.

    bool stream(Bytes packet, Time now, std::vector<Bytes>& out);
    bool datagram(std::span<const std::byte> payload, Time now, std::vector<Bytes>& out);

    /// Frames of `node`, on output `object`, are missing and those after
    /// them wait: ask for one that stands alone.
    struct Lost {
        std::uint32_t object, node;
        friend bool operator==(const Lost&, const Lost&) = default;
    };
    [[nodiscard]] std::vector<Lost> overdue(Time now);
    /// Something is missing: ask overdue() again soon.
    [[nodiscard]] bool gap() const;

private:
    using Node = std::pair<std::uint32_t, std::uint32_t>;  // object, node

    // sending
    [[nodiscard]] std::span<const std::byte> tail() const;
    void acknowledged(std::uint64_t offset);
    std::uint64_t sent_ = 0;   // control bytes given to the stream
    std::uint64_t acked_ = 0;  // of them, those the peer has
    Bytes unacked_;            // the last of them: up to sent_
    std::deque<std::uint64_t> records_;  // where in them records went that the peer may not have
    std::uint32_t next_frame_ = 1;
    struct Last {
        std::uint32_t number;
        bool on_stream;
    };
    std::map<Node, Last> last_;

    // receiving
    struct Chain {
        std::uint32_t newest = 0;     // passed on
        std::uint32_t known = 0;      // heard of
        std::uint32_t on_stream = 0;  // heard of, and sure to come
        struct Held {
            std::uint32_t after;
            Bytes packet;
        };
        std::map<std::uint32_t, Held> held;
        std::optional<Time> since, asked;
        int asks = 0;
        [[nodiscard]] bool missing() const { return known > newest && on_stream <= newest; }
    };
    void heard_of(Chain& c, std::uint32_t number, std::uint32_t after, bool number_on_stream, Time now);
    void arrived(Chain& c, std::uint32_t number, std::uint32_t after, Bytes packet, Time now, std::vector<Bytes>& out);
    void splice(std::uint64_t offset, std::span<const std::byte> messages, std::vector<Bytes>& out);
    std::uint64_t streamed_ = 0;  // control bytes the stream has brought
    std::uint64_t have_ = 0;      // ... or anything has
    std::uint64_t said_ = 0;      // the last have_ told to the peer
    Reassembly fragments_;
    std::map<Node, Chain> chains_;
};

}  // namespace i4::remote
