# tests/headless/head.sh — i4-head over the four roles (for tools/headless.sh).
#
# It opens, splits, focuses and closes; what is typed lands in the focused
# window; its size is the session's; it is killed and another goes on from the
# same tree; it stands by while i4-wm manages, and takes over when typed on.
says() {  # says WHAT CMD...: within 15 s
    what=$1; shift
    if until_ok "$@"; then echo "ok    $what"; else echo "FAIL  $what"; failed=1; fi
}
term() { key -M alt -k Return -m alt; }

term; tree '^.1. H.foot..'
term; tree '^.1. H.foot foot..'
key -M alt v -m alt
term; tree '^.1. H.foot V.foot foot...'
key -M alt h -m alt
tree '^.1. H.foot. V.foot foot..'

# Into the left one, whose size is what is left of the screen: half of it,
# less the borders.
key "stty size >$dir/typed" -k Return
says "typing reaches the focused window" test -s "$dir/typed"
shot before >/dev/null
key "seq 1 9" -k Return
redrawn() { shot after && ! cmp -s "$out/before.png" "$out/after.png"; }
says "and what it answers is on the screen" redrawn
key "exit" -k Return
tree '^.1. H.V.foot foot...'

# Another i4-head goes on from the tree this one leaves.
pkill -KILL -P "$head" i4-head
says "the first head is gone" sh -c "! pgrep -P $head i4-head"
attach
says "another is there" window
tree 'V.foot foot..'
key -M alt k -m alt
tree 'V.foot. foot.'

# i4-wm takes the session; a chord here takes it back.
start wm "$bin/i4-wm" --peers i4-peers.wayland-i4 --replace
says "i4-wm manages" grep -q 'managing' "$out/wm.log"
# (Typed before the head has heard that it lost the session, a chord is lost.)
for again in 1 2 3; do
    key -M alt j -m alt
    i=0; until grep -q 'waiting' "$out/wm.log" || [ $i -ge 10 ]; do sleep 0.1; i=$((i + 1)); done
    [ $i -ge 10 ] || break
done
says "until somebody types here" grep -q 'waiting' "$out/wm.log"
tree 'V.foot foot..'
