#!/bin/bash
# Run an ELF in PCSX2 (flatpak) off-screen with this project's own config (work/pcsx2cfg: a copy
# of the user's settings with EE console logging on and the null renderer), until the EE console
# prints END or the time limit passes. Copies the EE console log to OUT.
#   tools/pcsx2run.sh ELF OUT [SECONDS]
#
# The user's own config must never be touched. flatpak run --env=XDG_CONFIG_HOME is NOT enough (flatpak
# resets it; the 2026-11-06 run used the user's config and rewrote its game-list column layout). So the
# variable is set inside the sandbox, and as a guard the user's PCSX2.ini is backed up first; if it
# changes during the run, the run is stopped and the file restored.
set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd)
ELF=$(realpath "$1"); OUT=$2; LIMIT=${3:-600}
CFG=$ROOT/work/pcsx2cfg
LOG=$CFG/PCSX2/logs/emulog.txt
ANT=$HOME/.var/app/net.pcsx2.PCSX2/config/PCSX2/inis/PCSX2.ini
BAK=$ROOT/work/pcsx2-ant-PCSX2.ini.bak
cp -p "$ANT" "$BAK"
ANT_SUM=$(sha1sum < "$ANT")
rm -f "$LOG"
# gamescope's headless backend gives PCSX2 a hidden X display (Qt's offscreen platform hangs at
# "Opening GS"), so nothing appears on the user's screen.
timeout "$LIMIT" gamescope --backend headless -W 640 -H 480 -- \
    flatpak run --filesystem="$ROOT/work" --socket=x11 --nosocket=wayland --command=sh net.pcsx2.PCSX2 -c \
    "export XDG_CONFIG_HOME='$CFG' QT_QPA_PLATFORM=xcb; exec pcsx2-qt -batch -nogui -fastboot -elf '$ELF'" \
    > "$ROOT/work/pcsx2run.out" 2>&1 &
PID=$!
status=ok
for ((i = 0; i < LIMIT; i++)); do
    sleep 1
    if [ "$(sha1sum < "$ANT")" != "$ANT_SUM" ]; then status=touched-ant-config; break; fi
    if [ -f "$LOG" ] && grep -q '^END' "$LOG" 2>/dev/null; then break; fi
    kill -0 $PID 2>/dev/null || break
done
sleep 1
kill $PID 2>/dev/null; wait $PID 2>/dev/null
if [ "$(sha1sum < "$ANT")" != "$ANT_SUM" ]; then
    cp -p "$BAK" "$ANT"; status=touched-ant-config-restored
fi
cp "$LOG" "$OUT" 2>/dev/null || echo "no log at $LOG"
echo "pcsx2 $status after ${i}s"
