// src/head/peer.cpp — i4-head's session, over the four roles (peer.hpp).
#include "peer.hpp"

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <utility>

#include <i4/wl/affine.hpp>
#include <i4/wl/connection.hpp>
#include <i4/wl/proto/i4_control_v1.hpp>
#include <i4/wl/proto/i4_input_v1.hpp>
#include <i4/wl/proto/i4_presenter_v1.hpp>
#include <i4/wl/proto/wayland.hpp>
#include <i4/wl/registry.hpp>

#include "../manager/wire.hpp"
#include "../remote/tiles.hpp"
#include "../remote/video.hpp"
#include "../transport/carrier.hpp"
#include "i4/base/match.hpp"

namespace i4::head {

namespace {

using namespace i4::wl;
using P = proto::i4_presenter_v1;
using O = proto::i4_output_v1;
using B = proto::i4_buffer_v1;
using I = proto::i4_input_v1;
using D = proto::i4_input_device_v1;
using C = proto::i4_control_v1;

struct Core {
    using wl_display = proto::wl_display;
    using wl_registry = proto::wl_registry;
};

std::uint64_t now_us() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
std::uint32_t now_ms() { return static_cast<std::uint32_t>(now_us() / 1000); }

D::state pressed(bool down) { return down ? D::state::pressed : D::state::released; }

/// The first `size` bytes of `fd`, or as many as it has.
std::string slurp(int fd, std::size_t size) {
    std::string out(size, '\0');
    std::size_t got = 0;
    while (got < size) {
        const auto n = ::pread(fd, out.data() + got, size - got, static_cast<off_t>(got));
        if (n <= 0) break;
        got += static_cast<std::size_t>(n);
    }
    out.resize(got);
    return out;
}

/// `bytes` as a file, for whoever takes pixels as memory.
OwnedFd file_of(const std::vector<std::byte>& bytes) {
    OwnedFd fd{::memfd_create("i4-frame", MFD_CLOEXEC)};
    std::size_t put = 0;
    while (fd && put < bytes.size()) {
        const auto n = ::pwrite(fd.get(), bytes.data() + put, bytes.size() - put, static_cast<off_t>(put));
        if (n <= 0) return {};
        put += static_cast<std::size_t>(n);
    }
    return fd;
}

class RolePeer final : public Peer {
public:
    /// `net`: what carries `conn` across a network; null on one machine.
    RolePeer(std::unique_ptr<Connection> conn, transport::NetworkCarrier* net) : conn_(std::move(conn)), net_(net) {}

    /// false: that is not a session's peers' socket.
    bool attach() {
        // What the session says while the rest is still being bound waits in
        // heard_ for the first receive().
        wire_ = manager::Wire::attach(*conn_, [this](manager::News n) { heard_.push_back(std::move(n)); });
        globals_.emplace(Registry<Core>::discover(*conn_, Proxy<proto::wl_display>{conn_.get(), 1}));
        auto presenter = globals_->bind<P, 1>();
        auto input = globals_->bind<I, 1>();
        auto control = globals_->bind<C, 1>();
        if (!wire_ || !presenter || !input || !control) return false;
        input_.emplace(adopt(*input));
        control_.emplace(adopt(*control));
        output_.emplace(adopt(Proxy<P, 1>{*presenter}.send<P::requests::create_output>("i4-head", std::span<const std::byte>{})));
        hear_output();
        hear_control();
        control_->send<C::requests::watch_apps>();
        return true;
    }

    int fd() const override { return conn_->fd(); }
    bool wants_write() const override { return !net_ && conn_->pending_output_bytes() > 0; }
    void flush() override { conn_->flush(); }

    std::optional<std::vector<Heard>> receive() override {
        if (conn_->ready() < 0 || conn_->error()) return std::nullopt;
        if (net_ && ready_)
            for (const auto& l : net_->lost()) output_->send<O::requests::refresh>(l.node, 0u);
        conn_->flush();
        return std::exchange(heard_, {});
    }

