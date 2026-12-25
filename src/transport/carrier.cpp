// src/transport/carrier.cpp — the sockets and the clock of a network link.
#include "carrier.hpp"

#include <algorithm>
#include <cstdlib>

#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <unistd.h>

namespace i4::transport {

namespace {

using namespace std::chrono_literals;

/// The connecting end says something this often, for address mappings and
/// for Wi-Fi: a radio that sends nothing dozes, and its access point keeps
/// only the first few datagrams of a burst.
constexpr auto kHello = 50ms;
/// ... and looks this often while a frame is missing.
constexpr auto kLook = 5ms;
/// Unacknowledged bytes are not repeated sooner than this.
constexpr auto kRepeat = 20ms;

/// For testing: this fraction of what is sent is lost.
bool dropped() {
    static const double fraction = [] {
        const char* d = std::getenv("I4_UDP_DROP");
        return d ? std::atof(d) : 0.0;
    }();
    return fraction > 0 && static_cast<double>(::random() % 10000) < fraction * 10000;
}

}  // namespace

std::expected<std::unique_ptr<NetworkCarrier>, ChannelError> NetworkCarrier::connect(const std::string& address, const Key& key) {
    auto channel = Channel::connect(address, &key);
    if (!channel) return std::unexpected(channel.error());
    auto c = std::make_unique<NetworkCarrier>(std::move(*channel), nullptr);
    Fd wait{::epoll_create1(EPOLL_CLOEXEC)}, timer{::timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK)};
    if (!wait || !timer) return c;
    const auto watch = [&](int fd) {
        epoll_event e{};
        e.events = EPOLLIN;
        e.data.fd = fd;
        return ::epoll_ctl(wait.get(), EPOLL_CTL_ADD, fd, &e) == 0;
    };
    if (!watch(c->channel_.fd()) || !watch(timer.get())) return c;
    c->wait_ = std::move(wait);
    c->timer_ = std::move(timer);
    if (std::getenv("I4_TCP_ONLY") != nullptr) return c;
    auto socket = DatagramSocket::connect(address);
    // Without one the stream does.
    epoll_event e{};
    e.events = EPOLLIN;
    if (!socket || ::epoll_ctl(c->wait_.get(), EPOLL_CTL_ADD, socket->fd(), &e) != 0) return c;
    if (!c->set_timer(kHello)) return c;
    c->own_ = std::move(*socket);
    c->greet(2);
    return c;
}

/// After anything was written: be woken for the rest once there is room.
bool NetworkCarrier::settle(bool ok) {
    const bool want = channel_.wants_write();
    if (ok && wait_ && want != writing_) {
        epoll_event e{};
        e.events = want ? EPOLLIN | EPOLLOUT : EPOLLIN;
        if (::epoll_ctl(wait_.get(), EPOLL_CTL_MOD, channel_.fd(), &e) != 0) return false;
        writing_ = want;
    }
    return ok;
}

bool NetworkCarrier::set_timer(std::chrono::milliseconds every) {
    if (every == every_) return true;
    itimerspec t{};
    t.it_interval.tv_nsec = t.it_value.tv_nsec = std::chrono::nanoseconds(every).count();
    if (::timerfd_settime(timer_.get(), 0, &t, nullptr) != 0) return false;
    every_ = every;
    return true;
}

DatagramSession* NetworkCarrier::session() {
    if (!session_ && (shared_ || own_))
        if (const auto keys = channel_.datagram_keys()) session_.emplace(keys->first, keys->second);
    return session_ ? &*session_ : nullptr;
}

void NetworkCarrier::put(std::span<const std::byte> payload) {
    // A datagram there is no room for is a lost one.
    if (dropped()) return;
    const auto d = session_->seal(payload);
    if (own_) (void)own_->send(d);
    else if (peer_) (void)shared_->send(d, &*peer_);
}

void NetworkCarrier::greet(int copies) {
    if (!session() || !(own_ || peer_)) return;
    greeted_ = Clock::now();
    const auto payload = lane_.greeting();
    for (; copies > 0; --copies) put(payload);
}

bool NetworkCarrier::send(std::vector<std::byte> packet) {
    if (packet.empty()) return true;
    if (packet[0] == static_cast<std::byte>(wl::Lane::control)) {
        lane_.control(std::span<const std::byte>{packet}.subspan(1));
        told_ = true;
    } else {
        lane_.record();
    }
    return settle(channel_.send(std::move(packet)).has_value());
}

bool NetworkCarrier::send_frame(std::vector<std::byte> packet, wl::wire::id_t object, const wl::FrameHint& hint) {
    if (packet.empty() || !session() || !(own_ || peer_)) return send(std::move(packet));
    const auto sent = lane_.frame(std::span<const std::byte>{packet}.subspan(1), {object, hint.node, hint.alone, hint.sure});
    for (const auto& d : sent.datagrams) put(d);
    return settle(channel_.send(sent.stream).has_value());
}

bool NetworkCarrier::flush() {
    // The datagram first: it is the one meant to get there first. Twice, for
    // a key alone has nothing after it that would repeat it soon.
    if (std::exchange(told_, false) && lane_.owes()) greet(2);
    return settle(channel_.flush().has_value());
}

void NetworkCarrier::take(std::span<const std::byte> payload) {
    const auto before = arrived_.size();
    // Sealed by the peer, so what is malformed is a bug there: not heard.
    (void)lane_.datagram(payload, Clock::now(), arrived_);
    for (auto i = before; i < arrived_.size(); ++i) by_datagram_ += arrived_[i][0] == static_cast<std::byte>(wl::Lane::blob);
    if (lane_.unsaid() || (lane_.owes() && Clock::now() - greeted_ >= kRepeat)) greet(1);
}

bool NetworkCarrier::heard(std::span<const std::byte> datagram, const DatagramSocket::Peer& from) {
    if (!session() || DatagramSession::token_of(datagram) != session_->token()) return false;
    if (const auto payload = session_->open(datagram)) {
        peer_ = from;  // only from one that proved itself
        take(*payload);
    }
    return true;
}

std::optional<std::vector<std::vector<std::byte>>> NetworkCarrier::receive() {
    if (wait_ && channel_.wants_write() && !settle(channel_.flush().has_value())) return std::nullopt;
    auto got = channel_.receive();
    if (!got) return std::nullopt;
    for (auto& p : *got)
        if (!lane_.stream(std::move(p.bytes), Clock::now(), arrived_)) return std::nullopt;
    if (own_ && session()) {
        for (const auto& [d, from] : own_->receive())
            if (const auto payload = session_->open(d); payload && !deaf_) take(*payload);
        std::uint64_t ticks = 0;
        (void)!::read(timer_.get(), &ticks, sizeof ticks);
        const auto now = Clock::now();
        if (now - greeted_ >= kHello) greet(1);
        const auto lost = lane_.overdue(now);
        lost_.insert(lost_.end(), lost.begin(), lost.end());
        (void)set_timer(lane_.gap() ? kLook : kHello);
    }
    return std::exchange(arrived_, {});
}

}  // namespace i4::transport
