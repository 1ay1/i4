// Where descriptors cannot travel (i4/wl/lanes.hpp, and "Across a network" in
// protocols/i4/README.md): a message with a descriptor goes beside the
// control lane, with its bytes, and may come out of order. A carrier that
// lets the test hold, reorder and forge packets shows what each end makes of
// that; i4-conform --across runs the same code over a real link.
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <deque>
#include <optional>
#include <string>
#include <vector>

#include <i4/wl/listener.hpp>
#include <i4/wl/proto/i4_input_v1.hpp>
#include <i4/wl/proto/i4_presenter_v1.hpp>
#include <i4/wl/server/display.hpp>

using namespace i4::wl;
using namespace i4::wl::proto;
namespace srv = i4::wl::server;

static int failures = 0;
#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                   \
        }                                                                 \
    } while (0)

namespace {

using Bytes = std::vector<std::byte>;
using P = i4_presenter_v1;
using O = i4_output_v1;
using B = i4_buffer_v1;
using D = i4_input_device_v1;

/// One direction: what was sent, until the test lets it arrive.
struct Pipe {
    std::vector<Bytes> sent;
    std::deque<Bytes> arrived;
    OwnedFd event{::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)};

    void arrive(Bytes p) {
        arrived.push_back(std::move(p));
        const std::uint64_t one = 1;
        CHECK(::write(event.get(), &one, sizeof one) == sizeof one);
    }
    void arrive_all() {
        for (auto& p : std::exchange(sent, {})) arrive(std::move(p));
    }
};

class Memory final : public Carrier {
public:
    Memory(Pipe& in, Pipe& out) : in_(in), out_(out) {}
    int fd() const override { return in_.event.get(); }
    bool send(Bytes p) override {
        out_.sent.push_back(std::move(p));
        return true;
    }
    bool flush() override { return true; }
    bool wants_write() const override { return false; }
    std::optional<std::vector<Bytes>> receive() override {
        std::uint64_t n = 0;
        (void)!::read(in_.event.get(), &n, sizeof n);
        std::vector<Bytes> got(in_.arrived.begin(), in_.arrived.end());
        in_.arrived.clear();
        return got;
    }

private:
    Pipe& in_;
    Pipe& out_;
};

OwnedFd file(std::string_view text) {
    OwnedFd fd{::memfd_create("test", MFD_CLOEXEC)};
    CHECK(::write(fd.get(), text.data(), text.size()) == static_cast<ssize_t>(text.size()));
    return fd;
}

/// All of a descriptor a handler was given, and it closed.
std::string text_of(int fd) {
    char buf[64];
    const auto n = ::pread(fd, buf, sizeof buf, 0);
    if (fd >= 0) ::close(fd);
    return n < 0 ? "?" : std::string(buf, static_cast<std::size_t>(n));
}

bool is(const Bytes& p, Lane lane) { return !p.empty() && p[0] == static_cast<std::byte>(lane); }

/// A client and a server with a presenter between them, and the two pipes.
struct Pair {
    Pipe up, down;
    srv::Display display;
    srv::Client* c = nullptr;
    std::unique_ptr<Connection> conn;
    std::optional<Owned<P, 1>> role;
    std::vector<srv::Resource<O, 1>> outputs;  // the server's, as made
    std::string heard;                         // by the client

    Pair() {
        c = display.create_client(std::make_unique<Memory>(up, down));
        conn = Connection::adopt(std::make_unique<Memory>(down, up));
        const auto id = conn->allocate_id();
        auto l = std::make_shared<srv::RequestListener<P>>();
        l->on<P::requests::create_output>([this](srv::NewObject<O> made, std::string_view, std::span<const std::byte>) {
            outputs.push_back(made.bind<1>(std::make_shared<srv::RequestListener<O>>()));
        });
        (void)c->bind_resource<P, 1>(id, l, 1);
        role.emplace(own(Proxy<P, 1>{conn.get(), id}));
    }

    Owned<O, 1> output() {
        auto o = own(role->send<P::requests::create_output>("test", std::span<const std::byte>{}));
        o.on<O::events::frame>([this](std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::int32_t, std::int32_t,
                                      std::uint32_t, O::encoding, O::flags, BorrowedFd fd, std::uint32_t) { heard += text_of(fd.get()); });
        return o;
    }
    void to_server() {
        CHECK(conn->flush());
        up.arrive_all();
        CHECK(c->dispatch() >= 0);
    }
    /// The client reads what has arrived, if anything has.
    void client_reads() {
        pollfd p{conn->fd(), POLLIN, 0};
        if (::poll(&p, 1, 0) > 0) CHECK(conn->ready() >= 0);
    }
    void frame(const srv::Resource<O, 1>& to, std::string_view text) {
        const auto f = file(text);
        to.send<O::events::frame>(1u, 1u, 1u, 0u, 1, 1, 120u, O::encoding::raw, O::flags::exact, BorrowedFd{f.get()},
                                  static_cast<std::uint32_t>(text.size()));
    }
};

