#pragma once
// src/server/host.hpp — i4d's imperative shell: Wayland clients and heads.
//
// A jaal host. It owns every fd and every protocol object, turns what
// clients and heads do into server::Event, and carries out the Session's
// effects. It decides nothing: no layout, no focus, no pacing — those come
// in as effects (fx::Configure, fx::KeyboardFocus, fx::FramesDone).
//
// Protocol state is typed:
//   * a surface's state is double-buffered as two TYPES, Pending and
//     Current, and commit() is the only way between them
//   * a toplevel's life is a sum type, Unmapped | Mapped{WindowId}: the
//     window manager's id exists only while it knows the window
//   * every object is an i4::wl Resource<I, V>: an event the bound version
//     lacks, or a request sent from the server, does not compile
//
// Accepted but not yet composited (each is protocol i4::wl already speaks):
// subsurface content, clipboard, layer-shell, dmabuf.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <variant>
#include <vector>

#include <i4/wl/fd.hpp>
#include <i4/wl/proto/wayland.hpp>
#include <i4/wl/proto/xdg_decoration_unstable_v1.hpp>
#include <i4/wl/proto/xdg_shell.hpp>
#include <i4/wl/proto/linux_dmabuf_v1.hpp>
#include <i4/wl/proto/linux_drm_syncobj_v1.hpp>
#include <i4/wl/server/display.hpp>
#include <jaal/jaal.hpp>

#include "../transport/carrier.hpp"
#include "../transport/channel.hpp"
#include "../transport/datagram.hpp"
#include "../remote/tiles.hpp"
#include "damage.hpp"
#include "keyboard.hpp"
#include "encoder.hpp"
#include "pace.hpp"
#include "syncobj.hpp"
#include "vocab.hpp"

