#!/bin/bash
# Two versions of the GS on one recording (tests/gs_replay.c), taking turns so that other load on the PC hits both:
#   tests/gsreplay_ab.sh RECORDING CHECKOUT-A CHECKOUT-B [ROUNDS] [gs_replay options...]
# A and B are AntStation folders (this one: "."). PS2_GS picks the renderer (vk). First both must give the software GS's
# hashes; then each round times A and B. Run it from a checkout that has tests/gsreplay.mk; both are built with this one's
# tests/gs_replay.c, so A and B need the recorder and GsvkProf as it knows them. Builds and logs: work/gsreplay-ab.
set -u
cd "$(dirname "$0")/.."
rec=$1 a=$2 b=$3 rounds=${4:-5}; shift 3; [ $# -gt 0 ] && shift
export PS2_GS=${PS2_GS:-vk}
w=work/gsreplay-ab; mkdir -p $w
for v in a b; do
    d=${!v}
    make -s -j"${JOBS:-8}" -f tests/gsreplay.mk RT="$d/runtime" O="$w/$v" "$w/$v/gs_replay" > $w/$v-build.log 2>&1 || { echo "ab: $d doesn't build"; grep -m20 -E 'error|undefined' $w/$v-build.log; exit 1; }
done
PS2_GS=soft $w/a/gs_replay "$rec" --passes 0 --hashes $w/soft.txt > $w/soft.log 2>&1 || { echo "ab: the software GS failed"; tail -5 $w/soft.log; exit 1; }
for v in a b; do
    $w/$v/gs_replay "$rec" --passes 0 --expect $w/soft.txt > $w/$v-exact.log 2>&1; rc=$?
    [ $rc = 77 ] && { cat $w/$v-exact.log; exit 77; }
    echo "$v (${!v}): $(grep -E '^(EXACT|NOT EXACT)' $w/$v-exact.log)"
    [ $rc = 0 ] || { grep -E 'DIFFER|FAILED' $w/$v-exact.log | head; bad=1; }
done
rm -f $w/a.txt $w/b.txt
for i in $(seq "$rounds"); do
    for v in $([ $((i % 2)) = 1 ] && echo a b || echo b a); do
        $w/$v/gs_replay "$rec" --passes 3 "$@" > $w/$v-$i.log 2>&1 || { echo "ab: round $i, $v: exit $?"; bad=1; }
        sed -n 's/^RESULT .*: \([0-9.]*\) ms a picture (median.*; CPU \([0-9.]*\); waiting for the GPU \([0-9.]*\)$/\1 \2 \3/p' $w/$v-$i.log | tr '\n' ' ' >> $w/$v.txt
        gpu=$(sed -n 's/^GPU ms a picture:.*; sum \([0-9.]*\)$/\1/p' $w/$v-$i.log); echo "${gpu:-0}" >> $w/$v.txt
    done
    echo "round $i: a $(tail -1 $w/a.txt), b $(tail -1 $w/b.txt)   (ms a picture, CPU, waiting for the GPU, the GPU's own)"
done
python3 - $w/a.txt $w/b.txt <<'P'
import statistics as s, sys
rows = [[[float(x) for x in l.split()] for l in open(f)] for f in sys.argv[1:]]
a, b = [[r[0] for r in f] for f in rows]
ga, gb = [[r[3] for r in f] for f in rows]
ma, mb = s.median(a), s.median(b)
print(f'AB: a {ma:.2f} ms a picture ({min(a):.2f}-{max(a):.2f}), b {mb:.2f} ({min(b):.2f}-{max(b):.2f}); b takes {100 * mb / ma:.1f}% of a'
      + ('' if max(b) < min(a) or max(a) < min(b) else '; the ranges overlap: more rounds before believing it'))
if max(ga + gb): print(f'AB: GPU time a {s.median(ga):.2f} ms a picture ({min(ga):.2f}-{max(ga):.2f}), b {s.median(gb):.2f} ({min(gb):.2f}-{max(gb):.2f})')
P
exit ${bad:-0}
