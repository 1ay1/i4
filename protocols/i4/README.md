# The i4 link protocol

**Status: all four roles are served** (the presenter with the raw, tiles,
buffer and hevc encodings). These files define the protocol
`docs/DESIGN.md` describes.
i4d serves them on its peers' socket (below), and with `--peers-remote
tcp:HOST:PORT` across a network: the control and blob lanes over TCP, and the
datagram lane over UDP on the same port, where it gets through.
`i4-conform --control`, `--input`, `--presenter` and
`--manager` check them against a real i4d, the last three over the
network too (`--across`). `i4-head --peers` uses all four, on this machine or
(`--peers tcp:HOST:PORT`) across a network; without that, it and i4d still
speak the older link (`include/i4/link/protocol.hpp`). The build turns this
XML into C++ types and compiles them with every other protocol.

Until a peer claims the session, a window manager inside i4d arranges it: an
i3, whose tree i4-head holds a replica of. `holder` calls it `none`, so a
plain `claim` takes over from it, unless somebody is at an i4-head: then it
is `other`, and is taken over with `claim(replace)`. A chord given at an
i4-head takes the session back. When a managing peer leaves, the one inside
goes on if there is an i4-head, and otherwise nobody manages.

`i4-wm` is the same i3 as a peer (`src/manager/`): it claims a session nobody
manages, here or across a network, and with `--replace` takes one somebody
does. It keeps its tree in the session's properties `i3.0`, `i3.1`, ..., so the
next one to manage goes on from it; one built from another `wm::State`
ignores them and arranges the windows afresh. `i4-conform --wm` is its test.

Not yet as the control XML says: `spawn` ignores `output`; and the app list
is scanned once, at start.

The words of both, the one inside i4d and i4-wm, are i3-msg's, in and out as
UTF-8 text:

| `name` | `body` | `told` carries |
|--------|--------|----------------|
| `command` | i3 commands (`split v; exec foot`) | nothing if all ran; else what was wrong, a line each (`at 13: ...` for a typo, when none ran; `2: ...` for the second command) |
| `get_tree` | (empty) | every workspace in i3's notation, the focused one in brackets, cut at 2048 bytes |
| anything else | | `unknown message: NAME` |

`i4-watch --run "CMDS"` is exactly these two, one after the other.

Not yet as the manager XML says, each for want of something not built:

- The session has one output, which every presenter and head shows. It is
  the one `output` a manager is told of, and `local` is never sent.
- Decorations are accepted and drawn by nobody. `decoration` does nothing:
  every window whose `decoration_hint` is not `client_only` is told to draw
  none.
- `hide(cold)` is `hide(warm)`, and neither slows a window down.
- `origin` and `asks(attention)` are never sent, and `keyboard` is only ever
  `window` or `none` (there are no layer surfaces).
- `binding` names keys typed on an i4-head too, but what that head's own
  bindings take never reaches a peer that manages.

Not yet as the input XML says, each for want of something not built:

- `stamp` is accepted and waits for nothing: a commit is in the same ordered
  lane as the input stamped with it, and arrives before it. Only `position`
  datagrams (not sent yet) will need it.
- `touch_*`, `text`, `preedit` and `delete_surrounding` reach nobody (i4d
  has no `wl_touch` or text-input yet). Their serials are counted.
- Every device is at the session's one output, whatever `get_device` names.
- `repeat` takes effect with the device's keymap, not alone.
- `text_field` is never sent.

A frame goes to an output in the first encoding it named that the frame can
travel in: `buffer` (a wl_shm pool, or a GPU buffer in a layout the output
named with `format`), `tiles`, `hevc`, `raw`; the application's damage since
that output's last frame comes before it. An output that named both `tiles`
and `hevc` is sent `hevc` when most of an opaque window is new and its
decoder is `hardware`, and `tiles` otherwise, whichever it named first.

Not yet as the presenter XML says:

- `hevc` is the one video produced: lossless 4:4:4, 8 bits, so it is always
  `exact`. It takes an NVIDIA GPU. An output that names another video, or
  `hevc` with 4:2:0, is sent the next encoding it named.
- Only a session that peers or heads can reach over a network
  (`--peers-remote`, `--remote`) reads GPU buffers, and only with that GPU.
  In any other, one reaches an output only in place: applications are
  offered GPU layouts only while every output samples them, and a GPU
  buffer made before an output that cannot sample it joined is not shown
  there.
- The session's one output is as big as the last `mode` any presenter made
  ready, for all of them. Applications render at the largest `scale` of any
  of them, to the nearest whole one.
- What a later `ready` adds (an encoding, a `format`) stays: nothing an
  output takes is taken back.
- `scene` comes to the session's manager too, for its own commits: such a
  head ignores it.
- The server has the frame clock only for an output across a network: there
  an application may draw again a refresh of the output after it last might,
  and what is sent and not yet `shown` is bounded by what the path carries
  (`src/server/pace.hpp`). On one machine a frame callback fires on `shown`.
  The times in `shown` are not used by either: the clock is not in phase with
  the output's, and there is no presentation feedback.
- Nodes are windows' main surfaces and their popups: no subsurface, layer or
  decoration nodes (title bars are not drawn). `source` and `settled` are
  never sent.
- `resume` is not honoured (`token` is sent, never accepted), and
  `refresh` ignores `have`: the next frame stands alone.
- A frame's `serial` is the arrangement in force when it is sent.

| File | Role | Globals |
|------|------|---------|
| `i4-manager-v1.xml` | decide where windows go | `i4_manager_v1` |
| `i4-presenter-v1.xml` | show the session on a screen | `i4_presenter_v1` |
| `i4-input-v1.xml` | type and point into it | `i4_input_v1` |
| `i4-control-v1.xml` | start programs, talk to the manager | `i4_control_v1` |

A peer binds the roles it wants. A head binds all four. A window manager
binds `i4_manager_v1` (and `i4_control_v1` to start programs) and never
touches a pixel. The XML is the contract; this file adds only what XML
cannot say: how the messages are carried.

## Where the manager role comes from

[river](https://github.com/riverwm/river) splits the window manager out of
the compositor with `river-window-management-v1`, and it is stable and in
use. `i4-manager-v1.xml` was checked against it (river `main`, protocol
version 7).

Taken from it:

| river | here | why |
|-------|------|-----|
| `stop` / `finished` | the same | a manager cannot destroy itself while `window` events with new objects are on their way |
| input waits for the manage sequence after a binding | `binding(serial)` / `handled(serial)` | the key typed right after a chord meets what the chord did |
| `op_start_pointer`, `op_delta`, `op_release` | `grab`, `drag`, `drag_end` | a move asked for by the window's own title bar has no binding to hang motion on |
| `river_decoration_v1` | `i4_decoration_v1` | a presenter that knows no window manager must still show tabs and title bars |
| one manager for the session; a second is told `unavailable` | one manager; others wait, hearing everything (`claim`, `holder`) | one tree for one person, on however many screens; and a successor already knows it all |
| layer-shell focus events, `session_locked` | `keyboard(who)` | the manager must know a launcher or lock screen has the keyboard |
| `set_borders(edges, ...)` | `border(edges, ...)` | i3's `hide_edge_borders` |
| `propose_dimensions(0, 0)` | `place` with size 0 | a dialog chooses its own size |
| `decoration_hint`, `set_capabilities`, `window_interaction`, `stop_repeat`, `pointer_warp`, `show_window_menu_requested` | `decoration_hint`, `capabilities`, `interacted`, `binding(interrupted)`, `warp`, `asks(menu)` | the same reasons |

Different on purpose:

- **river's manager answers when asked** (`manage_start` ... `manage_finish`,
  then `render_start` ... `render_finish`), and a request outside a sequence
  is a protocol error. Here a manager commits whenever it likes and numbers
  its commits, because it may be a network away from the server and inside
  the head, deciding in the frame of the keypress. What river's render
  sequence gives (place a window only once its real size is known) is done
  with `hide`, `dimensions`, `place`, `show`; what frame perfection needs is
  `settled`.
- **river's manager is a Wayland client** and decorates with `wl_surface`s.
  Here a manager is not a client of the application socket; a decoration's
  pixels travel on the link as every other frame does.
- **river has seats.** Here a session has one keyboard focus, and devices
  belong to outputs.

Not taken yet, and fitting later as new requests: clip boxes, tearing
(`presentation_mode`), eating the next unbound key, watching modifiers,
capture-session counts, touch-point operations distinct from the pointer's.

## On one machine

The link is a Unix stream socket, `$XDG_RUNTIME_DIR/i4-link`, mode 0600. It
speaks the Wayland wire format, little-endian, with nothing added: connect,
`wl_display.get_registry`, bind. Any Wayland client library works, and
`wayland-scanner` generates bindings from these files.

While the older link still holds that name, the socket is
`$XDG_RUNTIME_DIR/i4-peers.<display>` (`i4d --peers NAME` to choose):
whatever runs inside a session finds it at `i4-peers.$WAYLAND_DISPLAY`.

It is a different socket from the one applications use
(`$XDG_RUNTIME_DIR/wayland-N`). The four globals are never advertised
there.

Arguments of type `fd` are file descriptors, passed as Wayland passes them.
A frame's pixels are the application's own memory.

## Across a network

Three lanes. Only the first is required.

| Lane | Carries | Without it |
|------|---------|-----------|
| control | every message that has no `fd` argument, as a Wayland stream | (required) |
| blob | every message that has an `fd` argument, with the bytes | (required when there are no descriptors) |
| datagram | blobs in fragments; the newest positions; copies of recent control bytes | everything uses the first two |

### The rule for `fd`

Where descriptors cannot travel, **an `fd` argument is the bytes the
descriptor would have held.** A message with one or more `fd` arguments is
never sent on the control lane. It is sent as a *blob record*: the message
and its bytes together.

```
blob record
  u64  born                     which object the messages are for (below)
  u32  message_bytes            a multiple of 4
  u32  payloads                 the number of fd arguments in the messages, in order
  u32  payload_bytes[payloads]
  u8   messages[message_bytes]  whole Wayland messages, one or more, all for one object
  u8   payload[...]             payload 0, then payload 1, ...; no padding
