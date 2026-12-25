#pragma once
// src/transport/carrier.hpp — a network link, carrying a Wayland connection's lanes.
//
// The stream is a Channel (TCP, sealed). Beside it, once the two ends have
// heard each other over UDP on the same port, the datagram lane
// (remote/lane.hpp): control bytes are repeated there and frames go there.
// Without UDP everything goes on the stream and nobody is told.
//
// Its own header, and not channel.hpp's: channels build where i4's Wayland
// layer does not (a head on another OS).

#include <chrono>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "../remote/lane.hpp"
#include "channel.hpp"
#include "datagram.hpp"
#include "i4/wl/lanes.hpp"

namespace i4::transport {

class NetworkCarrier final : public wl::Carrier {
public:
    /// The server's end of an accepted link. Its datagrams come and go on
    /// `socket`, which all of them share and which outlives them; null:
    /// there is none. Whoever reads the socket asks heard().
    NetworkCarrier(Channel channel, DatagramSocket* socket) : channel_(std::move(channel)), shared_(socket) {}
    /// The other end: connected, its own socket for datagrams included.
    [[nodiscard]] static std::expected<std::unique_ptr<NetworkCarrier>, ChannelError> connect(const std::string& address,
                                                                                              const Key& key);

    [[nodiscard]] int fd() const override { return wait_ ? wait_.get() : channel_.fd(); }
    [[nodiscard]] int stream_fd() const override { return channel_.fd(); }
    bool send(std::vector<std::byte> packet) override;
    bool send_frame(std::vector<std::byte> packet, wl::wire::id_t object, const wl::FrameHint& hint) override;
    bool flush() override;
    [[nodiscard]] bool wants_write() const override { return channel_.wants_write(); }
    [[nodiscard]] bool writes_itself() const override { return bool{wait_}; }
    std::optional<std::vector<std::vector<std::byte>>> receive() override;

    /// A datagram from the shared socket. true: it was for this link, and
    /// receive() may have something.
    bool heard(std::span<const std::byte> datagram, const DatagramSocket::Peer& from);

    /// Frames given up on since last asked: their nodes need a refresh.
    [[nodiscard]] std::vector<remote::DatagramLane::Lost> lost() { return std::exchange(lost_, {}); }
    /// Records that came by datagram.
    [[nodiscard]] std::uint64_t by_datagram() const { return by_datagram_; }
    /// This end can use them (whether they get through is another matter).
    [[nodiscard]] bool datagrams() const { return own_ || shared_; }
    /// For a test: as if every datagram to this end were lost.
    void deafen(bool deaf) { deaf_ = deaf; }

private:
    using Clock = std::chrono::steady_clock;
    DatagramSession* session();
    void put(std::span<const std::byte> payload);
    void greet(int copies);
    void take(std::span<const std::byte> payload);
    bool set_timer(std::chrono::milliseconds every);
    bool settle(bool ok);

    Channel channel_;
    DatagramSocket* shared_ = nullptr;
    std::optional<DatagramSocket> own_;
    std::optional<DatagramSession> session_;
    std::optional<DatagramSocket::Peer> peer_;  // the server's: where the other end is
    /// The connecting end waits for the stream, its datagrams and a clock as
    /// one descriptor.
    Fd wait_, timer_;
    std::chrono::milliseconds every_{0};
    remote::DatagramLane lane_;
    std::vector<std::vector<std::byte>> arrived_;
    std::vector<remote::DatagramLane::Lost> lost_;
    Clock::time_point greeted_{};
    std::uint64_t by_datagram_ = 0;
    bool told_ = false;  // control bytes were sent since the last greeting
    bool deaf_ = false;
    bool writing_ = false;  // wait_ watches for room on the stream
};

}  // namespace i4::transport
