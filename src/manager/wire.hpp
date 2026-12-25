#pragma once
// src/manager/wire.hpp — i4_manager_v1, as the values of manager.hpp.
//
// The session's events become News; Orders become requests. What to do about
// any of it is the Manager's. It owns no loop: whoever has the connection
// dispatches and flushes it.
//
// Tabs and title bars are not drawn yet: they are decorations, which i4d
// accepts and shows to nobody.

#include <functional>
#include <memory>

#include "manager.hpp"

namespace i4::wl {
class Connection;
}

namespace i4::manager {

class Wire {
public:
    /// null: that is not a session's peers' socket. `conn` must outlive it.
    /// `hear` is called while `conn` is dispatched.
    [[nodiscard]] static std::unique_ptr<Wire> attach(wl::Connection& conn, std::function<void(News)> hear);
    ~Wire();
    Wire(const Wire&) = delete;
    Wire& operator=(const Wire&) = delete;

    void carry_out(const Orders& orders);

private:
    struct Impl;
    explicit Wire(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace i4::manager