    void carry_out(const manager::Orders& orders) override {
        wire_->carry_out(orders);
        conn_->flush();
    }

    void resize(Size<space::Desktop> size) override {
        size_ = size;
        say_mode();
        if (!std::exchange(ready_, true)) {
            if (net_) {
                output_->send<O::requests::encoding>(O::encoding::tiles, O::chroma::none, 0u, 0u, 0u, 0u);
                say_video();
            } else {
                output_->send<O::requests::encoding>(O::encoding::buffer, O::chroma::none, 0u, 0u, 0u, 0u);
            }
            output_->send<O::requests::encoding>(O::encoding::raw, O::chroma::none, 0u, 0u, 0u, 0u);
        }
        output_->send<O::requests::ready>();
        conn_->flush();
    }

    void refreshes(std::chrono::nanoseconds period) override {
        if (period.count() <= 0) return;
        const auto mhz = 1'000'000'000'000 / period.count();
        // What is measured wavers.
        if (std::abs(mhz - refresh_) * 50 <= refresh_) return;
        refresh_ = mhz;
        if (!ready_) return;
        say_mode();
        output_->send<O::requests::ready>();
        conn_->flush();
    }

    std::uint64_t send(const link::Up& message) override {
        const auto was = serial_;
        match(
            message,
            [&](const link::up::Shown& x) {
                if (!ready_) return;
                // Said when the program takes the frame: it is drawn next.
                const auto t = now_us();
                const auto hi = static_cast<std::uint32_t>(t >> 32), lo = static_cast<std::uint32_t>(t);
                output_->send<O::requests::shown>(x.window.value, static_cast<std::uint32_t>(x.generation), hi, lo, hi, lo);
            },
            [&](const link::up::Released& x) {
                if (ready_) output_->send<O::requests::released>(x.window.value, static_cast<std::uint32_t>(x.generation));
            },
            [&](const link::up::Refresh& x) {
                if (ready_) output_->send<O::requests::refresh>(x.window ? x.window->value : 0u, 0u);
            },
            [&](const link::up::Caps& x) {
                for (const auto& f : x.formats) {
                    if (std::ranges::contains(formats_, f)) continue;
                    formats_.push_back(f);
                    output_->send<O::requests::format>(f.fourcc, static_cast<std::uint32_t>(f.modifier >> 32),
                                                       static_cast<std::uint32_t>(f.modifier));
                }
                const auto scale = static_cast<std::uint32_t>(std::max(1, x.scale));
                const bool rescaled = scale != std::exchange(scale_, scale);
                const bool other = x.video_hw != std::exchange(hardware_, x.video_hw);
                if (!ready_) return;
                if (rescaled) say_mode();
                if (net_ && other) say_video();
                output_->send<O::requests::ready>();
            },
            [&](const link::up::Sequenced&) {}, [&](const link::up::Hello&) {}, [&](const link::up::Request&) {},
            [&](const auto& input) {
                if (device_) say(input); else early_.emplace_back(input);
            });
        conn_->flush();
        return serial_ == was ? 0 : serial_;
    }

private:
    /// One of the application's buffers, imported once and named by frames.
    struct Buffer {
        Unique<B, 1> object;
        std::uint64_t id;
        std::shared_ptr<std::vector<transport::Fd>> fds = std::make_shared<std::vector<transport::Fd>>();
        Size<space::Buffer> size{};
        std::variant<link::down::ShmLayout, link::down::DmabufLayout> layout{};
    };

    void say_mode() {
        output_->send<O::requests::mode>(size_->width, size_->height, scale_ * 120u, static_cast<std::uint32_t>(refresh_));
    }

    /// The video this head decodes, and whether its hardware does.
    void say_video() {
        if (!remote::video_available()) return;
        output_->send<O::requests::encoding>(O::encoding::hevc, O::chroma::yuv444, 8u, 8192u, 8192u, hardware_ ? 1u : 0u);
    }