```

All integers are little-endian. The messages are encoded exactly as on the
control lane; an `fd` argument takes no bytes there, as in Wayland.

A record is delivered when it is complete, and is **not ordered** against
the control lane or against other records. The protocol is written so that
none needs to be: a frame names its node, generation and arrangement, and a
frame for a node not yet announced is kept until it is.

Wayland reuses object ids, so an id alone does not say which object an
unordered record is for. `born` does: it is the control lane offset, on
the side that created the object, just past the message that created it
(the `bind`, the `get_device`, the `get_decoration`). Both sides know that
number. The receiver:

- has an object with that id and that birth: applies the record;
- has not yet read its peer's control lane as far as `born`, and the
  sender is the side that created the object: keeps the record until it
  has;
- otherwise drops it. The object is gone.

A server sends `i4_output_v1.damage` events in the same record as the
`frame` they describe, before it.

The `buffer` encoding (`frame_buffer`, `i4_buffer_v1`) needs real
descriptors and is negotiated only on one machine: across a network an
output may name it, and is sent the next encoding it named. A `raw` frame
crosses with the `zstd` flag.

A presenter whose link is still full with older frames is sent no more:
frames are skipped, never queued, and the newest follows once there is
room.

### Stream carriers (TCP, WebSocket)

Inside the sealed link each packet is `u32 length` + bytes, as today
(`src/transport/channel.hpp`; a WebSocket carrier is not written yet). The
first byte of a packet names its lane:

```
0x00  control   the rest is whole Wayland messages
0x01  blob      the rest is one blob record
0x02  frame     u32 number, u32 after, u32 object, u32 node, then one blob
                record, or nothing: it was sent on the datagram lane
