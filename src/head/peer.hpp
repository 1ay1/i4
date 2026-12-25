#pragma once
// src/head/peer.hpp — i4-head's session, over the four roles
// (protocols/i4/): what the link says and hears, said and heard there.
//
//   link::Up          -> i4_output_v1 and i4_input_device_v1 requests
//   manager::Orders   -> i4_manager_v1 and i4_control_v1 requests
//   what comes back   -> Heard: frames, apps and cursors as link::Down, the
//                        manager's News, and the scene
//
// So the program and the host need not know which of the two carries a
// frame. An interface, because only a machine that can have a session on it
// has an implementation (peer.cpp).

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "../manager/manager.hpp"
#include "../transport/channel.hpp"
#include "i4/base/geom.hpp"
#include "i4/link/protocol.hpp"

namespace i4::head {

/// The session's arrangement, whoever made it: what is shown, lowest first.
struct Scene {
    struct Node {
        wm::WindowId window{};
        Rect<space::Desktop> rect{};
        std::int32_t order = 0;
        bool shown = false;
        std::int32_t border = 0;
        std::uint32_t argb = 0;
        friend bool operator==(const Node&, const Node&) = default;
    };
    std::vector<Node> nodes{};
    friend bool operator==(const Scene&, const Scene&) = default;
};

class Peer {
public:
    /// A frame's memory: held by whoever has this, so it outlives the
    /// buffer it is of.
    using Memory = std::shared_ptr<const std::vector<transport::Fd>>;
    struct Message {
        link::Down message;
        Memory fds{};
    };
    using Heard = std::variant<Message, manager::News, Scene>;

    /// `socket`: a peers' socket of this machine. null: no session there.
    [[nodiscard]] static std::unique_ptr<Peer> connect(const std::string& socket);
    virtual ~Peer() = default;

    [[nodiscard]] virtual int fd() const = 0;
    [[nodiscard]] virtual bool wants_write() const = 0;
    virtual void flush() = 0;
    /// Everything heard since; nullopt: the session is gone.
    [[nodiscard]] virtual std::optional<std::vector<Heard>> receive() = 0;

    /// Input is numbered as it is sent: its number, 0 for anything else.
    virtual std::uint64_t send(const link::Up& message) = 0;
    virtual void carry_out(const manager::Orders& orders) = 0;
    /// The screen is this big. The first makes it exist.
    virtual void resize(Size<space::Desktop> size) = 0;
};

}  // namespace i4::head
