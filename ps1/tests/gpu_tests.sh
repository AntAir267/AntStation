#!/bin/bash
# Runs ps1-tests' GPU programs on the PS1 layer: VRAM at the end against their vram.png (vramcmp.py: pixel-exact at
# 15 bits, or the differing pixels), text output against psx.log where that is the reference.
# GPU_ARGS adds runner options and GPU_TAG names the outputs (gpu-tests-vk: "--renderer vk" and "-vk"); with a tag,
# each VRAM is also compared with the software renderer's dump of the same program (run first, untagged).
#   gpu_tests.sh RUNNER OUTDIR PS1TESTS "NAMES"          Our own code.
run=$1 out=$2 ref=$3 names=$4 tag=${GPU_TAG:-}
here=$(dirname "$0")
clean() { tr -d '\r' | grep -v '^[[:space:]]*$'; }
for t in $names; do
    exe="$out/gpu-$t/gpu-$t.exe"
    if [ ! -f "$exe" ]; then echo "gpu/$t: not built (see the build log)"; continue; fi
    o="$out/gpu-$t$tag"
    # shellcheck disable=SC2086
    "$run" --headless --interp --frames 600 $GPU_ARGS --log "$o.log" --dump-vram "$o.png" --exe "$exe" > "$o.out" 2>&1
    rc=$?
    grep -h "^gpu_vk: Vulkan\|^gpu_vk: no\|^video: this device\|VUID\|Validation" "$o.log" "$o.out" | sort | uniq -c | head -5
    if [ -f "$ref/gpu/$t/vram.png" ]; then
        echo "gpu/$t$tag (exit $rc): $(python3 -I "$here/vramcmp.py" "$o.png" "$ref/gpu/$t/vram.png" "$o.diff.png" 2>&1 | tail -1)"
    elif [ -f "$ref/gpu/$t/psx.log" ]; then
        if diff <(clean < "$ref/gpu/$t/psx.log") <(clean < "$o.out") > "$o.out.diff"; then echo "gpu/$t$tag (exit $rc): identical to psx.log"
        else echo "gpu/$t$tag (exit $rc): differs from psx.log:"; head -12 "$o.out.diff"; fi
    fi
    if [ -f "$o.png.vk.png" ]; then
        grep -h "^vkcmp: end" "$o.log"
        [ -f "$ref/gpu/$t/vram.png" ] && echo "gpu/$t$tag, its Vulkan VRAM vs the console: $(python3 -I "$here/vramcmp.py" "$o.png.vk.png" "$ref/gpu/$t/vram.png" 2>&1 | tail -1)"
    fi
    if [ -n "$tag" ] && [ "$tag" != -both ] && [ -f "$out/gpu-$t.png" ]; then
        echo "gpu/$t$tag vs the software renderer: $(python3 -I "$here/vramcmp.py" "$o.png" "$out/gpu-$t.png" "$o.vs-sw.png" 2>&1 | tail -1)"
    fi
done