void test_a_record_is_read_whole_or_not_at_all() {
    std::printf("a record is read whole or not at all\n");
    const std::vector<wire::word> two{9, (12u << 16) | 1u, 77, 9, 8u << 16};
    const auto a = file("abc"), b = file("");
    const int fds[] = {a.get(), b.get()};
    const auto packet = pack_record(0x1'0000'0004, two, fds);
    CHECK(packet && is(*packet, Lane::blob));
    if (!packet) return;
    const auto body = std::span<const std::byte>{*packet}.subspan(1);
    auto r = read_record(body);
    CHECK(r && r->born == 0x1'0000'0004 && r->messages == two && r->object() == 9 && r->files.size() == 2);
    if (r && r->files.size() == 2) CHECK(text_of(r->files[0].release()) == "abc" && text_of(r->files[1].release()).empty());
    for (std::size_t n = 0; n < body.size(); ++n) CHECK(!read_record(body.first(n)));
    auto longer = *packet;
    longer.push_back({});
    CHECK(!read_record(std::span<const std::byte>{longer}.subspan(1)));
    // Messages for two objects, one whose size is a lie, and none at all.
    for (const auto& bad : {std::vector<wire::word>{9, 8u << 16, 10, 8u << 16}, std::vector<wire::word>{9, 12u << 16},
                            std::vector<wire::word>{9, 4u << 16}, std::vector<wire::word>{}}) {
        const auto p = pack_record(0, bad, {});
        CHECK(p && !read_record(std::span<const std::byte>{*p}.subspan(1)));
    }
}

void test_a_frame_goes_beside_the_control_lane() {
    std::printf("a frame goes beside the control lane, its damage with it\n");
    Pair t;
    auto o = t.output();
    int damage = 0;
    o.on<O::events::damage>([&](std::uint32_t, std::int32_t, std::int32_t, std::int32_t, std::int32_t) { ++damage; });
    t.to_server();
    CHECK(t.outputs.size() == 1);
    if (t.outputs.empty()) return;
    const auto& out = t.outputs[0];
    out.send<O::events::scene>(1u);
    t.c->together(out.id());
    out.send<O::events::damage>(1u, 0, 0, 1, 1);
    out.send<O::events::damage>(1u, 1, 1, 1, 1);
    t.frame(out, "pixels");
    out.send<O::events::scene>(2u);
    CHECK(t.c->flush());
    CHECK(t.down.sent.size() == 3 && is(t.down.sent[0], Lane::control) && is(t.down.sent[1], Lane::blob) &&
          is(t.down.sent[2], Lane::control));
    // Alone, the record is enough: the damage came in it.
    if (t.down.sent.size() == 3) t.down.arrive(t.down.sent[1]);
    t.client_reads();
    CHECK(t.heard == "pixels" && damage == 2);
}

void test_a_record_waits_for_its_object() {
    std::printf("a record that comes before its object is kept for it\n");
    Pair t;
    auto o = t.output();
    std::optional<Owned<B, 1>> buffer;
    o.on<O::events::buffer>([&](Ref<B> made) {
        t.heard += 'b';
        buffer.emplace(own(Proxy<B, 1>{t.conn.get(), made.id}));
        buffer->on<B::events::shm>([&](BorrowedFd fd, std::int32_t, std::int32_t, std::int32_t, std::int32_t, B::shm_format) {
            t.heard += text_of(fd.get());
        });
    });
    t.to_server();
    if (t.outputs.empty()) return;
    const auto& out = t.outputs[0];
    const wire::id_t bid = out.send<O::events::buffer>();
    const auto made = srv::NewObject<B>{t.c, bid, out.id()}.bind<1>(std::make_shared<srv::RequestListener<B>>());
    const auto memory = file("1");
    made.send<B::events::shm>(BorrowedFd{memory.get()}, 0, 1, 1, 4, B::shm_format::argb8888);
    CHECK(t.c->flush());
    CHECK(t.down.sent.size() == 2);
    if (t.down.sent.size() != 2) return;
    t.down.arrive(t.down.sent[1]);
    t.client_reads();
    CHECK(t.heard.empty());
    t.down.arrive(t.down.sent[0]);
    t.client_reads();
    CHECK(t.heard == "b1");
}

