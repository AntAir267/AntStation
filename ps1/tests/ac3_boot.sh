#!/bin/bash
# AC3 boot check: runs the toolkit build of ACE3.BIN headless from the player's discs and prints the boot log's
# summary. Output stays in OUTDIR (work/ps1/...).   ac3_boot.sh OUTDIR FIELDS DISC1 DISC2      Our own code.
b=$1 frames=$2
shift 2
"$b/ac3" --headless --frames "$frames" --stats 300 --log "$b/boot.log" "$@" > "$b/tty.txt" 2>&1
echo "exit $?"
echo "== boot log (interpreter entries counted below)"
grep -v "^interp: entry" "$b/boot.log" | head -120
echo "== interpreter entry points: $(grep -c '^interp: entry' "$b/boot.log")"
grep "^interp: entry" "$b/boot.log" | head -40
echo "== last stats"
tail -8 "$b/boot.log"
echo "== program text output"
head -60 "$b/tty.txt"
