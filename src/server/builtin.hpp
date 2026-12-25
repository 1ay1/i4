#pragma once
// src/server/builtin.hpp — the window manager inside i4d, speaking as a peer
// would.
//
// It is what manages until one on the peers' socket does, and what i4-head
// is a replica of while it still speaks the older link. What it decides
// leaves here only as the sayings of a commit.

#include <vector>

#include "i4/wm/state.hpp"
#include "manage.hpp"

namespace i4::server {

/// All that wm::arrange makes of `state`, as one commit.
[[nodiscard]] std::vector<Saying> arranged(const wm::State& state);

}  // namespace i4::server