namespace i4::server {

namespace srv = i4::wl::server;
using i4::wl::wire::id_t;

// -- buffers -----------------------------------------------------------------

/// A client's wl_shm_pool. The server never maps it: heads do.
struct Pool {
    wl::OwnedFd fd;
};

struct ShmBuffer {
    std::shared_ptr<Pool> pool;
    std::int32_t offset = 0, width = 0, height = 0, stride = 0;
    wl::proto::wl_shm::format format{};
};

/// A client's GPU buffer (linux-dmabuf). The server never touches the
/// memory either: its plane fds go to the head, which samples them where
/// they are.
struct DmabufBuffer {
    struct Plane {
        std::shared_ptr<wl::OwnedFd> fd;  // shared: planes may share one fd
        std::uint32_t offset = 0, stride = 0;
    };
    std::vector<Plane> planes;
    std::uint32_t fourcc = 0;
    std::uint64_t modifier = 0;
    std::int32_t width = 0, height = 0;
    /// Stable for the buffer's life, never reused (see DmabufLayout::buffer).
    std::uint64_t id = 0;
};

using AnyBuffer = std::variant<ShmBuffer, DmabufBuffer>;

/// zwp_linux_buffer_params_v1, collecting planes until create.
struct Params {
    std::map<std::uint32_t, DmabufBuffer::Plane> planes;  // by plane index
    std::uint64_t modifier = 0;
    bool modifier_set = false;
    bool used = false;
};

// -- surfaces ------------------------------------------------------------------

/// A client timeline (linux-drm-syncobj), imported on i4d's render node.
/// Shared: commits waiting on it, or holding a release point on it, keep it
/// alive after the client destroys its object.
struct Timeline {
    Syncobjs* objs = nullptr;
    std::uint32_t handle = 0;
    Timeline(Syncobjs* o, std::uint32_t h) : objs(o), handle(h) {}
    Timeline(const Timeline&) = delete;
    Timeline& operator=(const Timeline&) = delete;
    ~Timeline() { objs->destroy(handle); }
};

/// A point on a client timeline.
struct SyncPoint {
    std::shared_ptr<Timeline> timeline;
    std::uint64_t value = 0;
};

/// What a client has said since its last commit.
struct Pending {
    /// Outer: attach was called this cycle. Inner: the buffer, or detach.
    std::optional<std::optional<id_t>> attach;
    std::vector<id_t> frames;
    std::optional<SyncPoint> acquire, release;
    /// Rectangles (x, y, w, h) the client says changed: in buffer pixels
    /// (wl_surface.damage_buffer), and in surface units (wl_surface.damage:
    /// scaled at commit, when the buffer scale is known).
    std::vector<remote::Rect> damage, damage_surface;
};

/// What the surface IS, as of its last commit.
struct Current {
    std::optional<id_t> buffer;
    /// Explicit sync for the committed buffer (both, or neither).
    std::optional<SyncPoint> acquire, release;
};

/// The one way from Pending to Current. Returns the frame callbacks this
/// commit asked for; `pending` is left empty.
[[nodiscard]] std::vector<id_t> commit(Current& current, Pending& pending);

namespace life {
struct Unmapped {};
struct Mapped {
    wm::WindowId window;
};
}  // namespace life
using Life = std::variant<life::Unmapped, life::Mapped>;

/// What a surface that is a menu or the like is, beside its Toplevel.
struct Popup {
    id_t parent = 0;  // a wl_surface
    Positioner at;
    bool grab = false;
};

/// A window; or a popup, which has frames as one does, and no more of this.
struct Toplevel {
    std::optional<Popup> popup;
    id_t xdg_surface = 0;
    id_t xdg_toplevel = 0;
    std::uint32_t version = 1;
    Life life = life::Unmapped{};
    wm::WindowInfo info;
    Hints hints;
    /// What it asked for before it was a window (i4_window_v1.ask, value).
    std::vector<std::pair<std::uint32_t, std::uint32_t>> asked;
    /// The last fx::Configure number it acknowledged.
    std::uint32_t acked = 0;
    std::uint64_t generation = 0;
    /// Per head: how far into its input clients had been sent when this
    /// content was committed (link::down::Content::input).
    std::map<HeadId, std::uint64_t> inputs;
};

struct Surface {
    srv::Client* client = nullptr;
    id_t id = 0;
    /// wl_surface's bound version (preferred_buffer_scale needs 6).
    std::uint32_t version = 1;
    /// wl_surface.set_buffer_scale: buffer pixels per surface unit. Pending
    /// until commit, like everything else the client sets.
    std::int32_t buffer_scale = 1, pending_scale = 1;
    /// wl_surface.set_opaque_region: rectangles, in surface units, whose
    /// alpha means nothing.
    std::vector<remote::Rect> opaque, pending_opaque;
    /// One of them is the whole of a width x height buffer.
    [[nodiscard]] bool covered(std::int32_t width, std::int32_t height) const;
    Pending pending;
    Current current;
    std::optional<Toplevel> toplevel;
    id_t xdg_surface = 0;
    /// Where in it the window is, without its shadow (set_window_geometry).
    std::optional<Rect<space::Desktop>> geometry, pending_geometry;
    /// Frame callbacks owed, by the content generation that satisfies them.
    std::multimap<std::uint64_t, id_t> owed;
    /// It has a wp_linux_drm_syncobj_surface_v1: every buffer it commits
    /// must carry acquire and release points.
    bool explicit_sync = false;
    /// Buffers a head may still be reading, each with the generation it was
    /// last committed at. One goes back to the client (wl_buffer.release, or
    /// its release points under explicit sync) once a frame at or after that
    /// generation has been shown and it is no longer the content.
    struct Held {
        std::uint64_t generation = 0;
        std::vector<SyncPoint> release;
    };
    std::map<id_t, Held> held;
    /// The buffer that is this window's content: the newest commit that is
    /// READY (implicit sync: at once; explicit: once its acquire point has
    /// signalled). Heads are only ever sent this.
    std::optional<id_t> content;
    /// Explicit-sync commits waiting for their acquire point, by commit
    /// number. The newest to become ready is the content; older ones are
    /// superseded and released unshown.
    struct Staged {
        std::optional<id_t> buffer;
        std::optional<SyncPoint> release;
        std::vector<id_t> frames;
        std::uint64_t wait = 0;  // the eventfd's loop token, 0 = none
        std::map<HeadId, std::uint64_t> inputs = {};  // as of the commit, not of the acquire
        std::uint32_t answers = 0;                    // the same: Toplevel::acked
    };
    std::map<std::uint64_t, Staged> staged;
    std::uint64_t commits = 0;        // commits so far
    std::uint64_t content_commit = 0; // the commit `content` came from
    /// What the client said changed, by commit: the rows an encoder for a
    /// head across a network has to read, given the commit that head holds.
    DamageLog damage;
    /// wl_pointer.set_cursor gave it the cursor role, with this hotspot
    /// (moved by wl_surface.offset, as the protocol says).
    bool cursor = false;
    std::int32_t hot_x = 0, hot_y = 0;
    std::int32_t offset_x = 0, offset_y = 0;  // pending wl_surface.offset
};

// -- the host ----------------------------------------------------------------------

class Host {
public:
    using event_type = Event;

