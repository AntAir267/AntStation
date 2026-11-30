#!/bin/bash
# Builds one ps1-tests program into a PS-X EXE (called by ps1/tests/ps1.mk; environment: PY MCC MXX XFLAGS LLD SDK).
#   build.sh OUTDIR NAME "EXTRA.s ..." SOURCES...      Our own code.
set -e
out=$1 name=$2 extra=$3
shift 3
objs=""
for s in "$@" "$SDK/libc.c"; do
    b="$out/$(basename "$s")"
    xf=$XFLAGS
    case "$s" in "$SDK"/*) xf= ;; esac         # the SDK's own C: no test include paths
    case "$s" in
        *.cpp) $MCC $MXX $xf -S -o "$b.s" "$s" ;;
        *) $MCC -include stdbool.h $xf -S -o "$b.s" "$s" ;;
    esac
    $PY -I "$SDK/mips1fix.py" "$b.s" "$b.fix.s"
    $MCC -c -o "$b.o" "$b.fix.s"
    objs="$objs $b.o"
done
for s in "$SDK/crt0.s" $extra; do
    $MCC -c -o "$out/$(basename "$s").o" "$s"
    objs="$objs $out/$(basename "$s").o"
done
$LLD -T "$SDK/ps1.ld" -o "$out/$name.elf" $objs
$PY -I "$SDK/elf2exe.py" "$out/$name.elf" "$out/$name.exe"
