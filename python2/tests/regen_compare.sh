#!/bin/bash
# Stage 4's "no change" check for games already on tools/eec.py (python2/DESIGN.md): for each game folder given, translate
# its ELF with its own config/ twice, with eec.py as of BASE (a commit) and with the working tree's, and diff the two
# outputs; also diff the new output against the game's own gen/ on this PC when it has one. Then the instruction check's
# translation (tools/insntest.py build) of the first game, old against new. Nothing in the game folders is written.
#   python2/tests/regen_compare.sh BASE GAMEDIR:ELF [GAMEDIR:ELF...]     results in work/python2/regen/
cd "$(dirname "$0")/../.."
top=$PWD; py="$top/.venv/bin/python -I"; base=$1; shift
out=$top/work/python2/regen; mkdir -p "$out/old_tools"
git show "$base:tools/eec.py" > "$out/old_tools/eec.py" && cp tools/insntest.py "$out/old_tools/" || exit 2
st=0; first=1
for g in "$@"; do
  dir=${g%%:*}; elf=${g#*:}; name=$(basename "$dir")
  [ -f "$elf" ] || { echo "$name: no ELF at $elf"; st=1; continue; }
  for v in old new; do mkdir -p "$out/$name/$v"; done
  (cd "$dir" && $py "$out/old_tools/eec.py" "$elf" "$out/$name/old" config > "$out/$name/old.log" 2>&1) || { echo "$name: old eec failed"; st=1; }
  (cd "$dir" && $py "$top/tools/eec.py" "$elf" "$out/$name/new" config > "$out/$name/new.log" 2>&1) || { echo "$name: new eec failed"; st=1; }
  n=$(ls "$out/$name/new" | wc -l)
  if diff -r "$out/$name/old" "$out/$name/new" > "$out/$name/old_vs_new.diff"; then echo "$name: old and new eec.py: identical ($n files)"
  else echo "$name: old and new eec.py DIFFER ($(wc -l < "$out/$name/old_vs_new.diff") diff lines)"; st=1; fi
  if [ -d "$dir/gen" ]; then
    if diff -r -x stamp -x 'vu*' -x '*.o' "$dir/gen" "$out/$name/new" > "$out/$name/gen_vs_new.diff"; then echo "$name: the game's gen/ and the new output: identical"
    else echo "$name: the game's gen/ and the new output differ ($(wc -l < "$out/$name/gen_vs_new.diff") diff lines; the gen/ may be from its pinned release)"; fi
  fi
  if [ $first = 1 ]; then
    first=0
    (cd "$dir" && $py "$out/old_tools/insntest.py" build "$elf" "$out/$name/insn_old" --config config > "$out/$name/insn_old.log" 2>&1) || { echo "insntest (old) failed"; st=1; }
    (cd "$dir" && $py "$top/tools/insntest.py" build "$elf" "$out/$name/insn_new" --config config > "$out/$name/insn_new.log" 2>&1) || { echo "insntest (new) failed"; st=1; }
    if diff -r -x '*.elf' "$out/$name/insn_old" "$out/$name/insn_new" > /dev/null && cmp -s "$out/$name/insn_old/insn.elf" "$out/$name/insn_new/insn.elf"
    then echo "$name: instruction check translation: identical"; else echo "$name: instruction check translation DIFFERS"; st=1; fi
  fi
done
exit $st