void test_a_record_for_an_object_gone_is_dropped() {
    std::printf("a record for an object gone is not given to the next with its id\n");
    Pair t;
    wire::id_t first = 0;
    {
        auto o = t.output();
        first = o.id();
        t.to_server();
        if (t.outputs.empty()) return;
        t.frame(t.outputs[0], "old");
        CHECK(t.c->flush());
        o.send<O::requests::destroy>();
        t.conn->retire_id(first);
    }
    // The server's frame for it is still on its way.
    CHECK(t.down.sent.size() == 1);
    const auto late = std::exchange(t.down.sent, {});
    t.to_server();
    CHECK(t.c->flush());
    t.down.arrive_all();  // delete_id
    t.client_reads();
    auto o = t.output();
    CHECK(o.id() == first);  // or this shows nothing
    t.to_server();
    if (t.outputs.size() != 2 || late.empty()) {
        CHECK(!"two outputs and a late frame");
        return;
    }
    t.down.arrive(late[0]);
    t.frame(t.outputs[1], "new");
    CHECK(t.c->flush());
    t.down.arrive_all();
    t.client_reads();
    CHECK(t.heard == "new");
}

void test_a_request_waits_for_its_object_too() {
    std::printf("the server keeps a request that comes before its object\n");
    Pair t;
    std::string got;
    using I = i4_input_v1;
    const auto id = t.conn->allocate_id();
    auto l = std::make_shared<srv::RequestListener<I>>();
    l->on<I::requests::get_device>([&](srv::NewObject<D> made, std::uint32_t) {
        got += 'd';
        auto dl = std::make_shared<srv::RequestListener<D>>();
        dl->on<D::requests::keymap>([&](D::keymap_format, BorrowedFd fd, std::uint32_t) { got += text_of(fd.get()); });
        (void)made.bind<1>(dl);
    });
    (void)t.c->bind_resource<I, 1>(id, l, 1);
    auto role = own(Proxy<I, 1>{t.conn.get(), id});
    auto device = own(role.send<I::requests::get_device>(0u));
    const auto map = file("map");
    device.send<D::requests::keymap>(static_cast<D::keymap_format>(1), BorrowedFd{map.get()}, 3u);
    CHECK(t.conn->flush());
    CHECK(t.up.sent.size() == 2);
    if (t.up.sent.size() != 2) return;
    t.up.arrive(t.up.sent[1]);
    CHECK(t.c->dispatch() >= 0 && got.empty());
    t.up.arrive(t.up.sent[0]);
    CHECK(t.c->dispatch() >= 0 && got == "dmap");
}

void test_nonsense_ends_the_connection() {
    std::printf("a packet of no lane, or not whole, ends the connection\n");
    const auto ends = [](Bytes p) {
        Pair t;
        t.up.arrive(p);
        const bool server = t.c->dispatch() < 0;
        t.down.arrive(std::move(p));
        return server && t.conn->ready() < 0 && t.conn->error();
    };
    const auto packet = [](std::initializer_list<int> bytes) {
        Bytes p;
        for (const int b : bytes) p.push_back(static_cast<std::byte>(b));
        return p;
    };
    CHECK(ends({}));
    CHECK(ends(packet({2, 0, 0, 0, 0})));
    CHECK(ends(packet({0, 1, 0, 0})));
    CHECK(ends(packet({1, 1, 0, 0})));
    // A message with a descriptor has no business on the control lane.
    Pair t;
    auto o = t.output();
    t.to_server();
    const std::vector<wire::word> frame{o.id(), (48u << 16) | O::events::frame::opcode, 1, 1, 1, 0, 1, 1, 120, 0, 1, 4};
    Bytes p(1 + frame.size() * 4);
    std::memcpy(p.data() + 1, frame.data(), frame.size() * 4);
    t.down.arrive(std::move(p));
    CHECK(t.conn->ready() < 0 && t.conn->error() && t.heard.empty());
}

}  // namespace

int main() {
    std::printf("i4::wl lanes\n\n");
    test_a_record_is_read_whole_or_not_at_all();
    test_a_frame_goes_beside_the_control_lane();
    test_a_record_waits_for_its_object();
    test_a_record_for_an_object_gone_is_dropped();
    test_a_request_waits_for_its_object_too();
    test_nonsense_ends_the_connection();
    std::printf("\n%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
