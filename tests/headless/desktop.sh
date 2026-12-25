# tests/headless/desktop.sh — i4-head --desktop, by mouse and keyboard (for
# tools/headless.sh -- --desktop).
says() {  # says WHAT CMD...: within 15 s
    what=$1; shift
    if until_ok "$@"; then echo "ok    $what"; else echo "FAIL  $what"; failed=1; fi
}
drag() { mouse move $1 $2; mouse down; mouse move $((($1 + $3) / 2)) $((($2 + $4) / 2)); mouse move $3 $4; mouse up; }

run foot >/dev/null; tree 'desktop. foot'
run foot -T notes >/dev/null; tree 'foot.*foot'

# By its title bar: about, and to the edge, where it takes half the screen.
drag 300 17 700 300; tree 'foot.400,283 [0-9x]*.[*]$'
drag 760 300 1 400; tree 'foot.0,0 640x752. left[*]$'
# A task brings a window up, and puts the one that is up away.
mouse move 160 780; mouse click; tree 'left foot.*[*]$'
mouse move 160 780; mouse click; tree 'min .*left[*]$'
key -M logo -k Up -m logo; tree 'top-left[*]$'
key -M logo -k Up -m logo; tree 'max[*]$'
# What is typed is the application's.
key "echo hi >$dir/typed" -k Return
says "typing reaches the window" test -s "$dir/typed"
key -M alt -k F4 -m alt; tree 'min$|foot.[^}]*.[*]$'
# What the session starts asks this session's bus, not the one outside, and
# keeps its browser profile here: nothing it opens can open out there.
key -M logo -k Return -m logo; tree 'foot.*foot.*[*]$'
key "dbus-send --print-reply --dest=org.freedesktop.DBus / org.freedesktop.DBus.GetId && env >$dir/env" -k Return
says "launches have a bus of their own, and it answers" grep -q '^DBUS_SESSION_BUS_ADDRESS=.*/i4-bus.wayland-i4$' "$dir/env"
says "and browser profiles" grep -q '^CHROME_CONFIG_HOME=.*/i4/wayland-i4$' "$dir/env"
says "and no way out" sh -c "! grep -E '^(DISPLAY|SWAYSOCK|WAYLAND_DISPLAY=$screen)' '$dir/env'"
