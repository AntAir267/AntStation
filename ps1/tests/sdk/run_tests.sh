#!/bin/bash
# Runs the ps1-tests programs on the PS1 layer and compares their output with the console's psx.log.
#   run_tests.sh RUNNER OUTDIR PS1TESTS          Our own code.
run=$1 out=$2 ref=$3
clean() { tr -d '\r' | grep -v '^[[:space:]]*$'; }
check() {   # name, output file, reference log
    if diff <(clean < "$3") <(clean < "$2") > "$2.diff"; then echo "$1: identical to the console's psx.log"
    else echo "$1: differs from psx.log:"; head -20 "$2.diff"; fi
}
echo "== gte/test-all (interpreted: its _GTE_OP writes the command into its own code)"
"$run" --headless --interp --log "$out/gte-test-all.log" --exe "$out/gte-test-all/gte-test-all.exe" > "$out/gte-test-all.out"
echo "exit $?"; tail -4 "$out/gte-test-all.out"
check gte/test-all "$out/gte-test-all.out" "$ref/gte/test-all/psx.log"
echo "== dma/otc-test (interpreted)"
"$run" --headless --interp --log "$out/otc-i.log" --exe "$out/otc-test/otc-test.exe" > "$out/otc-i.out"
echo "exit $?"
check "dma/otc-test interpreted" "$out/otc-i.out" "$ref/dma/otc-test/psx.log"
echo "== dma/otc-test (translated by psxc.py)"
"$out/otc-tr/otc" --headless --log "$out/otc-t.log" --exe "$out/otc-test/otc-test.exe" > "$out/otc-t.out"
echo "exit $?"
check "dma/otc-test translated" "$out/otc-t.out" "$ref/dma/otc-test/psx.log"
grep -h "program table\|interp:" "$out/otc-t.log" | head -5
tail -3 "$out/otc-tr/psxc.log" 2>/dev/null