    struct Options {
        std::string keyboard_layout = "us";
        /// The session's output, until heads report theirs.
        wm::OutputInfo output{"i4-0", {0, 0, 1920, 1080}};
        /// For everything the session launches, and all it gets (surroundings.hpp).
        std::vector<std::pair<std::string, std::string>> environment;
        /// Where launched apps' stdout/stderr go.
        std::string app_log = "/dev/null";
        /// Heads across a network connect here (tcp:HOST:PORT), if given.
        std::string remote;
        /// Peers across a network connect here (tcp:HOST:PORT), if given:
        /// protocols/i4 in the lanes its README lays out.
        std::string peers_remote;
        /// The pairing key every remote head and peer must have (transport::Key).
        transport::Key remote_key{};
    };

    Host(Options options, transport::Fd link_listener);
    ~Host();
    Host(const Host&) = delete;
    Host& operator=(const Host&) = delete;

    [[nodiscard]] srv::Display& display() { return display_; }
    /// The peers' socket: i4's own protocols (protocols/i4), on the Wayland
    /// wire, where no application can connect.
    [[nodiscard]] srv::Display& peers() { return peers_; }

    // -- jaal ------------------------------------------------------------------
    template <class Cx>
    void attach(Cx& cx) {
        emit_ = [&cx](Event e) { (void)cx.emit(e); };
        watch_ = [&cx](int fd, jaal::interest what, std::uint64_t token) { return cx.watch(fd, what, token); };
        start();
    }
    template <class Cx>
    void on_ready(Cx&, const jaal::readiness& r) {
        ready(r);
    }
    template <class K>
    void present(K&) {
        flush();
    }
    void release();

