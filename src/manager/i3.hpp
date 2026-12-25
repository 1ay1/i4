#pragma once
// src/manager/i3.hpp — i3 as a window manager peer.
//
// The wm layer (tree, commands, arrange) on one side, i4_manager_v1 on the
// other (protocols/i4/i4-manager-v1.xml). It keeps the wm::State, answers
// chords and messages with commits, and writes the tree to the session's
// properties, so that the next one of these to manage, in this process or
// another, goes on from it.
//
// It owns no loop: whoever has the connection dispatches and flushes it.

#include <memory>
#include <optional>

#include "i4/wm/bindings.hpp"
#include "i4/wm/state.hpp"

namespace i4::wl {
class Connection;
}

namespace i4::manager {

struct Options {
    wm::Bindings bindings;
    wm::Settings settings{};
    /// Take the session from whoever manages it now ("i3 --replace").
    /// Otherwise wait until nobody does.
    bool replace = false;
};

class I3 {
public:
    /// null: that is not a session's peers' socket. `conn` must outlive it.
    [[nodiscard]] static std::unique_ptr<I3> attach(wl::Connection& conn, Options options);
    ~I3();
    I3(const I3&) = delete;
    I3& operator=(const I3&) = delete;

    /// false: somebody else does. nullopt: not settled yet.
    [[nodiscard]] std::optional<bool> manages() const;

private:
    struct Impl;
    explicit I3(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace i4::manager
