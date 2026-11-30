#!/bin/bash
# AC3 headless on the reference route: a virtual pad (runtime/pads.c's PS2_VPADS) plugged in at field 1 holds Start
# for 6 fields every 120 fields from field 300. Frames go to OUTDIR/frames every DUMP fields, VRAM at the end to
# OUTDIR/vram_end.png, the sound to OUTDIR/route.wav (its levels printed), a fresh memory card folder to
# OUTDIR/cards; the boot log's summary is printed.
#   ac3_route.sh OUTDIR FIELDS DUMP DISC1 DISC2           Our own code. Nothing here leaves work/ps1.
b=$1 frames=$2 every=$3
shift 3
v="1:0:+"
end=${AC3_START_END:-$frames}
for ((f = 300; f < frames && f <= end; f += 120)); do v="$v,$f:0:8,$((f + 6)):0:0"; done
rm -rf "$b/frames" "$b/cards"; mkdir -p "$b/frames" "$b/cards"
PS2_VPADS="$v" "$b/ac3" --headless --frames "$frames" --stats 300 --log "$b/route.log" --dump "$b/frames" --dump-every "$every" \
    --dump-vram "$b/vram_end.png" --cards "$b/cards" --wav "$b/route.wav" $AC3_ROUTE_ARGS "$@" > "$b/route_tty.txt" 2>&1
echo "exit $?"
echo "== route log (interpreter entries counted below)"
grep -v "^interp: entry" "$b/route.log" | grep -v "^bios: open\|^cd:\|^vkcmp: field" | head -80
if grep -q "^vkcmp: field" "$b/route.log"; then
    echo "== renderer compare (software vs Vulkan) per dump field"
    grep "^vkcmp: field" "$b/route.log"
fi
echo "== interpreter entry points: $(grep -c '^interp: entry' "$b/route.log")"
echo "== last stats"
tail -12 "$b/route.log"
echo "== program text output"
grep -v "^pads:" "$b/route_tty.txt" | head -40
grep "^pads:" "$b/route_tty.txt" | head -5
echo "== frames: $(ls "$b/frames" | wc -l) dumped"
echo "== sound"
python3 -I "$(dirname "$0")/wavlevels.py" "$b/route.wav" 10
