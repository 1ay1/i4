// lanes.hpp — a Wayland connection where descriptors cannot travel.
//
// protocols/i4/README.md, "Across a network", is the contract. Messages with
// no fd argument go as they are, on the control lane. A message with one goes
// as a blob record: itself, and the bytes its descriptors would have held.
// The far side makes descriptors of them again, so whoever sends or handles
// a message never knows which way it came.
//
// A record is not ordered against the control lane, and ids are reused, so
// a record says which object it is for by the object's BIRTH: the control
// lane offset, on the side that created the object, just past the message
// that did. Both ends know it without asking.
//
// This file is the bookkeeping both ends share (Connection, server::Client).
// What moves the packets is a Carrier, given from above: this layer knows no
// network.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "fd.hpp"
#include "wire.hpp"

namespace i4::wl {

/// Moves whole packets, in order, without waiting.
class Carrier {
public:
    virtual ~Carrier() = default;
    /// What to watch for readiness.
    [[nodiscard]] virtual int fd() const = 0;
    /// Queue a packet and write what can be written. false: gone.
    virtual bool send(std::vector<std::byte> packet) = 0;
    /// Write what is still queued. false: gone.
    virtual bool flush() = 0;
    [[nodiscard]] virtual bool wants_write() const = 0;
    /// Every whole packet that has arrived. nullopt: gone.
    virtual std::optional<std::vector<std::vector<std::byte>>> receive() = 0;
};

enum class Lane : std::uint8_t { control = 0, blob = 1 };

/// A blob record, its payloads files again.
struct Record {
    std::uint64_t born = 0;
    std::vector<wire::word> messages;  // whole, at least one, all for one object
    std::vector<OwnedFd> files;
    [[nodiscard]] wire::id_t object() const { return messages.front(); }
};

/// The most a record may be, and the most payloads it may have.
constexpr std::size_t kMaxRecord = 96u << 20;
constexpr std::size_t kMaxPayloads = 28;

/// The packet (its lane first) of a record. nullopt: too big, or a
/// descriptor that cannot be read.
[[nodiscard]] std::optional<std::vector<std::byte>> pack_record(std::uint64_t born, std::span<const wire::word> messages,
                                                                std::span<const int> fds);
/// The record in a blob packet, after its lane byte. nullopt: not one.
[[nodiscard]] std::optional<Record> read_record(std::span<const std::byte> bytes);

class Lanes {
public:
    explicit Lanes(std::unique_ptr<Carrier> carrier) : carrier_(std::move(carrier)) {}

    [[nodiscard]] Carrier& carrier() { return *carrier_; }
    [[nodiscard]] const Carrier& carrier() const { return *carrier_; }

    // -- sending, under the endpoint's own send lock ------------------------
    //
    // The endpoint encodes into `out` as for a socket. When a message ends,
    // ended() looks at it: one with descriptors leaves `out` for a record.

    /// The control lane offset just past everything in `out`.
    [[nodiscard]] std::uint64_t offset(const std::vector<wire::word>& out) const {
        return sent_ + out.size() * sizeof(wire::word);
    }
    /// The messages for `object` from here to its next one with a
    /// descriptor travel in that one's record, before it.
    void together(const std::vector<wire::word>& out, wire::id_t object) { gathered_ = Gathered{object, out.size()}; }
    /// The message at `header` is whole. `born` is asked for only if needed.
    template <class Born>
    void ended(std::vector<wire::word>& out, std::vector<int>& fds, std::size_t header, Born born) {
        const wire::id_t object = out[header];
        const bool joins = gathered_ && gathered_->object == object;
        if (!joins) gathered_.reset();
        if (fds.empty()) return;
        record(out, fds, joins ? gathered_->from : header, born(object));
        gathered_.reset();
    }
    /// Everything so far, to the carrier. false: it is gone.
    bool flush(std::vector<wire::word>& out);

    // -- receiving, on the thread that reads --------------------------------

    /// Control bytes dispatched, and the offset just past the message being
    /// dispatched: the birth of what it creates.
    std::uint64_t read = 0, ahead = 0;
    /// Records for objects this end has not yet read the birth of.
    std::vector<Record> kept;
    void keep(Record r);

private:
    struct Gathered {
        wire::id_t object;
        std::size_t from;  // index in `out`
    };
    void record(std::vector<wire::word>& out, std::vector<int>& fds, std::size_t from, std::uint64_t born);
    void control(std::vector<wire::word>& out, std::size_t words);

    std::unique_ptr<Carrier> carrier_;
    std::uint64_t sent_ = 0;  // control bytes that have left `out`
    std::vector<std::vector<std::byte>> queued_;
    std::optional<Gathered> gathered_;
    bool broken_ = false;
};

/// A control packet's words, after its lane byte, onto `in`. false: it does
/// not hold whole words.
[[nodiscard]] bool append_control(std::span<const std::byte> bytes, std::vector<wire::word>& in);

}  // namespace i4::wl
