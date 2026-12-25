# i4d as an open display server

**Status: the protocol is written and its four roles are served, and i4-head
can use them (`--peers`), on one machine and across a network.** The four roles are specified in
`protocols/i4/` (XML, plus `README.md` for how messages are carried and for
what is served short of the XML), validated by
`wayland-scanner`, compiled as libwayland's own generated C (a ctest), and
compiled into C++ types by the build. i4d serves all four on a second
socket. `i4-wm` is a window manager over it, and `i4-head --peers` a whole
head, window manager included; without that flag i4-head still speaks the
older link. `ARCHITECTURE.md` describes what runs; this describes where the server is going, and why.

## Goal

i4d becomes what the X server was: mechanism with a public protocol, and no
policy. A window manager is a client. A head is a client. Either can be
written by anyone, in any language, on any platform (Linux, macOS, Windows,
Android, iOS, a browser), without linking a line of i4.

The test of the design is concrete:

- a working window manager in under 200 lines of Python, and
- a working head in a browser tab,

both written against the published protocol only, both run in CI.

## What stops this today

- **Policy is in the server.** i4d runs `wm::apply` as the authority on the
  i3 tree (`src/server/session.cpp`). Another window manager means another i4d.
- **A head must be i4's C++.** It predicts keypresses by running the same
  `wm::apply` on a replica (`link/predict.hpp`), so it links `wm` and `link`.
- **The wire is not a contract.** It is derived from C++ structs
  (`link/wire.hpp`) and checked by fingerprint at Hello: any change to any
  struct locks out every other peer.
- **A window is one image.** Subsurfaces, popups and layer-shell surfaces
  are not shown, because the link has no way to say where they go.

## The rule

> **The server stores the arrangement. It never computes it.**

i4d knows which windows exist, where each one is, in what order, which is
visible and which has the keyboard, exactly as the X server does. It decides
none of it. It holds no tree, no layout, no bindings file, no border colour
and no animation.

What the server does keep, because only it can: the Wayland protocol toward
apps, client buffers, configure/ack, popup positioning, hit-testing, focus
delivery, selections, frame callbacks, encoding, and starting processes.

`cmake/layering.cmake` gets a new line to hold it: **`server` may not include
`i4/wm/`.**

## Roles

A peer of the server takes one or more roles. Each is a separate interface;
a peer binds only what it needs and what its key allows.

| Role | It hears | It says | How many |
|------|----------|---------|----------|
| **manager** | windows appear, change, ask, close; outputs; its bindings firing; what has the keyboard | place, show, stack, focus, close; bindings; decorations; properties | one per session (others may wait) |
| **presenter** | the scene on its outputs; frames | its outputs; shown / released / refresh | any number |
| **input** | the cursor's look; whether a text field is active | keys, pointer, touch, text | any number |
| **control** | the app list; replies | spawn; a message for the manager | any number |

- **i4-head** takes all four and embeds the i3 tree (`wm`, unchanged), to be
  the session's manager. The manager then sits where the keyboard is, so
  window management is instant with nothing to predict and nothing to
  reconcile. `link/predict` and the replica are deleted.
- **i4-wm** is the same `wm` code as a standalone manager, run beside i4d.
  It serves heads that only present: a browser tab, a phone, a TV.
- **A third-party window manager** takes `manager` and nothing else. It
  never touches a pixel.
- **A third-party head** takes `presenter` + `input`. It never sees a tree.

**A session has one manager, for every output.** Two heads attached at once
are two monitors of one desk: one tree, one set of workspaces, one keyboard
focus. Moving a window from the laptop to the phone is one move in that
tree.

- A peer becomes the manager with `claim`. If somebody already manages, only
  `claim(replace)` is given: `wm --replace`.
- Any number of peers may bind the role and wait. They hear everything the
  manager hears and arrange nothing, so whoever takes over knows the
  session already.
- When the manager goes, the windows stay where it put them, and the first
  to `claim` carries on from the tree in the session's properties.
- A new window is the manager's to place. If the program was started for an
  output (`spawn`), the window says so (`origin`).
- A window whose output is gone runs on, unshown, until the manager places
  it on another.

