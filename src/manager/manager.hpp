#pragma once
// src/manager/manager.hpp — who manages the session, and i3 when it is us.
//
//   News (what the session says)  --hear()-->  Orders (what to tell it)
//   a chord typed here            --act()--->  Orders
//
// A Brain (brain.hpp) and the rules around it: claim a session nobody
// manages; wait while somebody else does; take it over when somebody here
// gives a command. Pure, like the Brain: i4-wm (i3.hpp) and i4-head run the
// same one, over the same Wire (wire.hpp).

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "brain.hpp"
#include "i4/wm/bindings.hpp"

namespace i4::manager {

/// Who manages: i4_manager_v1.holder.
enum class Holder : std::uint8_t { none, you, other };

namespace news {
struct Held { Holder by; };
/// A batch of facts, whole. The first is all there is.
struct Batch { Facts facts; };
/// Somebody clicked in this window.
struct Interacted { std::uint32_t window; };
/// A chord bound with order::Bind, typed at another head.
struct Chord { std::uint32_t asked, id; bool pressed; };
struct Message { std::uint32_t asked; std::string name, body; };
}  // namespace news
using News = std::variant<news::Held, news::Batch, news::Interacted, news::Chord, news::Message>;

struct Options {
    wm::Bindings bindings{};
    wm::Settings settings{};
    /// Take the session from whoever manages it now ("i3 --replace").
    /// Otherwise wait until nobody does.
    bool replace = false;
    /// false: never manage, only listen.
    bool claims = true;
};

class Manager {
public:
    explicit Manager(Options options = {}) : options_(std::move(options)), brain_(options_.settings) {}

    [[nodiscard]] Orders hear(News news);

    /// Do this for somebody who is here. If another manages, the session is
    /// taken over first, and this done once it is ours. Nothing without
    /// Options::claims.
    ///
    /// Lost, if another has just taken over and we have not heard yet: the
    /// session ignores a commit that is no longer ours to make. Not done
    /// again when we do hear, for part of it (an exec) may have been.
    [[nodiscard]] Orders act(wm::Event event);

    /// The session has said all there is, once.
    [[nodiscard]] bool attached() const { return attached_; }
    [[nodiscard]] bool mine() const { return attached_ && holder_ == Holder::you; }
    /// false: somebody else does. nullopt: not settled yet.
    [[nodiscard]] std::optional<bool> manages() const;

    [[nodiscard]] const Brain& brain() const { return brain_; }
    [[nodiscard]] const Options& options() const { return options_; }

private:
    [[nodiscard]] Orders claim(bool replace);
    [[nodiscard]] Orders take_over();

    Options options_;
    Brain brain_;
    Holder holder_ = Holder::none;
    bool attached_ = false;
    /// A claim was sent and not answered.
    bool claiming_ = false;
    /// Asked for here while another manages.
    std::vector<wm::Event> waiting_{};
};

}  // namespace i4::manager
