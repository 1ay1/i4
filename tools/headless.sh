#!/bin/sh
# tools/headless.sh — a real i4-head on a real i4d, on nobody's desktop.
#
#   tools/headless.sh [-b debug|release|asan | -d DIR] [-s SECONDS] [-r RENDERER] [-n] [-- i4-head args] <<'EOF'
#   key -M alt -k Return            # wtype's words, to i4-head
#   tree '\[1: .*foot'              # wait until the session's tree matches
#   shot one                        # $out/one.png
#   EOF
#
# sway runs on wlroots' headless backend with a runtime directory of its own;
# i4d and i4-head run in the same one. Nothing here can reach the session it
# is started from: no display, no seat, no i3 socket, no D-Bus bus is inherited. Returns
# within SECONDS (default 20) plus a 2 s teardown. i4-head's default arguments
# are --peers; with -n, --peers tcp:..., as if i4d were on another machine.
# Commands for the script: key, mouse, tree, shot, run (an app in i4d), attach
# (another i4-head like the first), and anything of sh. Logs and pictures:
# build/tmp/headless/.
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
bin=$root/build/debug secs=20 renderer=pixman across=
while [ $# -gt 0 ]; do
    case "$1" in
        -b) bin=$root/build/$2; shift 2 ;;
        -d) bin=$2; shift 2 ;;
        -s) secs=$2; shift 2 ;;
        -r) renderer=$2; shift 2 ;;
        -n) across=tcp:127.0.0.1:$((20000 + $$ % 20000)); shift ;;
        --) shift; break ;;
        *) echo "headless: what is $1?" >&2; exit 2 ;;
    esac
done
out=$root/build/tmp/headless
rm -rf "$out"
mkdir -p "$out"
dir=$(mktemp -d "$root/build/tmp/h.XXXXXX")
chmod 700 "$dir"
unset WAYLAND_DISPLAY WAYLAND_SOCKET DISPLAY I3SOCK SWAYSOCK HYPRLAND_INSTANCE_SIGNATURE
export XDG_RUNTIME_DIR="$dir" SWAYSOCK="$dir/sway.ipc"
pids=""

start() {  # start NAME CMD...: a process group of its own, logged, and bounded
    name=$1; shift
    setsid timeout -k 1 $((secs + 1)) "$@" </dev/null >"$out/$name.log" 2>&1 &
    pids="$pids $!"
}
until_ok() {  # until_ok CMD...: within 15 s
    i=0
    until "$@" >/dev/null 2>&1; do
        i=$((i + 1))
        [ $i -lt 300 ] || return 1
        sleep 0.05
    done
}
teardown() {
    for p in $pids; do kill -TERM -- "-$p" 2>/dev/null; done
    i=0
    while [ $i -lt 20 ]; do
        alive=0
        for p in $pids; do kill -0 "$p" 2>/dev/null && alive=1; done
        [ $alive = 0 ] && break
        sleep 0.1
        i=$((i + 1))
    done
    for p in $pids; do kill -KILL -- "-$p" 2>/dev/null; done
    rm -rf "$dir"
}
trap teardown EXIT
trap 'exit 1' INT TERM

printf 'xwayland disable\noutput * resolution 1280x800\ndefault_border none\nfocus_follows_mouse no\n' >"$dir/sway.conf"
start sway env WLR_BACKENDS=headless WLR_RENDERER="$renderer" WLR_LIBINPUT_NO_DEVICES=1 \
    sway --unsupported-gpu -c "$dir/sway.conf"
until_ok swaymsg -t get_version || { echo "headless: sway did not start"; tail -5 "$out/sway.log"; exit 1; }
screen=$(cd "$dir" && ls | grep '^wayland-[0-9]*$' | head -1)

# Its apps are given a home of their own too: what is typed here must not end
# up in anybody's shell history. It is told of sway, as it would be by a
# terminal there: what it starts must open in it all the same.
mkdir "$dir/home"
# sway's own session bus: what it starts, it starts on sway.
export DBUS_SESSION_BUS_ADDRESS="unix:path=$dir/bus"
start bus env HOME="$dir/home" XDG_CURRENT_DESKTOP=sway WAYLAND_DISPLAY="$screen" \
    dbus-daemon --session --nofork --address="$DBUS_SESSION_BUS_ADDRESS"
until_ok test -S "$dir/bus" || { echo "headless: no session bus"; cat "$out/bus.log"; exit 1; }

export I4_KEY="$dir/key"
start i4d env HOME="$dir/home" SHELL=/bin/sh TERMINAL=foot WAYLAND_DISPLAY="$screen" "${I4D:-$bin/i4d}" --socket wayland-i4 \
    --link "$dir/i4-link" --key "$I4_KEY" ${across:+--peers-remote "$across"}
until_ok test -S "$dir/i4-peers.wayland-i4" || { echo "headless: i4d did not start"; cat "$out/i4d.log"; exit 1; }
[ "$*" != --link ] || set -- --link "$dir/i4-link"
[ $# -gt 0 ] || set -- --peers $across
[ -z "$across" ] || [ "$*" != --desktop ] || set -- --desktop --peers "$across"
head_args=$*
attach() {
    start head env WAYLAND_DISPLAY="$screen" TERMINAL=foot I4_HEAD_TRACE=1 I4_HEAD_VERIFY=1 "$bin/i4-head" $head_args
    head=${pids##* }
}
attach
window() { swaymsg -t get_tree | grep -q '"app_id": "mayag"'; }
until_ok window || { echo "headless: i4-head has no window"; swaymsg -t get_tree >"$out/sway.tree"; cat "$out/head.log"; exit 1; }

# A keyboard that stays plugged in: with none left when a wtype exits, the
# head would lose the keyboard after every command, and the next one's first key.
start keyboard env WAYLAND_DISPLAY="$screen" wtype -s $((secs * 1000))
plugged() { swaymsg -t get_inputs | grep -q '"type": "keyboard"'; }
until_ok plugged || { echo "headless: no keyboard"; exit 1; }
key() { WAYLAND_DISPLAY="$screen" timeout 5 wtype "$@"; }
# And a mouse: mouse move 100 20, mouse down, mouse up, mouse click right.
mkfifo "$dir/mouse"
exec 3<>"$dir/mouse"
start pointer env WAYLAND_DISPLAY="$screen" sh -c 'exec python3 "$1" 1280 800 <"$2"' - "$root/tools/pointer.py" "$dir/mouse"
mouse() { echo "$*" >&3; }
shot() {  # once two in a row are the same (2 s at most)
    i=0
    while [ $i -lt 20 ]; do
        WAYLAND_DISPLAY="$screen" timeout 5 grim "$out/$1.new.png" || return 1
        same=$(cmp -s "$out/$1.new.png" "$out/$1.png" && echo 1)
        mv "$out/$1.new.png" "$out/$1.png"
        [ -z "$same" ] || break
        sleep 0.1
        i=$((i + 1))
    done
    echo "$out/$1.png"
}
run() { start "app$(echo "$pids" | wc -w)" env HOME="$dir/home" SHELL=/bin/sh WAYLAND_DISPLAY=wayland-i4 "$@"; }
now() { timeout 5 "$bin/i4-watch" --peers i4-peers.wayland-i4 --run "" 2>&1; }
tree() {
    if until_ok sh -c "timeout 5 '$bin/i4-watch' --peers i4-peers.wayland-i4 --run '' | grep -Eq -- '$1'"; then echo "ok    $(now)"
    else echo "FAIL  wanted $1, have: $(now)"; failed=1; fi
}
failed=0
eval "$(cat)"
exit $failed