```

`0x02` is only sent once the datagram lane is in use (below).

The control lane's bytes are counted from 0 in each direction; that offset
is what the datagram lane's tail and ack refer to.

### The datagram lane (UDP, WebTransport datagrams)

Each datagram is sealed as today (`src/transport/datagram.hpp`): `u64 token |
u64 packet number | ChaCha20-Poly1305(payload)`, at most 1200 bytes of it all.
The connecting side speaks first, and every 50 ms after; the lane is in use
once the server has heard it. The payload is sections, back to back, to the
end of the datagram:

```
section
  u8   kind
  u8   0
  u16  length
  u8   body[length]
```

| Kind | Body | Meaning |
|------|------|---------|
| 1 fragment | `u32 after` + `u32 object` + fragment header + bytes | a piece of a blob record that holds a frame (below) |
| 2 tail | `u64 offset` + whole Wayland messages | a copy of the sender's control lane from `offset` |
| 3 ack | `u64 offset` | the sender has every control byte of the peer's below `offset` |
| 4 position | `u64 born` + `u32 sequence` + one Wayland message | `motion`, `touch_motion` or `drag`, for the object `born` names (as in a blob record; never kept, only applied or dropped); apply only if `sequence` is newer than the last applied for that object (and finger) |
| 5 hello | empty | "I am here", when there is nothing else to say (i4 sends an ack) |

A receiver skips kinds it does not know. i4 does not send `position` yet:
motion is in the tail like the rest.

**Tail.** A sender repeats the control bytes its peer has not acked, oldest
first, as many whole messages as fit, when it has sent new ones (twice) and
with every hello. The receiver splices them in by offset, drops what it
already has, and ignores a tail that starts past it. The stream stays the
truth and still carries every byte; the tail only gets there first. One lost
packet therefore delays a key, a commit or a `shown` by nothing.

The tail never passes a blob record on the stream (a keymap, say): control
bytes after one are not repeated until the peer has acked past it, which it
can only have done by reading the stream. So nothing overtakes what it may
depend on. Frames, which depend on nothing but frames, do not stop it.

**Fragments.** Only records that hold a frame go by datagram, and not those
above 128 KiB (a socket's usual buffer holds no larger burst). They are cut
and protected as today (`src/remote/frames.hpp`):

```
fragment header (20 bytes)
  u32  frame        its number: from 1, rising by one per frame sent once the lane is in use
  u32  node         the node the frame is for
  u16  index        < data_count: data; else parity of group (index - data_count)
  u16  data_count
  u32  total        the record's bytes
  u16  group        data fragments per parity; the top bit (interleaved) is always set
  u16  chunk        a full data fragment's bytes