    void say(const link::up::Key& k) {
        if (!keymap_sent_ && mods_ != k.mods) {
            mods_ = k.mods;
            D::mods m{};
            if (k.mods.has(wm::Mod::shift)) m = m | D::mods::shift;
            if (k.mods.has(wm::Mod::ctrl)) m = m | D::mods::ctrl;
            if (k.mods.has(wm::Mod::alt)) m = m | D::mods::alt;
            if (k.mods.has(wm::Mod::super)) m = m | D::mods::super;
            device_->send<D::requests::mods>(m);
        }
        device_->send<D::requests::key>(++serial_, now_ms(), k.code, pressed(k.pressed));
    }
    void say(const link::up::Keyboard& k) {
        if (k.keymap != keymap_) {
            const auto size = k.keymap.size() + 1;
            const OwnedFd fd{::memfd_create("i4-keymap", MFD_CLOEXEC | MFD_ALLOW_SEALING)};
            if (!fd || ::pwrite(fd.get(), k.keymap.c_str(), size, 0) != static_cast<ssize_t>(size)) return;
            ::fcntl(fd.get(), F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL);
            device_->send<D::requests::keymap>(D::keymap_format::xkb_v1, BorrowedFd{fd.get()}, static_cast<std::uint32_t>(size));
            conn_->flush();  // while the descriptor is open
            keymap_ = k.keymap;
            keymap_sent_ = true;
        }
        device_->send<D::requests::repeat>(k.rate, k.delay);
    }
    void say(const link::up::Modifiers& m) {
        device_->send<D::requests::modifiers>(m.depressed, m.latched, m.locked, m.group);
    }
    void say(const link::up::Motion& m) {
        device_->send<D::requests::motion>(now_ms(), fixed::from_int(m.at.x), fixed::from_int(m.at.y));
    }
    void say(const link::up::Button& b) {
        device_->send<D::requests::button>(++serial_, now_ms(), b.button, pressed(b.pressed));
    }
    void say(const link::up::Scroll& s) {
        D::axis_stop stop{};
        if (s.stop_x) stop = stop | D::axis_stop::x;
        if (s.stop_y) stop = stop | D::axis_stop::y;
        device_->send<D::requests::axis>(++serial_, now_ms(), s.source, fixed::from_raw(s.dx), fixed::from_raw(s.dy), s.dx120,
                                         s.dy120, stop);
    }