**The manager follows the person.** Window management is instant only on the
head the manager is in; keys typed on another head go to it as bindings, by
way of the server. So an i4-head that is typed on while another i4-head
manages takes over: `claim(replace)`, once, and it is instant from then on.
The tree does not move, because it is in the session. This is i4-head's
choice and not the protocol's: started with another window manager in
charge, it is told not to claim, and only presents.

## Objects

- **Session.** The root. Outlives every peer.
- **Output.** Made by a presenter: logical size, scale, refresh, what it can
  decode. It survives a dropped connection for a grace period, so a phone
  changing networks comes back to the same output.
- **Window.** What the manager decides about: an `xdg_toplevel` (later an
  X11 window). Facts the server reports: app id, title, pid, parent, min and
  max size, what it asks for (fullscreen, maximise, move, resize, attention).
- **Node.** A rectangle of pixels in the scene. A window's main surface is a
  node; each subsurface and popup is a child node; a layer-shell surface or a
  drag icon is a node with no window; a decoration is a node whose pixels
  come from a manager. Presenters know only nodes.
- **Content.** The stream of frames of one node.
- **Property.** Named bytes on the session or a window. The
  server stores them and does not read them. A manager keeps its tree here,
  so it can crash, be replaced, or move to another head and find the layout.

Ids are 32-bit, never reused within a session. A request naming a dead object
is ignored, never an error: the peer could not have known.

## The manager

