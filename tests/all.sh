#!/bin/bash
# every unit check, side by side: bash tests/all.sh (one log each in work/unit/; JOBS sets the number of jobs)
rm -rf work/unit; mkdir -p work/unit
J=${JOBS:-$(nproc)}; n=$((J / 3 + 1))
go() { local name=$1; shift; ( "$@" > work/unit/$name.log 2>&1; echo "$name: exit $?" >> work/unit/result ) & }
go iop make -f tests/iop.mk check OUT=work/iopn
go vu make -k -f tests/vu.mk check
go pads make -f tests/pads.mk check
go save make -f tests/savestate.mk check
go mmi make -f tests/mmi_hl.mk check
go eesys make -f tests/ee_sys.mk check
go install python3 -I tests/install_test.py
go hang make -f tests/hang.mk check
go pspio make -f tests/psp_io.mk check
go python2 make -f python2/tests/python2.mk check -j$n
go ps1insn make -f ps1/tests/ps1.mk check -j$n OUT=work/ps1/ci
go ps1hw make -k -f ps1/tests/ps1.mk gte-check hw-check -j$n OUT=work/ps1/ch
go ps1av make -f ps1/tests/ps1.mk av-check -j$n OUT=work/ps1/ca
go ps1tests make -f ps1/tests/ps1.mk ps1tests -j$n OUT=work/ps1/ct
wait
cat work/unit/result
grep -hE "^FAIL|: error|warning:|checks|passed|failed|names" work/unit/*.log | cut -c1-220 | sort | uniq -c | sort -rn | head -60
! grep -vq "exit 0" work/unit/result