```

Fragment `i` is in group `i % groups`; each group's parity is the XOR of its
fragments, so one loss in a group is rebuilt on arrival. A record of one
fragment is sent three times. (i4 uses groups of 8; choosing it from the loss
is later work.)

**Order and loss.** `after` is the number of the frame of that node this one
builds on: the last one sent, or 0 if it stands alone. Its top bit says that
one went on the stream. The receiver, for each output (`object`) and node:

- passes on a frame that stands alone, or whose `after` was the last passed on;
- drops one with a lower number than the last passed on;
- keeps any other until what it builds on arrives.

Every frame is also announced on the stream (packet `0x02`), so that one that
was lost whole, with none after it, is missed too. When something is missing,
is not on the stream, and nothing has arrived for the node for 25 ms, the
frame is lost: the presenter sends `i4_output_v1.refresh`, again after 250 ms,
500 ms and so on, five times at most. The answer stands alone and goes on the
stream, so a path that loses every datagram still shows every window.

The first numbered frame of a node goes on the stream, with `after` 0: it may
build on one sent there before the lane was in use.

## Frame encodings

`i4_output_v1.frame` carries `size` bytes in one of:

**raw.** `width * height * 4` bytes: B, G, R, A, premultiplied, rows tight,
top row first. With the `zstd` flag, one zstd frame of exactly that. Every
presenter takes it.

**tiles.** Lossless. Only what changed since the last frame this presenter
was sent.

```
u16  tile            a tile's side in pixels, 8..512
u16  flags           bit 0: a move comes first
i32  x, y, w, h, dy  only with bit 0: rows y..y+h of columns x..x+w take
                     what was dy rows below them (dy < 0: above) before
                     this frame. Applied before the tiles.
u32  count
u32  index[count]    tile indices, row-major over ceil(width / tile) columns, rising
u32  raw_bytes       the tiles' pixels once decompressed; at most 256 MiB
u8   zstd[...]       one zstd frame: each listed tile's pixels in order, as raw,
                     rows tight (tiles on the right and bottom edges are smaller)
```

With the frame's `alone` flag every tile is listed and no earlier frame is
needed.

**h264, hevc.** Annex-B access units. **av1.** One temporal unit. `alone`:
decodes without any earlier frame. Without `exact` the picture is close,
and an exact frame follows once the node holds still.

## Limits

- A control message is at most 4096 bytes; an `array` argument at most 2048.
- A blob record is at most 96 MiB, and holds at most 28 payloads.
- Ids (output, window, node) are 32-bit, start at 1, and are never reused
  in a session. 0 always means "none".
- Serials and generations are compared as serial numbers: `a` is newer than
  `b` when `(a - b) mod 2^32` is below `2^31`.
