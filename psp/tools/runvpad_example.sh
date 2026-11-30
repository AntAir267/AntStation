#!/bin/sh
# runvpad.sh NAME BINARY: runcmp.sh's Quickplay route pressed through scripted virtual controllers instead of KEYS:
# a silent pad and one with a resting stick from the start, presses split over two pads, pad 1 plugged in late,
# pad 0 unplugged and plugged back. Must reach the same frames as runcmp.sh.
R=${RUNS:-work/runs}/$1; rm -rf $R; mkdir -p $R/shots $R/user
P(){ printf '%s:%s:4000,%s:%s:0,' $1 $2 $(($1+8)) $2; }
V="1:2:+,1:3:+,2:3:x3000,1:0:+,$(P 200 0)$(P 500 0)$(P 800 0)1000:1:+,$(P 1100 1)$(P 1400 1)1500:0:-,$(P 1600 1)1700:0:+,1800:1:40,1808:1:0,$(P 1830 1)$(P 2100 0)$(P 2400 1)$(P 2700 0)"
V=${V%,}
RBU_VPADS="$V" timeout 400 "$2" --test --headless --secs ${SECS:-90} --hang 380 --user $R/user --shot-every 60 $R/shots > $R/run.log 2>&1
echo "exit $?" >> $R/run.log