    void hear_output() {
        auto& o = *output_;
        o.on<O::events::id>([this](std::uint32_t id) {
            device_.emplace(adopt(input_->send<I::requests::get_device>(id)));
            hear_device();
            for (const auto& input : std::exchange(early_, {})) match(input, [this](const auto& x) { say(x); });
        });
        o.on<O::events::node>([this](std::uint32_t node, std::uint32_t, std::uint32_t, O::kind kind) {
            nodes_[node].popup = kind == O::kind::popup;
            nodes_[node].window = wm::WindowId{node};
        });
        o.on<O::events::geometry>(
            [this](std::uint32_t node, std::int32_t x, std::int32_t y, std::int32_t w, std::int32_t h, std::int32_t order) {
                nodes_[node].rect = {{x, y}, {w, h}};
                nodes_[node].order = order;
            });
        o.on<O::events::border>([this](std::uint32_t node, O::edges, std::uint32_t width, std::uint32_t argb) {
            nodes_[node].border = static_cast<std::int32_t>(width);
            nodes_[node].argb = argb;
        });
        o.on<O::events::visibility>(
            [this](std::uint32_t node, O::visibility v) { nodes_[node].shown = v == O::visibility::shown; });
        o.on<O::events::remove>([this](std::uint32_t node) { nodes_.erase(node); });
        o.on<O::events::scene>([this](std::uint32_t) {
            Scene s;
            for (const auto& [id, n] : nodes_)
                if (n.shown) s.nodes.push_back(n);
            std::ranges::sort(s.nodes, {}, &Scene::Node::order);
            heard_.push_back(std::move(s));
        });
        o.on<O::events::frame>([this](std::uint32_t node, std::uint32_t generation, std::uint32_t, std::uint32_t input,
                                      std::int32_t w, std::int32_t h, std::uint32_t, O::encoding encoding, O::flags flags,
                                      BorrowedFd bytes, std::uint32_t size) {
            transport::Fd fd{bytes.get()};
            if (w <= 0 || h <= 0 || w > 32768 || h > 32768) return;
            const bool alpha = any(flags & O::flags::alpha), alone = any(flags & O::flags::alone);
            link::down::Content c{wm::WindowId{node}, generation, {w, h}, link::down::ShmLayout{0, w * 4, alpha}, input};
            if (encoding == O::encoding::raw) {
                if (any(flags & O::flags::zstd)) {
                    const auto packed = slurp(fd.get(), size);
                    const auto px = remote::unsqueeze(std::as_bytes(std::span{packed}),
                                                      static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4);
                    auto file = px ? file_of(*px) : OwnedFd{};
                    if (!file) return lost(node);
                    fd = transport::Fd{file.release()};
                }
                auto fds = std::make_shared<std::vector<transport::Fd>>();
                fds->push_back(std::move(fd));
                heard_.push_back(Message{std::move(c), std::move(fds)});
                return;
            }
            auto data = slurp(fd.get(), size);
            if (data.size() != size) return lost(node);
            if (encoding == O::encoding::tiles) {
                auto e = remote::from_bytes(std::as_bytes(std::span{data}), alpha, alone);
                if (!e) return lost(node);
                c.layout = std::move(*e);
            } else if (encoding == O::encoding::hevc) {
                c.layout = link::down::Video{link::down::Codec::hevc, alone, std::move(data)};
            } else {
                return;  // not one this head named
            }
            heard_.push_back(Message{std::move(c)});
        });
        o.on<O::events::buffer>([this](Ref<B> made) {
            auto b = std::make_unique<Buffer>(Buffer{adopt(Proxy<B, 1>{conn_.get(), made.id}), ++described_});
            auto* it = b.get();
            it->object.on<B::events::shm>([it](BorrowedFd fd, std::int32_t offset, std::int32_t w, std::int32_t h, std::int32_t stride,
                                               B::shm_format format) {
                it->fds->emplace_back(fd.get());
                it->size = {w, h};
                it->layout = link::down::ShmLayout{offset, stride, format == B::shm_format::argb8888};
            });
            it->object.on<B::events::dmabuf>(
                [it](std::int32_t w, std::int32_t h, std::uint32_t fourcc, std::uint32_t hi, std::uint32_t lo) {
                    it->size = {w, h};
                    it->layout = link::down::DmabufLayout{it->id, fourcc, (std::uint64_t{hi} << 32) | lo, {}};
                });
            it->object.on<B::events::plane>([it](BorrowedFd fd, std::uint32_t, std::uint32_t offset, std::uint32_t stride) {
                it->fds->emplace_back(fd.get());
                if (auto* l = std::get_if<link::down::DmabufLayout>(&it->layout)) l->planes.push_back({offset, stride});
            });
            it->object.on<B::events::gone>([this, id = made.id] { gone_.push_back(id); });
            buffers_[made.id] = std::move(b);
        });
        o.on<O::events::frame_buffer>([this](std::uint32_t node, std::uint32_t generation, std::uint32_t, std::uint32_t input,
                                             std::uint32_t, O::flags, Ref<B> buffer) {
            // Buffers die between frames, not inside their own event.
            for (auto id : std::exchange(gone_, {})) buffers_.erase(id);
            const auto it = buffers_.find(buffer.id);
            if (it == buffers_.end()) return;
            const auto& b = *it->second;
            link::down::Content c{wm::WindowId{node}, generation, b.size, link::down::ShmLayout{}, input};
            match(b.layout, [&](const auto& l) { c.layout = l; });
            heard_.push_back(Message{std::move(c), b.fds});
        });
    }

