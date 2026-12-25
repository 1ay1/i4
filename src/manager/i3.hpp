#pragma once
// src/manager/i3.hpp — i3 as a window manager peer, whole: a Manager
// (manager.hpp) on a Wire (wire.hpp). What i4-wm is.
//
// It owns no loop: whoever has the connection dispatches and flushes it.

#include <memory>
#include <optional>
#include <utility>

#include "manager.hpp"
#include "wire.hpp"

namespace i4::manager {

class I3 {
public:
    /// null: that is not a session's peers' socket. `conn` must outlive it.
    [[nodiscard]] static std::unique_ptr<I3> attach(wl::Connection& conn, Options options) {
        std::unique_ptr<I3> i3(new I3(std::move(options)));
        i3->wire_ = Wire::attach(conn, [it = i3.get()](News news) { it->wire_->carry_out(it->manager_.hear(std::move(news))); });
        return i3->wire_ ? std::move(i3) : nullptr;
    }
    I3(const I3&) = delete;
    I3& operator=(const I3&) = delete;

    /// false: somebody else does. nullopt: not settled yet.
    [[nodiscard]] std::optional<bool> manages() const { return manager_.manages(); }

private:
    explicit I3(Options options) : manager_(std::move(options)) {}
    Manager manager_;
    std::unique_ptr<Wire> wire_{};
};

}  // namespace i4::manager
