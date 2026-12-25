// src/app/conform_net.cpp — a link that behaves like a network.
//
// i4-conform's head connects here instead of to i4d; this relays to i4d's
// --remote port and back, holding each packet as long as the simulated path
// would. One thread, one poll, a queue of what is still "in the air".
//
// The link is encrypted end to end, so this sees what a real network sees:
// opaque bytes on a stream, opaque datagrams beside it.

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <queue>
#include <random>

#include "conform.hpp"

namespace i4::conform {

namespace {

using Clock = std::chrono::steady_clock;

sockaddr_in loopback(std::uint16_t port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return a;
}

std::uint16_t port_of(int fd) {
    sockaddr_in a{};
    socklen_t n = sizeof(a);
    return ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &n) == 0 ? ntohs(a.sin_port) : std::uint16_t{0};
}

int bound(int type, std::uint16_t port) {
    const int fd = ::socket(AF_INET, type | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    const int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    const auto a = loopback(port);
    if (::bind(fd, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

int connected(int type, std::uint16_t port) {
    const int fd = ::socket(AF_INET, type | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    const auto a = loopback(port);
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) != 0) {
        ::close(fd);
        return -1;
    }
    if (type == SOCK_STREAM) {
        const int one = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    }
    return fd;
}

/// A TCP socket and a UDP socket on the same loopback port.
bool twin_ports(int& tcp, int& udp, std::uint16_t& port) {
    for (int tries = 0; tries < 32; ++tries) {
        tcp = bound(SOCK_STREAM, 0);
        if (tcp < 0) return false;
        port = port_of(tcp);
        udp = bound(SOCK_DGRAM, port);
        if (udp >= 0) return true;
        ::close(tcp);
    }
    return false;
}

void close_fd(int& fd) {
    if (fd >= 0) ::close(fd);
    fd = -1;
}

}  // namespace

std::uint16_t free_port() {
    int tcp = -1, udp = -1;
    std::uint16_t port = 0;
    if (!twin_ports(tcp, udp, port)) return 0;
    ::close(tcp);
    ::close(udp);
    return port;
}

Netsim::Netsim(std::uint16_t target_port, Net net) : net_(std::move(net)), target_(target_port) {
    if (!twin_ports(listener_, udp_head_, port_)) {
        port_ = 0;
        return;
    }
    udp_server_ = connected(SOCK_DGRAM, target_);
    if (udp_server_ < 0 || ::listen(listener_, 1) != 0) {
        port_ = 0;
        return;
    }
    thread_ = std::thread([this] { run(); });
}

Netsim::~Netsim() {
    stop_ = true;
    if (thread_.joinable()) thread_.join();
    close_fd(listener_);
    close_fd(udp_head_);
    close_fd(udp_server_);
}

void Netsim::run() {
    ::prctl(PR_SET_TIMERSLACK, 1UL);  // a 250 us delay should be 250 us

    enum Dest : std::uint8_t { tcp_to_server, tcp_to_head, udp_to_server, udp_to_head };
    struct Item {
        Clock::time_point at;
        std::uint64_t order;
        Dest to;
        std::vector<std::byte> bytes;
        bool operator>(const Item& o) const { return at != o.at ? at > o.at : order > o.order; }
    };
    std::priority_queue<Item, std::vector<Item>, std::greater<>> air;
    std::uint64_t order = 0;
    std::mt19937_64 rng{0x6934636f6e66ull};  // the same weather every run
    std::uniform_real_distribution<double> unit{0.0, 1.0};
    const auto ms = [](double v) { return std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double, std::milli>(v)); };

    int head = -1, server = -1;
    sockaddr_in head_udp{};
    bool head_udp_known = false;
    Clock::time_point stream_free[2]{};  // a stream delivers in order: nothing overtakes this

    const auto stream = [&](int dir, std::vector<std::byte> bytes) {
        auto at = Clock::now() + ms(net_.delay_ms + net_.jitter_ms * unit(rng));
        // A lost segment comes again: a tail loss probe at about two round
        // trips, and everything behind it waits.
        const auto segments = static_cast<double>((bytes.size() + 1399) / 1400);
        if (net_.loss > 0 && unit(rng) < 1.0 - std::pow(1.0 - net_.loss, segments))
            at += ms(std::max(20.0, 2 * (2 * net_.delay_ms + net_.jitter_ms)));
        at = std::max(at, stream_free[dir]);
        stream_free[dir] = at;
        air.push({at, order++, dir == 0 ? tcp_to_server : tcp_to_head, std::move(bytes)});
    };
    const auto datagram = [&](Dest to, std::vector<std::byte> bytes) {
        ++datagrams_;
        if (net_.loss > 0 && unit(rng) < net_.loss) {
            ++dropped_;
            return;
        }
        air.push({Clock::now() + ms(net_.delay_ms + net_.jitter_ms * unit(rng)), order++, to, std::move(bytes)});
    };
    const auto land = [&](const Item& it) {
        const auto* p = it.bytes.data();
        auto n = it.bytes.size();
        switch (it.to) {
            case tcp_to_server:
            case tcp_to_head: {
                const int fd = it.to == tcp_to_server ? server : head;
                while (fd >= 0 && n > 0) {
                    const auto w = ::send(fd, p, n, MSG_NOSIGNAL);
                    if (w <= 0) break;
                    p += w;
                    n -= static_cast<std::size_t>(w);
                }
                break;
            }
            case udp_to_server: (void)::send(udp_server_, p, n, MSG_NOSIGNAL | MSG_DONTWAIT); break;
            case udp_to_head:
                if (head_udp_known)
                    (void)::sendto(udp_head_, p, n, MSG_NOSIGNAL | MSG_DONTWAIT, reinterpret_cast<const sockaddr*>(&head_udp),
                                   sizeof(head_udp));
                break;
        }
    };

    std::vector<std::byte> buf(256u << 10);
    while (!stop_) {
        while (!air.empty() && air.top().at <= Clock::now()) {
            land(air.top());
            air.pop();
        }
        pollfd fds[5] = {{head < 0 ? listener_ : -1, POLLIN, 0},
                         {head, POLLIN, 0},
                         {server, POLLIN, 0},
                         {udp_head_, POLLIN, 0},
                         {udp_server_, POLLIN, 0}};
        auto wait = std::chrono::nanoseconds{20'000'000};
        if (!air.empty()) wait = std::clamp(std::chrono::duration_cast<std::chrono::nanoseconds>(air.top().at - Clock::now()),
                                            std::chrono::nanoseconds{0}, wait);
        const timespec ts{0, static_cast<long>(wait.count())};
        if (::ppoll(fds, 5, &ts, nullptr) <= 0) continue;

        if ((fds[0].revents & POLLIN) != 0) {
            head = ::accept4(listener_, nullptr, nullptr, SOCK_CLOEXEC);
            server = head >= 0 ? connected(SOCK_STREAM, target_) : -1;
            if (head >= 0) {
                const int one = 1;
                ::setsockopt(head, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            }
            if (server < 0) close_fd(head);
        }
        for (int dir = 0; dir < 2; ++dir) {
            const auto& p = fds[1 + dir];
            if ((p.revents & (POLLIN | POLLHUP | POLLERR)) == 0 || p.fd < 0) continue;
            const auto n = ::recv(p.fd, buf.data(), buf.size(), MSG_DONTWAIT);
            if (n > 0) {
                stream(dir, {buf.begin(), buf.begin() + n});
            } else if (n == 0 || (errno != EAGAIN && errno != EINTR)) {
                // One end hung up: so does the other. The head is done.
                close_fd(head);
                close_fd(server);
                break;
            }
        }
        if ((fds[3].revents & POLLIN) != 0) {
            for (;;) {
                sockaddr_in from{};
                socklen_t len = sizeof(from);
                const auto n = ::recvfrom(udp_head_, buf.data(), buf.size(), MSG_DONTWAIT, reinterpret_cast<sockaddr*>(&from), &len);
                if (n < 0) break;
                head_udp = from;
                head_udp_known = true;
                datagram(udp_to_server, {buf.begin(), buf.begin() + n});
            }
        }
        if ((fds[4].revents & POLLIN) != 0) {
            for (;;) {
                const auto n = ::recv(udp_server_, buf.data(), buf.size(), MSG_DONTWAIT);
                if (n < 0) break;
                datagram(udp_to_head, {buf.begin(), buf.begin() + n});
            }
        }
    }
    close_fd(head);
    close_fd(server);
}

}  // namespace i4::conform
