#pragma once
// src/transport/carrier.hpp — a Channel, carrying a Wayland connection's lanes.
//
// Its own header, and not channel.hpp's: channels build where i4's Wayland
// layer does not (a head on another OS).

#include <optional>
#include <utility>
#include <vector>

#include "channel.hpp"
#include "i4/wl/lanes.hpp"

namespace i4::transport {

class ChannelCarrier final : public wl::Carrier {
public:
    explicit ChannelCarrier(Channel channel) : channel_(std::move(channel)) {}

    [[nodiscard]] int fd() const override { return channel_.fd(); }
    bool send(std::vector<std::byte> packet) override { return channel_.send(std::move(packet)).has_value(); }
    bool flush() override { return channel_.flush().has_value(); }
    [[nodiscard]] bool wants_write() const override { return channel_.wants_write(); }
    std::optional<std::vector<std::vector<std::byte>>> receive() override {
        auto got = channel_.receive();
        if (!got) return std::nullopt;
        std::vector<std::vector<std::byte>> out;
        out.reserve(got->size());
        for (auto& p : *got) out.push_back(std::move(p.bytes));
        return out;
    }

private:
    Channel channel_;
};

}  // namespace i4::transport
