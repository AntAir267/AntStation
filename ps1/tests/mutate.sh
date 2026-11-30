#!/bin/sh
# Shows the PS1 instruction check catches mistakes: each run breaks one thing on purpose in a scratch copy of the
# translator / runtime header / oracle (work/ps1/mut, never the real files) and expects failures.
#   sh ps1/tests/mutate.sh        (from the toolkit folder, on a build PC)
set -u
M=work/ps1/mut
run() {   # $1 = name, $2 = file, $3 = sed expression
    rm -rf $M/src && mkdir -p $M/src && cp -r ps1 $M/src/ && cp -r runtime tests $M/src/ && ln -sfn "$PWD/.venv" $M/src/.venv
    sed -i "$3" "$M/src/$2"
    if cmp -s "$2" "$M/src/$2"; then echo "MUTATION $1: sed changed nothing"; return; fi
    (cd $M/src && make -s -f ps1/tests/ps1.mk check OUT=work/check >../$1.log 2>&1)
    echo "MUTATION $1: $(grep 'ps1 insn check' $M/$1.log || echo 'no result (see log)')"
}
run no-load-delay ps1/tools/psxc.py 's/if T in reads(n) or delayed_dest(n) == T:/if False:/'
run oracle-no-delay ps1/tests/insn_oracle.c 's/pend = dreg;/pend = 0; if (dreg) c.r[dreg] = val;/'
run no-lwl-merge ps1/tools/psxc.py 's/base = pend\[1\] if pend/base = None if pend/'
run div0 ps1/runtime/cpu.h 's/c->lo = n < 0 ? 1u : 0xffffffffu;/c->lo = 0;/'
run bal-no-link ps1/tools/psxc.py "s/s += 'c->r\[31\] = 0x%08xu; ' % (a + 8)       # the R3000 links/pass  # /"
run swl ps1/runtime/cpu.h 's/WR32(a \& ~3u, (v >> sh) |/WR32(a \& ~3u, (v << sh) |/'
