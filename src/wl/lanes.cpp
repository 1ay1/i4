// lanes.cpp — blob records: descriptors to bytes, and bytes to descriptors.
#include "i4/wl/lanes.hpp"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

namespace i4::wl {

namespace {

constexpr std::size_t kFixed = 8 + 4 + 4;  // born, message_bytes, payloads
/// Records kept for objects not yet born: more is a peer gone wrong.
constexpr std::size_t kMaxKept = 64;

template <class T>
void put(std::byte*& at, T v) {
    std::memcpy(at, &v, sizeof v);
    at += sizeof v;
}

template <class T>
T get(const std::byte* at) {
    T v;
    std::memcpy(&v, at, sizeof v);
    return v;
}

bool write_file(int fd, std::span<const std::byte> bytes) {
    off_t at = 0;
    while (!bytes.empty()) {
        const auto n = ::pwrite(fd, bytes.data(), bytes.size(), at);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        bytes = bytes.subspan(static_cast<std::size_t>(n));
        at += n;
    }
    return true;
}

bool read_file(int fd, std::span<std::byte> to) {
    off_t at = 0;
    while (!to.empty()) {
        const auto n = ::pread(fd, to.data(), to.size(), at);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        to = to.subspan(static_cast<std::size_t>(n));
        at += n;
    }
    return true;
}

/// Whole messages, back to back, all for one object.
bool whole(std::span<const wire::word> m) {
    if (m.empty()) return false;
    const auto object = m.front();
    while (!m.empty()) {
        if (m.size() < 2 || m[0] != object) return false;
        const std::size_t bytes = m[1] >> 16;
        if (bytes < 8 || bytes % 4 != 0 || bytes / 4 > m.size()) return false;
        m = m.subspan(bytes / 4);
    }
    return true;
}

}  // namespace

std::optional<std::vector<std::byte>> pack_record(std::uint64_t born, std::span<const wire::word> messages,
                                                  std::span<const int> fds) {
    if (fds.size() > kMaxPayloads) return std::nullopt;
    std::vector<std::size_t> sizes;
    std::size_t total = kFixed + 4 * fds.size() + messages.size_bytes();
    for (const int fd : fds) {
        struct stat st{};
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) return std::nullopt;
        const auto size = static_cast<std::uint64_t>(st.st_size);
        if (size > kMaxRecord || total + size > kMaxRecord) return std::nullopt;
        sizes.push_back(static_cast<std::size_t>(size));
        total += sizes.back();
    }
    std::vector<std::byte> packet(1 + total);
    auto* at = packet.data();
    put(at, Lane::blob);
    put(at, born);
    put(at, static_cast<std::uint32_t>(messages.size_bytes()));
    put(at, static_cast<std::uint32_t>(fds.size()));
    for (const auto s : sizes) put(at, static_cast<std::uint32_t>(s));
    if (!messages.empty()) std::memcpy(at, messages.data(), messages.size_bytes());
    at += messages.size_bytes();
    for (std::size_t i = 0; i < fds.size(); ++i) {
        if (!read_file(fds[i], {at, sizes[i]})) return std::nullopt;
        at += sizes[i];
    }
    return packet;
}

std::optional<Record> read_record(std::span<const std::byte> bytes) {
    if (bytes.size() < kFixed || bytes.size() > kMaxRecord) return std::nullopt;
    Record r;
    r.born = get<std::uint64_t>(bytes.data());
    const std::size_t message_bytes = get<std::uint32_t>(bytes.data() + 8), payloads = get<std::uint32_t>(bytes.data() + 12);
    if (message_bytes % 4 != 0 || payloads > kMaxPayloads) return std::nullopt;
    bytes = bytes.subspan(kFixed);
    if (bytes.size() < 4 * payloads) return std::nullopt;
    std::vector<std::size_t> sizes;
    std::size_t total = 4 * payloads + message_bytes;
    for (std::size_t i = 0; i < payloads; ++i) total += sizes.emplace_back(get<std::uint32_t>(bytes.data() + 4 * i));
    if (total != bytes.size()) return std::nullopt;
    bytes = bytes.subspan(4 * payloads);
    if (!append_control(bytes.first(message_bytes), r.messages) || !whole(r.messages)) return std::nullopt;
    bytes = bytes.subspan(message_bytes);
    for (const auto size : sizes) {
        OwnedFd fd{::memfd_create("i4-payload", MFD_CLOEXEC | MFD_ALLOW_SEALING)};
        if (!fd || !write_file(fd.get(), bytes.first(size))) return std::nullopt;
        ::fcntl(fd.get(), F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL);
        r.files.push_back(std::move(fd));
        bytes = bytes.subspan(size);
    }
    return r;
}

bool append_control(std::span<const std::byte> bytes, std::vector<wire::word>& in) {
    if (bytes.size() % sizeof(wire::word) != 0) return false;
    if (bytes.empty()) return true;
    const auto old = in.size();
    in.resize(old + bytes.size() / sizeof(wire::word));
    std::memcpy(in.data() + old, bytes.data(), bytes.size());
    return true;
}

void Lanes::control(std::vector<wire::word>& out, std::size_t words) {
    if (words == 0) return;
    const auto bytes = words * sizeof(wire::word);
    std::vector<std::byte> packet(1 + bytes);
    packet[0] = static_cast<std::byte>(Lane::control);
    std::memcpy(packet.data() + 1, out.data(), bytes);
    queued_.push_back({std::move(packet)});
    out.erase(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(words));
    sent_ += bytes;
}

void Lanes::record(std::vector<wire::word>& out, std::vector<int>& fds, std::size_t from, std::uint64_t born,
                   std::optional<FrameHint> frame) {
    // What was said before it goes before it: nothing asks for that, and on
    // a carrier that keeps order it spares the far side keeping the record.
    const std::vector<wire::word> messages(out.begin() + static_cast<std::ptrdiff_t>(from), out.end());
    out.resize(from);
    control(out, from);
    if (auto packet = pack_record(born, messages, fds))
        queued_.push_back({std::move(*packet), messages.front(), frame});
    else
        broken_ = true;  // a message that cannot be sent is not one to lose quietly
    for (const int fd : fds)
        if (fd >= 0) ::close(fd);
    fds.clear();
}

bool Lanes::flush(std::vector<wire::word>& out) {
    gathered_.reset();
    control(out, out.size());
    if (broken_) return false;
    for (auto& q : queued_)
        if (!(q.frame ? carrier_->send_frame(std::move(q.packet), q.object, *q.frame) : carrier_->send(std::move(q.packet)))) broken_ = true;
    queued_.clear();
    return !broken_ && carrier_->flush();
}

void Lanes::keep(Record r) {
    if (kept.size() >= kMaxKept) kept.erase(kept.begin());
    kept.push_back(std::move(r));
}

}  // namespace i4::wl