    void hear_device() {
        auto& d = *device_;
        const auto look = [this](link::down::Cursor c) { heard_.push_back(Message{std::move(c)}); };
        d.on<D::events::cursor_shape>([look](std::uint32_t shape) { look({link::down::CursorShape{shape}}); });
        d.on<D::events::cursor_hidden>([look] { look({link::down::CursorHidden{}}); });
        d.on<D::events::cursor_image>(
            [look](std::int32_t w, std::int32_t h, std::int32_t hot_x, std::int32_t hot_y, BorrowedFd pixels) {
                const bool sane = w > 0 && h > 0 && w <= 512 && h <= 512;
                const OwnedFd fd{pixels.get()};
                link::down::CursorImage image{w, h, hot_x, hot_y,
                                              slurp(fd.get(), sane ? static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4 : 0)};
                if (image.valid()) look({std::move(image)});
            });
    }

    /// A frame of `node` that cannot be read: what comes next would build on it.
    void lost(std::uint32_t node) { output_->send<O::requests::refresh>(node, 0u); }

    void hear_control() {
        control_->on<C::events::app>([this](std::string_view id, std::string_view name, std::string_view comment,
                                            std::string_view command, std::uint32_t terminal) {
            link::App a;
            a.id = id, a.name = name, a.comment = comment, a.exec = command, a.terminal = terminal != 0;
            apps_.push_back(std::move(a));
        });
        control_->on<C::events::apps_done>([this] { heard_.push_back(Message{link::down::Apps{std::exchange(apps_, {})}}); });
        control_->on<C::events::notice>([this](std::string_view text) { heard_.push_back(Message{link::down::Notice{std::string(text)}}); });
    }

    std::unique_ptr<Connection> conn_;
    transport::NetworkCarrier* net_;  // in conn_
    /// Kept: its events outlive the bindings.
    std::optional<Registry<Core>> globals_{};
    std::unique_ptr<manager::Wire> wire_{};
    std::optional<Unique<C, 1>> control_{};
    std::optional<Unique<I, 1>> input_{};
    std::optional<Unique<O, 1>> output_{};
    /// Once the output has an id; input before that waits in early_.
    std::optional<Unique<D, 1>> device_{};
    std::vector<link::Input> early_{};
    bool ready_ = false, keymap_sent_ = false;
    std::optional<Size<space::Desktop>> size_{};
    std::uint32_t scale_ = 1;
    std::int64_t refresh_ = 60000;  // mHz
    bool hardware_ = true;  // until the decoder shows otherwise
    std::string keymap_{};
    wm::Mods mods_{};
    std::uint32_t serial_ = 0;
    std::uint64_t described_ = 0;
    std::vector<link::up::Format> formats_{};
    std::map<std::uint32_t, Scene::Node> nodes_{};
    std::map<std::uint32_t, std::unique_ptr<Buffer>> buffers_{};
    std::vector<std::uint32_t> gone_{};
    std::vector<link::App> apps_{};
    std::vector<Heard> heard_{};
};

}  // namespace

std::unique_ptr<Peer> Peer::connect(const std::string& address, const transport::Key* key) {
    std::unique_ptr<Connection> conn;
    transport::NetworkCarrier* net = nullptr;
    if (transport::Channel::is_tcp(address)) {
        if (!key) return nullptr;
        auto carrier = transport::NetworkCarrier::connect(address, *key);
        if (!carrier) return nullptr;
        net = carrier->get();
        conn = Connection::adopt(std::move(*carrier));
    } else {
        Error err;
        conn = Connection::connect(err, address.c_str());
    }
    if (!conn) return nullptr;
    auto peer = std::make_unique<RolePeer>(std::move(conn), net);
    return peer->attach() ? std::move(peer) : nullptr;
}

}  // namespace i4::head
