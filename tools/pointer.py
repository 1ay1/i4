#!/usr/bin/env python3
"""A mouse for a compositor nobody sees (tools/headless.sh): a
zwlr_virtual_pointer_v1 that stays plugged in, moved by lines on stdin.

    move X Y      down [left|right|middle]      up [...]      click [...]

Positions are the output's pixels; its size is argv: pointer.py W H.
"""
import os
import socket
import struct
import sys
import time

BUTTON = {"left": 0x110, "right": 0x111, "middle": 0x112}
W, H = int(sys.argv[1]), int(sys.argv[2])
wl = socket.socket(socket.AF_UNIX)
wl.connect(os.path.join(os.environ["XDG_RUNTIME_DIR"], os.environ["WAYLAND_DISPLAY"]))


def send(obj, op, *args):
    body = b""
    for a in args:
        if isinstance(a, str):
            s = a.encode() + b"\0"
            body += struct.pack("=I", len(s)) + s + b"\0" * (-len(s) % 4)
        else:
            body += struct.pack("=I", a & 0xFFFFFFFF)
    wl.sendall(struct.pack("=II", obj, (8 + len(body)) << 16 | op) + body)


def events():
    """Everything up to the answer to a sync."""
    global last
    last += 1
    done = last
    send(1, 0, done)
    data = b""
    while True:
        got = wl.recv(65536)
        if not got:
            sys.exit("pointer: the compositor hung up")
        data += got
        while len(data) >= 8:
            obj, word = struct.unpack_from("=II", data)
            size, op = word >> 16, word & 0xFFFF
            if len(data) < size:
                break
            body, data = data[8:size], data[size:]
            if obj == 1 and op == 0:
                sys.exit(f"pointer: {body!r}")
            if obj == done:
                return
            yield obj, op, body


last = 2
send(1, 1, 2)  # wl_display.get_registry
manager = None
for obj, op, body in events():
    if obj == 2 and op == 0:
        name, length = struct.unpack_from("=II", body)
        if body[8 : 8 + length - 1] == b"zwlr_virtual_pointer_manager_v1":
            manager = name
if manager is None:
    sys.exit("pointer: no zwlr_virtual_pointer_manager_v1 here")
last += 1
send(2, 0, manager, "zwlr_virtual_pointer_manager_v1", 1, last)
last += 1
mouse = last
send(last - 1, 0, 0, mouse)  # create_virtual_pointer


def now():
    return int(time.monotonic() * 1000)


def button(which, state):
    send(mouse, 2, now(), BUTTON[which], state)
    send(mouse, 4)


for line in sys.stdin:
    word, *rest = line.split() or [""]
    if word == "move":
        send(mouse, 1, now(), int(rest[0]), int(rest[1]), W, H)
        send(mouse, 4)
    if word in ("down", "click"):
        button(rest[0] if rest else "left", 1)
    if word in ("up", "click"):
        button(rest[0] if rest else "left", 0)
    for _ in events():
        pass