The split itself is not new: [river](https://github.com/riverwm/river) runs
its window manager as a separate program over `river-window-management-v1`,
and that protocol is stable and in use. The manager role here was checked
against it; `protocols/i4/README.md` lists what was taken and what differs.
The difference that matters: river's manager answers when the compositor
asks, beside it on one machine. This one may be a network away from the
server and inside the head, so it commits when it likes and numbers its own
commits.

State changes are batched in both directions, so no half-arranged frame is
ever shown.

```
server  -> manager   window 7 appeared, title, hints ...   update
manager -> server    place 7 ..., place 4 ..., focus 7     commit 12
server  -> apps      configure (the new sizes)
server  -> presenters  the new arrangement                 scene S
apps    -> server    ack, commit buffers at the new size
server  -> presenters  frames tagged S ...                 settled S
server  -> manager                                         settled 12
```

- Per window, pending until `commit`: `place(output, x, y, w, h)`,
  `show` / `hide`, `raise`, `stack_above(window)`, `states(tiled,
  fullscreen, ...)`, `decoration`, `border(edges, width, argb)`. Per manager:
  `focus(window)`. At once: `close`, properties.
- A new window is hidden until its manager shows it. `place` with size 0
  lets it choose its own; the manager then hears `dimensions` and places it
  where that size belongs before anyone sees it.
- **The manager numbers its own commits.** It does not wait to be told a
  serial, so the head it lives in can stamp input with the commit it was
  made under (see Input) in the same frame.
- `expect(output, w, h)`: the size the next new window will probably get
  (one started for that output, or with none named, any).
  The server configures a new window with it at once and tells the manager;
  the manager's commit usually confirms it. Without this a manager across a
  network adds a round trip before an app learns its size. The server
  stores a rectangle; it still computes nothing.
- A hidden window is kept **warm** unless the manager says `cold`: it still
  draws, a few times a second,
  and the presenter keeps its last frame. Switching workspace shows that
  frame at once and the current one a round trip later, not a blank.
- A frame carries the serial of the arrangement it was drawn for.
  `settled` says every
  visible window has drawn for S, or 100 ms passed. A presenter may wait for
  it (frame-perfect) or move at once and stretch old pixels (i4-head's
  springs). The server provides the fact; the presenter picks.
- A window that maps with no manager attached runs unshown at the size it
  chose. A manager that attaches is sent every window, then `update`.
- **Bindings** work as X key grabs do. `bind_key` (an evdev code),
  `bind_sym` (a keysym, so a binding means the same letter on every head's
  layout) and `bind_button`; matching input from any head's devices is
  consumed and comes to the manager as `binding(serial, id, pressed)`. An
  i3 mode is a different binding set in the next commit.
- **Input waits for the manager's answer.** After a `binding` the server
  holds later input from that output until `handled(serial)`, at most
  200 ms. The key typed right after a chord meets what the chord did. For
  its own head's keys a manager needs neither: it sees them first.
- **Interactive move and resize** is `grab(output, cursor)`: the manager
  gets every pointer position as `drag` until the buttons are up. It answers
  a bound button, a press on a decoration, or a window asking to be moved by
  its own title bar.
- `keyboard(who)` says what has the keyboard when it is not the window the
  manager focused: a launcher, a lock screen. A
  layer surface that keeps the keyboard has it over the focus, not instead
  of it; the focus returns by itself.
- **Look.** `border` is enough to show the focus on any head. Anything
  richer (a title bar, tabs) the manager draws and hands over as pixels: a
  **decoration**, which presenters show like any node. i4-wm serving a
  browser tab gets its tabs that way. A manager in its own head draws its
  chrome directly and sends decorations only if other presenters should
  show them. The server draws nothing in either case.
- The manager's own attributes are not echoed to its own connection. An
  embedded manager applies its decision locally in the frame of the keypress
  and tells the server; nothing comes back to overrule it.

## The presenter

A presenter is a display list player: draw these nodes, in this order, at
these rectangles, with their newest content.

- An output is described by `mode(w, h, scale, refresh)`, one `encoding`
  per way it takes frames, one `format` per GPU layout it samples, `ready`.
- Scene events per node: added (parent, window), geometry (rect, order,
  transform, source crop), border, removed; then `scene(serial)`.
- A **frame** is a header and pixels that travel together: `node,
  generation, serial, input, size, scale, encoding, flags`, with its damage
  before it. `input`
  is the number of the last input the client had been given when it drew.
  On one machine the header is an event and the pixels are fds; across a
  network the header leads the payload on the blob or datagram lane, so a
  frame never waits for the control stream. A frame for a node not yet
  announced is held (the newest only) until it is.
- `shown(node, generation, arrived, presented)`: when the frame reached the
  head and when it reached the screen, on the head's clock. It becomes real
  `wp_presentation` feedback, and it is what the server paces and
  rate-controls from (see Fast). `released(node, generation)` for buffers
  sampled in place. `refresh(node, have)` asks for a frame the head can
  decode from what it still holds.

Encodings are negotiated per output; the server picks per frame.

| Encoding | Payload | Needs |
|----------|---------|-------|
| `raw` | BGRA8888 premultiplied, optionally zstd | nothing. **Every presenter takes it; the server always can.** |
| `buffer` | the client's own memory, shm or dmabuf, in place | file descriptors (same machine). Zero copy, as today. |
| `tiles` | changed tiles, zstd, plus a row move for scrolling | today's `down::Encoded` |
| `h264`, `hevc`, `av1` | access units | a decoder; chosen for large changes, as today |

For each codec a presenter says what its decoder really does: chroma (4:2:0
or 4:4:4), bit depth, largest size, hardware or software. Most phones decode
4:2:0 only; the server plans around that (see Fast) instead of refusing.

Per-presenter state (the shadow it is diffed against, video streams,
backlog) stays per presenter, and each presenter's encoding runs off the
server's loop: a slow head slows nobody else. v1 frames are sRGB; other
colour spaces arrive later as an added event.

Nodes instead of one image per window keeps the zero-copy path (nothing is
composited on the server) and lets a video subsurface travel as video while
the page around it travels as tiles.

## Input

- Keys are evdev codes with the head's XKB keymap, as today. Every platform
  maps into them once (`src/head/keys.hpp` is that table for mayag).
- An input device belongs to an output: its positions are in that output's
  pixels. Its keys meet the manager's bindings first.
- The pointer is sent in output coordinates. **The server hit-tests**: it
  has the scene, the stacking and each surface's input region. A head never
  needs to know what a subsurface is to deliver a click.
- **Input is stamped with the commit it was made under**, and the server
  applies it only after that commit. A managing head that has just focused
  window 7 and then sees a key will have that key typed into 7, even if
  the key's datagram overtakes the commit.
- Edges (key, button, touch down and up, text) are numbered and never lost.
  Positions (pointer motion, touch motion) are absolute, so only the newest
  matters: they go by datagram and are never resent.
- Key repeat runs in the client, from the rate and delay it was given.
  Network jitter never shows in a held key.
- **Touch is first-class** (`down`, `motion`, `up`, `cancel`, by id), and so
  is **text** (`commit(utf8)`, `preedit`), delivered through
  `zwp_text_input_v3`. A phone's keyboard produces strings, not keycodes.
- The cursor's look (shape, image or hidden) is an event; the head draws it
  on its own cursor plane, as today.
- What a manager needs for focus policy (`pointer entered window`, `window
  interacted with`: one event for click, touch and pen) it hears without
  consuming.

## Fast

"Works like native" is three promises, each measured and each a test:

1. **What the head can answer alone never waits for the network.**
2. **What the app must answer costs one round trip plus the app's own
   drawing time, and i4 adds at most 2 ms to that at the median and one
   refresh at the 99th percentile**, with 2% packet loss.
3. **On one machine the split costs nothing:** zero copies, no added frame.

Where it stands (measured, `REMOTE.md`): a key to its frame takes 6.5 ms
over Wi-Fi with a 3.7 ms ping, of which about 1.3 ms is i4; a local head is
3.8 ms key to photon. Those are the numbers this design may not regress.
The targets in promise 2 are targets, not measurements.

### Answered on the head, at once

| What | How |
|------|-----|
| the pointer | drawn on the head's own cursor plane (today) |
| focus, move, resize, layout, workspace | the manager is in the head being typed on; the first key on another head moves it there |
| a window's new size, before the app redraws | its old pixels, stretched or cropped, settle when a frame tagged with the new serial lands |
| scrolling | predicted on the head, settled by the server's row moves (today) |
| switching workspace | hidden windows are warm: the last frame is already there |
| dragging a floating window | only geometry changes; no pixels are needed |
| a held key repeating | the client repeats; the network is not involved |

### So that the round trip is the only cost

- **A lost packet never costs a round trip.** Every datagram carries the
  bytes of the control stream the other side has not yet acknowledged (the
  *control tail*): a key, a commit, a `shown`. The reliable stream stays
  the truth; the datagram copies race ahead of it and duplicates are
  dropped by offset. This generalises today's input-sent-twice to
  everything small. Frame parity adapts to the loss actually seen instead
  of a fixed one in eight.
- **Clients draw on the head's clock, not on its acknowledgements.** If a
  frame callback fired when the head says `shown`, a client would draw one
  frame per round trip: at 40 ms that is 25 frames a second whatever the
  screen can do. So across a network the server runs each output's frame
  clock itself (`Host::tick`), and lets as many frames be in flight as the
  round trip needs: a screen that answers 100 ms late is sent 56 frames a
  second, not 10 (`i4-conform --presenter --across`). A window that was
  still is let draw again at once, so a key typed after a pause does not
  wait for a tick.
  To do: lock the clock to the head's refresh from the times in `shown`, so
  that a frame lands just before the head latches, not just after.
- **The queue is always empty.** With that brake off, another is needed:
  what is sent and not yet shown is bounded by what the path carries in its
  empty time and one refresh (`server/pace.hpp`). Delay rising means back
  off, before anything is lost, and a frame that cannot be sent is dropped
  for the next one: a head is shown the newest frame, never a backlog.
  `tests/test_pace.cpp` runs it over simulated paths of 1 to 10 MB/s and 4
  to 120 ms: a frame waits behind about one other, and the narrow ones are
  at least 70% used. To do: a frame's datagrams still leave in one burst.
- **Exactness is progressive, sharpness is not.** Text and small changes
  are always lossless tiles. When a large change cannot fit the path, or
  the head decodes 4:2:0 only, it goes as video marked `exact = false` and
  the server owes an exact frame as soon as the picture holds still. What
  is on screen is correct within a fraction of a second, and the head can
  tell which it has.
- **A lost video frame does not cost a keyframe.** The head names the last
  frame it decoded; the encoder predicts from that one. `refresh` and a
  keyframe remain for a head that has nothing.
- **Opening a window costs no extra round trip** (`expect`), and input is
  never typed into the scene before last (the commit stamp).
- **One machine, no copies, no extra pass.** fds as today. Because the
  scene is nodes, a head that is itself a Wayland client can hand each
  node's buffer to its own compositor as a subsurface: nothing is drawn
  twice and a fullscreen window can be scanned out directly. This is what
  nodes make possible; it is head work, and not built.

### Measured by the protocol itself

Every frame carries `input`, the last input its client had been sent when
it committed. So every head knows its own key-to-frame time, continuously,
with no probe: it is the time from sending input *n* to showing the first
frame with `input >= n`. (The server cannot see whether the client had read
the key, only that it had been sent it; a frame committed in between is
counted as the answer. That is the one way the number can flatter.)

This part is built, on today's link: `link::down::Content::input`, and
i4-head's key-to-photon now closes on the frame that answers the key
rather than on the next frame of any kind.

`i4-conform --latency` starts a real i4d, an app that answers every key
with one changed tile, and a head with no screen, and types over each link
in turn: the local socket, the network port directly, and that port through
a simulated path (LAN, Wi-Fi with 1% loss, mobile with 2%). It reports the
time per key and how much of it is i4's: what is left after the path's own
round trip and the app's drawing. `--check` fails when that share breaks
promise 2. It runs in ctest without `--check`, where it fails on a frame
whose `input` is wrong or a key nobody answers; the budget is switched on
there once the code keeps it on a quiet machine. `i4-conform --encode WxH`
gives the encoder's cost for one typed letter in CPU time, which a busy
machine does not change.

What measuring found, both fixed:

- **A head on the same machine was slower than one across the network.**
  The local link cleared room for its largest packet (4 MB) on every
  receive, in i4d and in the head: 2.6 to 2.9 ms a key at the median, now
  0.25 ms. `tests/test_transport.cpp` holds it there, in CPU time.
- **A typed letter cost a pass over the whole window.** The encoder for a
  head across a network now reads only the rows the client damaged since
  the frame that head holds (`Surface::damage`, by commit, so a head that
  skipped frames gets the union): one changed tile costs 0.18 ms of CPU at
  1920x1080 instead of 1.6, and 0.37 ms at 3840x2160 instead of 5.6. A
  client that changes more than it damages shows stale pixels, as it would
  on any compositor; `I4D_NO_DAMAGE=1` reads every row to tell.

Not yet known: whether promise 2 holds. The machine these were taken on
was never quiet (load 20 to 40 on 12 cores). The local link's 90th
percentile there is 1.1 to 1.4 ms against a median of 0.25 to 0.4 (it was
1.5 to 1.8 before i4d asked for a short scheduler slice, below); and
medians over the simulated paths came out between 0.4 and 2.4 ms from run
to run.

`--latency --peers` types the same keys over the four roles instead of the
older link, and `I4_TCP_ONLY=1` takes the datagram lane away. 200 keys a
link, three rounds of each in turn, release, load 4 to 10 on 12 cores; the
range of the three, in milliseconds, path included:

| | older link | four roles | four roles, TCP only |
|---|---|---|---|
| LAN, median | 0.9 to 1.1 | 0.9 to 1.3 | |
| LAN, 99th | 1.3 to 1.7 | 1.3 to 1.9 | |
| Wi-Fi (1% lost), median | 5.8 to 6.1 | 6.0 to 6.4 | 7.9 to 8.1 |
| Wi-Fi, 99th | 8.0 to 9.0 | 8.8 to 9.2 | 28.6 to 29.1 |
| mobile (2% lost), median | 68.3 to 68.4 | 68.5 to 69.1 | 76.3 to 76.9 |
| mobile, 99th | 81.4 to 83.0 | 79.0 to 83.5 | 233 to 234 |

The path is simulated (a lost TCP segment arrives two round trips late), a
frame is one changed tile, and nothing else is on the link: it says what the
lane is for, and not yet that promise 2 holds on a real one.

### Against another compositor

`i4-conform --race` asks the same work of i4d and of a headless sway, in
turns, from one application: a round trip, a key, a focus change, a layout
change, a window opened and closed. It prints both, with the CPU time each
server used, and fails where sway's median is the lower. One run, with 8
windows and then 50, beside a compile (load 22 on 12 cores); microseconds
at the median:

| | i4d, 8 | sway, 8 | i4d, 50 | sway, 50 |
|---|---|---|---|---|
| round trip | 6 | 7 | 7 | 7 |
| key | 8 | 9 | 8 | 8 |
| focus | 36 | 105 | 25 | 376 |
| layout | 143 | 1243 | 170 | 26213 |
| open | 184 | 797 | 127 | 2530 |
| close | 145 | 608 | 126 | 2477 |

The first two are a tie, and will stay one: what is left there is the
kernel changing processes, twice. The rest is not like for like. sway draws,
here in software, and i4d leaves drawing to a head, whose time this does not
count; and sway waits for every window to redraw before it shows a layout.

What it found in i4d, all fixed:

- **A session on one machine loaded the GPU encoder**, which only a head
  across a network uses: 0.9 s to start and 260 MB. It is a module now
  (`i4-encoder.so`), opened for `--remote`. Without it: 5 ms and 7 MB.
- **A frame to a local head cost a system call, and two more to copy its
  descriptor.** Everything one turn has for a head now goes in one call, and
  descriptors are lent to the queue.
- **i4d waited its turn behind compilers.** It asks the scheduler for the
  shortest slice, which needs no privilege. Realtime priority, as sway takes,
  was measured and is worse here: no better for keys, and slower to lay out
  windows, because it takes the processor from the clients i4d waits for.

## Wire

**One schema, in Wayland's protocol XML**, in `protocols/i4/`. The XML is the
contract; `tools/wlgen.py` already turns XML into the C++ types, and the
`wl` layer already serves Wayland. i4d's link becomes more globals served by
the same code, on a second socket that apps cannot reach.
`protocols/i4/README.md` gives every byte below.

The control stream is **strictly the Wayland wire format** (little-endian).
So on the same machine a manager is a plain Wayland client: connect to
`$XDG_RUNTIME_DIR/i4-link`, bind `i4_manager_v1`, done, with libwayland,
wayland-rs, pywayland or forty lines of hand-written codec. The local socket
changes from `SOCK_SEQPACKET` to `SOCK_STREAM` for this.

Wayland messages are small, so pixels never ride in them. They ride in
arguments of type `fd`, and one rule covers every carrier: **where file
descriptors cannot travel, an `fd` argument is the bytes the descriptor
would have held.** The messages are the same on one machine and across the
world; only how an `fd` gets there differs. A message with an `fd` travels
with its bytes as one record, so a frame never waits for the control stream.

| Lane | Carries | If absent |
|------|---------|-----------|
| control | every message without an `fd`, as a Wayland stream | — (required) |
| blob | every message with an `fd`, and its bytes | descriptors are passed (one machine) |
| datagram | blobs in fragments with parity; newest positions; the control tail | everything uses the first two |

| Carrier | Control | Blob | Datagram | Trust |
|---------|---------|------|----------|-------|
| Unix socket | stream | fds | — | file permissions |
| TCP + UDP (today's) | framed in the sealed stream | same stream, or UDP | UDP | device key |
| WebTransport | one stream | streams | datagrams | TLS + device key |
| WebSocket | framed | framed | — | TLS + device key |

The one thing that needs real descriptors, sharing a client's buffer in
place, is an encoding a presenter offers only on one machine. `remote/frames.hpp` (fragments, XOR parity) is kept
as the datagram lane's frame format, and `up::Sequenced` grows into the
control tail; both are written down as bytes.

## Identity

- Apps connect to `wayland-N`. They see no privileged global, ever.
- A local peer connects to `i4-link`; the socket's mode is the check.
  (Until the older link gives up that name: `i4-peers.<display>`.)
- A remote peer has its **own key**. Pairing shows a one-time code (a QR
  code for a phone); the server then stores that device's public key with
  the roles it was granted. One device can be revoked, and a key can grant
  `presenter` alone: a screen someone may watch but not type into.
- A reconnect within the grace period resumes its outputs without a new
  pairing or a keyframe storm.

Today's shared `~/.config/i4/remote.key` keeps working until this lands.

## Evolution

- Interfaces are versioned as Wayland's are: `i4_manager_v1`, requests and
  events carry `since`. A peer binds the lowest version both sides have.
- Additions only. A break is a `_v2` served beside `_v1` for a deprecation
  window. The fingerprint at Hello is deleted.
- `I4_DEBUG=1` prints the conversation, like `WAYLAND_DEBUG`.
- `i4-conform` plays scripted sessions (fake apps, fake outputs) against a
  manager or a presenter and checks what it does. It is the definition of
  "implements the protocol", and the two reference clients below run under it.

## The smallest clients

A window manager, whole (monocle: every window fullscreen, newest on top):

```
arrange():
    for w in windows:    w.hide(warm)
    top = windows.last
    top.place(output, 0, 0, output.w, output.h); top.show(); focus(top)
    commit(n++)

at the start:            claim(replace = 0)
on window(w):            windows.push(w)
on closed(w):            windows.remove(w)
on update:               arrange()
on binding(s, NEXT, pressed):   windows.rotate(); arrange()
on binding(s, ...):      handled(s)
```

That is also a complete phone window manager. A head, whole: declare an
output with `encodings = [raw]`; keep a map of nodes; on `frame`, copy pixels
into the node's image; each refresh, draw nodes in order and send `shown`;
forward touches.

## What changes in the code

| Today | Becomes |
|-------|---------|
| `wm::apply`, `arrange`, bindings | unchanged; used by i4-head and i4-wm, never by i4d |
| `session.cpp` holding `wm::State` | a scene store: windows, nodes, rects, order, focus, properties |
| `down::Welcome`, `Applied`, `up::Request`, `Replica`, `link/predict` | deleted; the manager interface replaces them |
| `wm::Effect` `Spawn`, `Close` | `control.spawn`, `manager.close` |
| `up::Key` ... `Scroll`, `Keyboard`, `Modifiers` | the input interface, plus touch and text |
| `up::Caps` | `i4_output_v1` `mode`, `encoding`, `format` |
| `up::Shown`, `Released`, `Refresh` | the same three requests, per node |
| `down::Content` and its four layouts | `frame` and the encodings table, per node, plus `raw` |
| `down::Cursor`, `Apps`, `Notice` | events on input and control |
| `link/wire.hpp` and the fingerprint | types generated from `protocols/i4/*.xml` |
| head handling in `host*.cpp` | globals on the link socket, served by `wl` |
| `i4-watch` | a `control` client (and the protocol's `xev`) |

The transport's sealing, the tile and video codecs, the GPU diff, and the
whole Wayland side toward apps stay as they are.

## What it costs

- **One head at a time is instant.** Today two heads share one tree and both
  predict. Here they share it and one of them manages. Going over to the
  other costs its first chord a round trip to claim. Two people typing
  chords on two heads at once pass the manager back and forth, and each
  chord waits for that.
- **The tree travels.** Whoever may take over must have it, so the manager
  writes it to the session's properties with every change: a few kilobytes
  a commit, in values of at most 2048 bytes.
- **A presenter composites nodes.** More than blitting one image per
  window, though it is drawing rectangles in list order.
- **A manager far from its head is laggy.** i4-wm beside i4d serving a
  remote browser tab pays a round trip per keypress. Any head that wants
  instant management embeds its manager, as i4-head does.
- **Warm windows draw while hidden.** A few frames a second each, so a
  workspace switch is never blank. A manager may turn it off per window.
- **The server keeps a clock per output and a rate estimate per presenter.**
  More state than firing a callback on `shown`, and it has to be right:
  too eager fills the link, too shy wastes the screen.
- **The link is privileged.** A manager sees every title; an input peer can
  type anywhere. Hence roles per key, and a socket apps cannot open.

## Order of work

Each step leaves ctest green and i4-head working.

1. ~~Write the XML for the four roles.~~ Done: `protocols/i4/`, and
   checked against river's `river-window-management-v1` (version 7).
2. ~~`input` on every frame, and `i4-conform --latency` over a simulated
   link, against today's code.~~ Done, and the encoder is given the
   client's damage. Still open from it: turn `--check` on in ctest, once
   it has been run on a quiet machine.
3. Put the link on the Wayland wire: generate its types from the XML and
   serve it from `wl`, beside the old link.
   Begun: i4d has the second socket (`i4-peers.<display>`, mode 0600, no
   application global on it and no i4 global on the applications') and
   serves `i4_control_v1` there; `i4-conform --control` is its test.
   `tell` reaches the window manager still inside i4d (its words are
   i3-msg's: `protocols/i4/README.md`), and `i4-watch --run` is a control
   client and no longer a head. `i4_input_v1` is served too (keys, exact
   and coarse modifiers, both kinds of keymap, pointer, wheel, the cursor's
   look; `i4-conform --input`), and so is `i4_presenter_v1`: the scene as
   nodes, and each frame as `raw`, as `tiles`, as lossless `hevc`, or in
   place as `buffer` (a wl_shm pool or a GPU buffer), after the
   application's damage (`i4-conform --presenter` checks the pixels one by
   one). All of it
   crosses a network as well, over the sealed TCP link in the control and
   blob lanes, and by datagram where UDP gets through: frames with parity,
   and control bytes repeated until acknowledged (`remote/lane.hpp`, which
   `tests/test_lane.cpp` starves of a fifth of its datagrams;
   `i4d --peers-remote`, `i4-conform --across`; what it gains is under
   "Measured by the protocol itself"). `h264`, `av1` and 4:2:0 come
   with the codec profiles of step 9. i4-head cannot move
   yet: what it asks of the session (`up::Request`, against its replica of
   `wm::State`) becomes a manager's commits in step 5.
4. ~~Split `session.cpp`~~ Done: the scene store is `src/server/desk.cpp`,
   which places nothing by itself. The i3 inside i4d (`builtin.cpp`) speaks
   to it only in the manager's words (`manage.hpp`), and a peer that claims
   `i4_manager_v1` speaks the same ones (`session_manager.cpp` for who
   manages, bindings and `settled`; `host_manager.cpp` for the wire). The
   built-in one stands in until a peer claims, and a chord given at an
   i4-head brings it back. `expect` is here already. `i4-conform --manager`
   and `tests/test_manager.cpp` are the tests.
5. Move the manager into i4-head, and i4-head onto the four roles; drop the
   old link and its fingerprint; ship i4-wm; delete `link/predict`; add the
   layering rule (`server` may not include `wm`). Commit stamps land here.
   Begun: i4-wm runs (`src/manager/`; `i4-conform --wm`). It keeps its tree
   on the session and goes on from it when restarted. What it decides is
   `brain.cpp`, pure and portable, so that i4-head can hold the same one in
   its model (`tests/test_brain.cpp`); `manager.cpp` is who manages and
   when, and `wire.cpp` the wire. i4-wm draws no title bars, so under it
   tabs cannot be told apart yet (decorations, step 7).
   `i4-head --peers` is the session's window manager, on this machine or
   (`--peers tcp:HOST:PORT`) across a network, where it is sent tiles and
   video: a chord is decided in the head and drawn with no round trip, and
   `head/peer.cpp` is all that knows the four roles. While another manages
   it draws the scene it is sent, and takes over when somebody gives it a
   command. A real one is run on a compositor nobody sees by
   `tools/headless.sh`: here, across the link, and losing a fifth of its
   datagrams (ctest `headless_head*`).
   `i4-head --desktop` is a second manager on the same wire, for people who
   want no i3: windows that overlap, with title bars, a panel and a
   launcher. The policy is `manager/stack.cpp`, pure as `brain.cpp` is; what
   a press does is `head/desktop.cpp`, and what is where `head/shell.cpp`
   (`tests/test_stack.cpp`, `tests/test_desktop.cpp`, ctest
   `headless_desktop_*`). It draws its title bars itself, so another head
   does not show them.
   Next: make `--peers` the default once it has been lived with. Then the old
   link goes, once i4-watch, i4-preview and a head on an OS without this
   Wayland layer (macOS, Windows) have moved off it.
6. The server's frame clock and the bound on what is in flight are there
   (`server/pace.hpp`), and so is the control tail. Still open: the clock's
   phase, pacing within a frame, adaptive parity.
7. Nodes: subsurfaces, layer-shell, decorations. (Popups are there:
   `server/popup.cpp` has xdg_positioner's rules, and a menu is a node over
   its window. The old link does not show them.)
8. `raw`, the Python manager and the browser head in CI.
9. Progressive exactness and video without keyframes; codec profiles.
10. Device keys and grants; WebTransport; touch and text; clipboard.

## Not in this design

Audio, printing, and X11 clients (Xwayland fits as more windows later).
Clipboard between head and session is a fifth role with the shape of
`wl_data_device`, deferred to step 10.

## Choices made

1. **Strict Wayland wire for control**, rather than a new encoding. It buys
   every existing Wayland library for local managers; it costs the separate
   blob lane.
2. **One manager per session**, rather than one per output: one desk, however
   many heads show it, and no windows changing hands between managers. It
   moves to the head in use, so that head is instant; the price is under
   "What it costs".
3. **Nodes composited by the presenter**, rather than windows flattened on
   the server.
4. **The server draws nothing.** `border` is in the protocol so the focus
   shows on any head; everything else a manager wants seen it sends as
   decoration pixels. No fonts, themes or title bars in i4d.
5. **A manager commits when it likes**, rather than when asked as river's
   does: it can then live in the head and decide in the frame of the
   keypress. Held input (`handled`) and `settled` give back the two things
   river's sequences are for.