    // -- effects -------------------------------------------------------------------
    void handle(const fx::Configure& e);
    void handle(const fx::Close& e);
    void handle(const fx::KeyboardFocus& e);
    void handle(const fx::PointerAt& e);
    void handle(const fx::Key& e);
    void handle(const fx::Keyboard& e);
    void handle(const fx::Modifiers& e);
    void handle(const fx::Scroll& e);
    void handle(const fx::Button& e);
    void handle(const fx::Send& e);
    void handle(const fx::Share& e);
    void handle(const fx::FramesDone& e);
    void handle(const fx::Release& e);
    void handle(const fx::Formats& e);
    void handle(const fx::Drop& e);
    /// Answers with ev::Launched: the program learns its launch's id.
    Event handle(const fx::Spawn& e);
    void handle(const fx::Apps& e);
    void handle(const fx::Notice& e);
    void handle(const fx::Told& e);
    void handle(const fx::Scene& e);
    void handle(const fx::Inform& e);
    void handle(const fx::Hold& e);
    /// Answers with ev::KeysymsKnown.
    Event handle(const fx::ReadKeymap& e);
    void handle(const fx::Cursor& e);
    void handle(const fx::Warp& e);
    void handle(const fx::Capabilities& e);
    void handle(const fx::PlacePopup& e);
    void handle(const fx::Dismiss& e);

private:
    /// A protocol object, as (client, object id).
    using Key = std::pair<srv::Client*, id_t>;
    using Registration = jaal::platform::native_reactor::registration;
    struct HeadConn {
        explicit HeadConn(transport::Channel c) : channel(std::move(c)) {}
        transport::Channel channel;
        std::optional<Registration> reg;
        bool writing = false;
        /// Across a network: frames go as changed tiles (remote/tiles.hpp),
        /// against what this head was last sent of each window.
        std::map<wm::WindowId, remote::Canvas> shadow;
        /// The commit of each window that `shadow` holds (Surface::damage
        /// says what has changed since).
        std::map<wm::WindowId, std::uint64_t> seen;
        /// A window's newest frame, waiting while the link is backed up: a
        /// slow network skips frames instead of queueing stale ones.
        std::set<wm::WindowId> behind;
        /// It takes video (up::Caps.video): GPU buffers go through the
        /// encoder, one stream per window.
        bool video = false;
        /// Its decoder is hardware (up::Caps.video_hw). If not, every change
        /// goes as tiles read off the GPU; video only when that fails.
        bool video_hw = true;
        /// Its backing scale (up::Caps.scale): 2 on a Retina screen.
        std::int32_t scale = 1;
        std::map<wm::WindowId, Encoder::StreamPtr> streams;
        /// Frames by datagram (secure remote heads): the session's keys, and
        /// where the head is, once it has said hello over UDP.
        std::optional<transport::DatagramSession> udp;
        std::optional<transport::DatagramSocket::Peer> udp_peer;
        std::uint32_t next_frame = 0;
        std::uint64_t refreshes = 0;
        /// up::Sequenced input: the next number to apply, and inputs that
        /// arrived ahead of a gap (a datagram lost; its link copy is coming).
        std::uint64_t next_input = 1;
        std::map<std::uint64_t, link::up::Sequenced> early;
        /// The last input whose effects were written to clients: applied
        /// (next_input - 1) as of the last flush. A commit read before that
        /// flush cannot have been drawn knowing it.
        std::uint64_t input_flushed = 0;
    };
    /// One numbered input from either path: applied once, in order.
    void sequenced(HeadId id, HeadConn& h, link::up::Sequenced s);
    /// Clients render at the largest scale any head shows: told by
    /// wl_surface.preferred_buffer_scale (and wl_output.scale for old
    /// clients) whenever that changes. 1 with no heads.
    void rescale();
    std::int32_t scale_ = 1;
    /// Encode `window`'s content for remote head `id` and send it. false:
    /// the head is gone (its link died, or the program dropped it), and `h`
    /// with it.
    [[nodiscard]] bool share_remote(HeadId id, HeadConn& h, wm::WindowId window);
    static constexpr std::size_t kBacklog = 256u << 10;  // bytes in flight before frames are skipped

    void start();
    void ready(const jaal::readiness& r);
    void flush();
    void emit(Event e) { if (emit_) emit_(std::move(e)); }

    // protocol (host_protocol.cpp)
    /// wl_display and wl_registry for a client of `d`; `gone` when it leaves.
    void greet(srv::Display& d, srv::Client& c, void (Host::*gone)(srv::Client&));
    void publish_globals();

    // peers (host_control.cpp)
    void publish_peer_globals();
    void bind_control(srv::Client& c, std::uint32_t version, id_t id);
    void send_apps(srv::Client& c, id_t control);
    void forget_peer(srv::Client& c);

    // peers: i4_input_v1 (host_input.cpp)
    void bind_input(srv::Client& c, std::uint32_t version, id_t id);
    /// An i4_input_device_v1. To the session it is a head that never says
    /// Hello: it is shown nothing, and what it types is routed as a head's
    /// is (the keyboard clients have is the last typist's; what it holds is
    /// let go when it leaves).
    struct Device {
        HeadId id;
        /// The last edge's serial: the next is one more.
        std::optional<std::uint32_t> serial;
        /// The last edge whose effects were written to clients (see
        /// HeadConn::input_flushed); 0: none.
        std::uint64_t flushed = 0;
        /// Its layout and repeat rate; no keymap until it sends one.
        link::up::Keyboard keyboard;
        /// keymap_names: the keymap built here, which `mods` are masks in.
        std::optional<Keymap> named;
        wm::Mods mods;
        std::set<std::uint32_t> buttons;
    };
    std::map<Key, Device> devices_;
    /// The session is holding input back (fx::Hold): Device::flushed and
    /// HeadConn::input_flushed stand still, for it has reached no client.
    bool holding_ = false;
    /// An edge with this serial: false (and the peer is gone) if out of order.
    bool edge(const Key& device, std::uint32_t serial);
    void drop_device(const Key& device);
    void send_cursor(const Key& device, const link::down::Cursor& c);
    /// What publish_cursor last said: a new device is told at once.
    link::down::Cursor cursor_;

