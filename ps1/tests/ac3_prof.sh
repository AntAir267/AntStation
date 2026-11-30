#!/bin/bash
# AC3's guest-time profile: the -DPS1_PROF build on the reference route (Start held 6 fields every 120 from 300),
# headless, profile window FROM..TO (fields); prints the per-field rows and the top loop sites with the generated
# function and loop label of each. AC3_START_END as in ac3_route.sh (no Start presses after it: flight unpaused).     ac3_prof.sh OUTDIR FROM TO DISC1 DISC2      Our own code.
b=$1 from=$2 to=$3
shift 3
v="1:0:+"
end=${AC3_START_END:-$to}
for ((f = 300; f < to && f <= end; f += 120)); do v="$v,$f:0:8,$((f + 6)):0:0"; done
rm -rf "$b/cards"; mkdir -p "$b/cards"
PS2_VPADS="$v" PS1_PROF="$from:$to" "$b/ac3" --headless --frames $((to + 1)) --stats 600 --log "$b/prof.log" \
    --cards "$b/cards" "$@" > "$b/prof_tty.txt" 2>&1
echo "exit $?"
grep -n "PATCH\|ps1_prof_fn" "$b/gen/"*.c | head -8
grep "^prof: \(fields\|functions\|f\)" "$b/prof.log" | head -400
echo "== sites"
grep "^prof: [0-9]* loop sites" "$b/prof.log"
grep "^prof: site" "$b/prof.log" | while read -r _ _ cyc hits per site; do
    f=${site%:*} l=${site##*:}
    fn=$(head -n "$l" "$f" | grep -o 'void f_[0-9a-f]*' | tail -1)
    lab=$(sed -n "${l}p" "$f" | grep -o 'IRQ_CHECK(c, [0-9]*); goto L[0-9a-f]*' | head -1)
    echo "$cyc $hits $per ${fn#void } $lab"
done
echo "== last stats"
tail -14 "$b/prof.log"
