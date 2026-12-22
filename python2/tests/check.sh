#!/bin/bash
# The Python 2 layer's checks for a farm job (python2/DESIGN.md "Stages"): each part's output goes to
# work/python2/out/<part>.log and its last lines are printed. Parts: python2 (the layer's unit tests),
# iop (tests/iop.mk check: iop_test, iop_cdvd_test), runtime (every runtime/*.c and python2/runtime/*.c compiled as a
# game build compiles them, against GEN's image.h: GEN=dir, default the stage 4 toy's). Usage: python2/tests/check.sh [part...] (default: all)
cd "$(dirname "$0")/../.."
mkdir -p work/python2/out
parts=("$@"); [ ${#parts[@]} -eq 0 ] && parts=(python2 iop runtime)
st=0
for p in "${parts[@]}"; do
  case $p in
    python2) mk=python2/tests/python2.mk ;;
    iop) mk=tests/iop.mk ;;
    runtime)
      gen=${GEN:-work/python2/build/erx/gen_plain}; o=work/python2/build/rt; mkdir -p $o; r=0
      for c in runtime/*.c python2/runtime/*.c; do
        clang-20 -O2 -g -fno-strict-aliasing -fwrapv -fno-math-errno -ffp-contract=off -march=x86-64-v2 -Wall -Wno-unused-function \
          -Iruntime -Ipython2/runtime -I$gen -Ithird_party/sdl3/include $(pkg-config --cflags libavcodec 2>/dev/null) -c $c -o $o/$(basename $c).o || r=1
      done > work/python2/out/runtime.log 2>&1
      echo "== runtime: exit $r ($(ls $o/*.o | wc -l) objects, $(grep -c warning: work/python2/out/runtime.log) warnings)"
      grep -E "error|warning" work/python2/out/runtime.log | head -20; [ $r -ne 0 ] && st=1; continue ;;
    *) echo "unknown part $p"; exit 2 ;;
  esac
  make -f $mk check -j"${JOBS:-$(nproc)}" > work/python2/out/$p.log 2>&1; r=$?
  echo "== $p: exit $r"; grep -E "checks|FAIL|error|mutation" work/python2/out/$p.log | tail -20
  [ $r -ne 0 ] && st=1
done
exit $st