    // peers: i4_presenter_v1 (host_presenter.cpp)
    void bind_presenter(srv::Client& c, std::uint32_t version, id_t id);
    /// An i4_output_v1. To the session it is a head that said Hello: it is
    /// sent the scene (fx::Scene) as nodes, and every frame in the first of
    /// the encodings it named that this frame can travel in.
    struct Output {
        HeadId head;
        std::uint32_t id = 0;  // its name in the session; 0 until ready
        std::string name;
        std::int32_t width = 0, height = 0;
        std::uint32_t scale = 120, refresh = 60000;
        /// The size the session was last told it has (at a ready).
        Size<space::Desktop> applied{};
        bool ready = false;
        /// i4_output_v1.encoding values, most wanted first.
        std::vector<std::uint32_t> encodings;
        /// The hevc encoding, if its decoder takes what this server makes.
        struct Hevc {
            std::uint32_t max_width, max_height;
            bool hardware;
        };
        std::optional<Hevc> hevc;
        /// The GPU layouts it samples in place (the buffer encoding).
        std::vector<link::up::Format> formats;
        std::uint32_t serial = 0;  // arrangements sent
        struct Told {
            fx::Node node;
            std::int32_t order = 0;
            /// Its `node` event was sent (a frame may come first).
            bool announced = false;
            /// Frames sent of it, and which content each was: shown names
            /// a frame by the first.
            std::uint32_t generation = 0;
            std::map<std::uint32_t, std::uint64_t> sent;
            /// Frames sent in place (the buffer encoding), not yet
            /// released: the application's memory is still being read.
            std::map<std::uint32_t, std::uint64_t> held;
            /// The newest content sent of it, and how far the session has
            /// been told this output reads nothing of (free_frames).
            std::uint64_t newest = 0, freed = 0;
            /// The commit its last frame was: Surface::damage says what
            /// changed since. None: it has no frame, or lost it.
            std::optional<std::uint64_t> seen;
            /// What the next frame may build on: `shadow`, when the last
            /// went as tiles from memory; `stream`, when it was read off
            /// the GPU. Else it stands alone.
            enum class Base : std::uint8_t { none, shadow, stream } base = Base::none;
            /// What the presenter holds; and the frame as last read, in
            /// the buffer's own stride.
            remote::Canvas shadow;
            std::vector<std::byte> read;
            /// The same for GPU buffers, and the video of this node.
            Encoder::StreamPtr stream;
            /// Alpha meant something in the last frame off the GPU.
            bool alpha = false;
            /// It asked for the next frame: that one is not to be lost.
            bool sure = false;
            /// Across a network the server has the frame clock: when the
            /// application was last let draw again, and the content it will
            /// be for next, when.
            std::chrono::steady_clock::time_point ticked{};
            struct Tick {
                std::chrono::steady_clock::time_point at;
                std::uint64_t content;
            };
            std::optional<Tick> tick;
        };
        std::map<wm::WindowId, Told> nodes;
        /// Application buffers described to it (the buffer encoding), each
        /// by its i4_buffer_v1.
        std::map<Key, id_t> buffers;
        /// Windows with a frame it was not sent, its link being full: each
        /// one's newest goes once there is room, the longest kept first.
        std::vector<wm::WindowId> behind;
        /// What may be on its way to it, across a network.
        Pace pace;
        [[nodiscard]] std::chrono::nanoseconds period() const {
            return std::chrono::nanoseconds{1'000'000'000'000 / std::clamp<std::int64_t>(refresh, 1'000, 1'000'000)};
        }
    };
    std::map<Key, Output> presenters_;
    std::uint32_t next_output_ = 1;
    /// What the session last said to draw (fx::Scene).
    std::vector<fx::Node> scene_;
    /// Bring `o` up to scene_: what changed, then `scene`.
    void send_scene(const Key& output, Output& o);
    /// `window`'s content, to `o`.
    void send_frame(const Key& output, Output& o, wm::WindowId window);
    /// The i4_buffer_v1 that is `buffer` to `o`, described if it is new to
    /// it. 0: not memory this output can read in place.
    id_t describe(const Key& output, Output& o, const Key& buffer, const AnyBuffer& b);
    /// An application's buffer is going: whoever was shown it in place is told.
    void buffer_gone(const Key& buffer);
    /// Tell the session which of `window`'s frames `o` no longer reads:
    /// all older than the oldest it holds in place.
    void free_frames(Output& o, wm::WindowId window, Output::Told& told);
    void drop_output(const Key& output);
    /// After peers were written to, or could be again: send what waited for
    /// room, and watch for room exactly while something waits.
    void settle_peers();
    void accept_peer();

    // peers: i4_manager_v1 (host_manager.cpp)
    void bind_manager(srv::Client& c, std::uint32_t version, id_t id);
    /// The connection `c` is, to the session.
    PeerId peer_of(srv::Client& c);
    std::map<srv::Client*, PeerId> peer_ids_;
    /// An i4_manager_v1, whoever manages.
    struct Manager {
        Key object;
        /// What it said since its last commit, and that commit's serial.
        std::vector<Saying> pending;
        std::optional<std::uint32_t> commit;
        /// Binding ids in use.
        std::set<std::uint32_t> bound;
        /// Its i4_manager_output_v1; 0: not sent, or destroyed.
        id_t output = 0;
        bool output_sent = false;
        std::string output_name;
        /// Each window it was told of: its i4_window_v1 (0: destroyed), and
        /// what it was told the window says of itself.
        struct Window {
            id_t object = 0;
            std::optional<wm::WindowInfo> info;
            Hints hints;
        };
        std::map<wm::WindowId, Window> windows;
        std::map<id_t, wm::WindowId> by_object;
        std::map<id_t, wm::WindowId> decorations;
    };
    std::map<ManagerId, Manager> managers_;
    std::uint32_t next_manager_ = 1, next_peer_ = 1;
    void inform(Manager& to, const Fact& f);
    /// Make `window`'s i4_window_v1 for `id`'s manager.
    void announce(ManagerId id, Manager& to, wm::WindowId window);
    void drop_manager(ManagerId id);
    /// What windows are told may be asked for (xdg_toplevel.wm_capabilities).
    std::uint32_t capabilities_ = kAllCapabilities;
    void send_capabilities(Surface& s);
    /// The last keymap read for its keysyms: heads tend to share one.
    std::optional<std::pair<std::string, Keysyms>> keysyms_;
    std::set<std::uint64_t> peers_writing_;  // keys watched for room
    std::map<std::uint64_t, Registration> peer_regs_;
    /// Every bound i4_control_v1, and those that asked for the app list.
    std::vector<Key> controls_, app_watchers_;
    /// tell requests the window manager has not answered: ticket -> who
    /// asked, and the serial they asked with.
    std::map<std::uint32_t, std::pair<Key, std::uint32_t>> tells_;
    std::uint32_t next_tell_ = 0;
    /// What can be launched (fx::Apps); nullopt until the first scan is in.
    std::optional<std::vector<link::App>> apps_;
    void bind_compositor(srv::Client& c, std::uint32_t version, id_t id);
    void bind_shm(srv::Client& c, std::uint32_t version, id_t id);
    void bind_xdg(srv::Client& c, std::uint32_t version, id_t id);
    void bind_seat(srv::Client& c, std::uint32_t version, id_t id);
    void bind_output(srv::Client& c, std::uint32_t version, id_t id);
    void bind_subcompositor(srv::Client& c, std::uint32_t version, id_t id);
    void bind_decoration(srv::Client& c, std::uint32_t version, id_t id);
    void bind_dmabuf(srv::Client& c, std::uint32_t version, id_t id);
    void bind_data_device_manager(srv::Client& c, std::uint32_t version, id_t id);
    void bind_syncobj(srv::Client& c, std::uint32_t version, id_t id);
    void bind_cursor_shape(srv::Client& c, std::uint32_t version, id_t id);
    /// The pointer's look, to the session (which dedups and tells heads)
    /// and to every input device.
    void publish_cursor(link::down::Cursor c);
    /// A cursor surface committed: copy its (small) image out and give the
    /// buffer straight back, so a client's cursor never waits on a head.
    void cursor_committed(Surface& s);
    /// Explicit sync: commit `n` of `s` has its acquire point signalled.
    void acquired(Surface& s, std::uint64_t n);
    /// A ready commit `n` replaces everything still staged (released unshown).
    void supersede(Surface& s, std::uint64_t n);
    /// `buffer` is now the window's content (or none: detached).
    void show(Surface& s, std::optional<id_t> buffer, std::optional<SyncPoint> release,
              const std::vector<id_t>& frames, std::map<HeadId, std::uint64_t> inputs, std::uint32_t answers);
    /// Every head's input_flushed, now: what a commit read now may have seen.
    [[nodiscard]] std::map<HeadId, std::uint64_t> inputs_sent() const;
    /// Loop tokens for acquire waits: [kSyncBase, kSyncBase + kSyncSpan),
    /// below the heads' range.
    static constexpr std::uint64_t kSyncBase = 1u << 8;
    static constexpr std::uint64_t kSyncSpan = (1u << 16) - (1u << 8);
    /// Offer the current selection to `c` (its data devices), or none.
    void offer_selection(srv::Client& c);
    void set_selection(std::optional<Key> source);
    void send_feedback(srv::Client& c, id_t feedback);
    void rebuild_format_table();
    void committed(Surface& s);
    void destroyed(Surface& s);
    void forget(srv::Client& c);
    Surface* surface(srv::Client* c, id_t id);
    Surface* surface(wm::WindowId w);
    void answer_frames(srv::Client& c, const std::vector<id_t>& frames, std::uint32_t time);
    void release_held(Surface& s, std::uint64_t shown);

    // heads (host.cpp)
    void accept_head(const transport::Fd& listener, const transport::Key* key);
    void read_head(HeadId id);
    void drop_head(HeadId id);
    void rewatch(HeadId id);

    // launches (host.cpp)
    void reap(LaunchId id);
    struct Running {
        jaal::platform::native_process process;
        std::optional<Registration> exit;
    };
    std::map<LaunchId, Running> launches_;
    LaunchId next_launch_{1};

    Options options_;
    std::optional<Keymap> keymap_;
    transport::Fd listener_;
    std::optional<Registration> listener_reg_;
    transport::Fd remote_listener_;
    std::optional<Registration> remote_listener_reg_;
    transport::Fd peers_listener_;
    std::optional<Registration> peers_listener_reg_;
    /// Their datagram lane, on the same port; and those who may use it.
    std::optional<transport::DatagramSocket> peers_udp_;
    std::optional<Registration> peers_udp_reg_;
    std::map<srv::Client*, transport::NetworkCarrier*> carriers_;
    void read_peers_udp();
    /// Wakes for the next tick of a far output, or for its brake.
    transport::Fd clock_;
    std::optional<Registration> clock_reg_;
    std::optional<std::chrono::steady_clock::time_point> clock_at_;
    void tick();
    void set_clock();
    /// Frames to remote heads, by datagram (the same port as --remote, UDP).
    std::optional<transport::DatagramSocket> udp_;
    std::optional<Registration> udp_reg_;
    void read_udp();
    /// A frame to a remote head: by datagram (fragmented, with parity) once
    /// it is reachable on UDP, else on its link. false: the link is dead.
    bool send_frame(HeadConn& h, wm::WindowId window, const std::vector<std::byte>& bytes);
    std::function<void(Event)> emit_;
    std::function<jaal::result<Registration>(int, jaal::interest, std::uint64_t)> watch_;

    std::map<std::uint64_t, Registration> wayland_;
    std::map<HeadId, HeadConn> heads_;
    HeadId next_head_{1};
    std::uint32_t next_window_ = 1;

    // Declared before everything that can hold a Timeline (surfaces' staged
    // and held release points, timelines_): destroyed after them.
    Syncobjs syncobjs_;
    /// Heads across a network: client GPU buffers to video, on the GPU.
    Encoder encoder_;
    std::map<Key, std::unique_ptr<Surface>> surfaces_;
    std::map<Key, AnyBuffer> buffers_;
    std::map<Key, Params> params_;
    /// wl_regions: the rectangles added. One that had any subtracted holds
    /// none (it is only asked whether it is a whole surface).
    std::map<Key, std::vector<remote::Rect>> regions_;
    std::map<Key, Positioner> positioners_;
    /// Ask the session where popup `s` goes. false: its parent is not there.
    bool ask_popup(Surface& s, std::optional<std::uint32_t> token = std::nullopt);

    // linux-dmabuf: what the heads can sample in place, as the format table
    // the protocol shares by fd (16 bytes per entry: u32 fourcc, u32 pad,
    // u64 modifier), and the render node clients should allocate on.
    std::vector<link::up::Format> formats_;
    wl::OwnedFd format_table_;
    std::uint32_t format_table_size_ = 0;
    std::uint64_t main_device_ = 0;  // dev_t of the render node
    std::optional<std::uint32_t> dmabuf_global_;  // the registry name, while advertised
    std::uint64_t next_buffer_id_ = 1;

    // linux-drm-syncobj, kept by the session itself (syncobj.hpp): client
    // timelines by protocol object; acquire waits, by the eventfd's token.
    // Advertised while clients may render on the GPU (dmabuf is offered).
    std::map<Key, std::shared_ptr<Timeline>> timelines_;
    struct Waiting {
        Surface* surface;
        std::uint64_t commit;  // which of its commits (Surface::commits)
        wl::OwnedFd event;
        Registration reg;
    };
    std::map<std::uint64_t, Waiting> waits_;  // token -> the acquire it waits for
    std::uint64_t next_wait_ = 0;
    std::optional<std::uint32_t> syncobj_global_;
    std::vector<std::pair<srv::Client*, id_t>> feedbacks_;  // to re-send on change
    std::map<wm::WindowId, Key> windows_;
    struct Seat {
        std::vector<std::pair<id_t, std::uint32_t>> keyboards;  // id, version
        std::vector<std::pair<id_t, std::uint32_t>> pointers;  // id, version
        std::vector<id_t> data_devices;
    };
    std::map<srv::Client*, Seat> seats_;
    /// Every client's wl_output objects (id, version): surfaces enter them,
    /// and a scale change is re-announced on them.
    std::map<srv::Client*, std::vector<std::pair<id_t, std::uint32_t>>> outputs_;
    void enter_outputs(Surface& s);

    // The clipboard. A source is a client's offer of data in some MIME
    // types; the selection is at most one source; every other client reads
    // it through its own wl_data_offer, created when it gains keyboard
    // focus (what every compositor does: no snooping by unfocused clients).
    struct DataSource {
        std::vector<std::string> mime_types;
    };
    std::map<Key, DataSource> sources_;
    std::optional<Key> selection_;
    /// Offers handed out for the selection, so they can be told when it
    /// changes (a stale offer's receive is dropped, not forwarded).
    std::map<Key, Key> offers_;  // offer -> the source it reads
    Surface* keyboard_focus_ = nullptr;
    Surface* pointer_focus_ = nullptr;
    /// The surface the pointer-focused client set as its cursor, if any.
    Surface* cursor_surface_ = nullptr;
    wm::Mods mods_;
    /// The typing head's exact xkb state; until a head sends one, masks
    /// are derived from mods_ in the session's own keymap.
    std::optional<link::up::Modifiers> xkb_mods_;
    std::int32_t repeat_rate_ = 25, repeat_delay_ = 600;
    /// Keys down right now, for wl_keyboard.enter's array.
    std::vector<std::uint32_t> pressed_;
    void send_modifiers(srv::Client& c, id_t keyboard);
    void send_keymap(srv::Client& c, id_t keyboard, std::uint32_t version);

    srv::Display peers_;
    srv::Display display_;  // last: destroyed first; its teardown reads the maps above
};

}  // namespace i4::server
