# The GS on the GPU (Vulkan): design and progress

Started 2026-11-30, after Fast and the Furious's profile showed the software GS taking ~60% of the
CPU in its race (1.35 game frames/s).

## Goal
Draw the PS2's graphics on the GPU, exactly as the software GS (gs_raster.c, gs_mem.c) does, so a
game runs at full speed with the PS2's own look. It is switchable: the software GS stays the default
and the reference until the new path has been played through, and the two are checked against each
other frame by frame. Later the same base carries the enhancements (higher resolution, better
filtering, ...) as options.

## Design
- **GS local memory lives on the GPU** as one 4 MB storage buffer, in the PS2's own swizzled
  layout (gs_common.glsl ports read/write_pixel; the swizzle tables are gs_mem.c's). Every format,
  CLUT load, local copy, odd framebuffer reuse and render-to-texture then works as on hardware, with
  no texture cache to keep coherent.
- **The CPU front end stays** (gs.c: registers, the vertex queue, kicks; gs_mem.c: transfer
  decoding; gs_raster.c: make_setup decodes a draw's state). Instead of drawing, it records commands
  in GS order: DRAW (a primitive plus its packed Setup), WRITE (host -> local pixels), COPY (local ->
  local), CLUT (a CLUT load the CPU's CLD logic decided on).
- **A sync point runs them in order** as compute dispatches with barriers between: every VBLANK,
  before a local -> host transfer (vk mode), and before any draw the GPU can't do yet.
- **Draws are batched**: consecutive draws into the same FRAME/ZBUF become one dispatch over their
  joint bounding box; each invocation owns one pixel and runs the batch's primitives over it in
  order. A draw whose texture overlaps memory the batch writes starts a new batch (render-to-texture
  sees finished pixels).
- **Exact by construction**: gs_draw.comp is a line-for-line port of the software rasterizer: the
  same 64-bit integer edge test with its tie rule, double-precision attributes in the same operation
  order (`precise`, no fused multiply-add), division through a correctly rounded routine built from
  plain multiplies and adds (a GPU's double divide needn't round correctly, nor its fma be fused). Pixels narrower than 32 bits share words, so their writes
  use atomicAnd/atomicOr on their own bits. Needs shaderInt64 and shaderFloat64 (NVIDIA, AMD RDNA,
  the Deck's RADV all have them); without them the software GS draws.
- **Rounding**: with the GPU GS on, the CPU's drawing maths runs in round-to-nearest, as the GPU's
  does; the software GS alone keeps the game thread's EE rounding (toward zero), so PS2_GS=soft
  pictures are unchanged. Which a PS2 matches is open: nearest moves some of TXR0's menu text a pixel
  left. A PCSX2 software-renderer capture of the same screen decides the default later.
- **Check mode** (PS2_GS=check) runs both: at every sync the GPU's memory and CLUT are downloaded
  and compared with the CPU's; differences are logged with their address, and the GPU then takes the
  CPU's state so one difference isn't counted again.

## Switches
- PS2_GS=soft (default) | vk | check. PS2_GS_VALIDATE=1 adds the Vulkan validation layer.
- PS2_GS_CHECK_FROM=VBLANK: check mode draws on the CPU only until then (long routes in pieces).
- PS2_GSVK_FORCE=1 uses the GPU even when the start-up self-test fails (diagnosis).
- PS2_GSVK_NOBAND=1 (self sprites in one serial piece), PS2_GSVK_BANDLOG=1, PS2_GSVK_TIMELOG=1
  (submission times), PS2_GSVK_SUBMIT_EACH=1 (one command per submission): diagnosis.
- PS2_GSVK_REVERSE=1: parallel draws run one workgroup per dispatch, the last first, with barriers
  between (tests: shows results that lean on the order groups run in). Slow.
- PS2_VK_DEVICE=<name part> picks the GPU, as for the window.
- Later: an option in each game's own menu, once it has been played.

## Stages
1. Memory, transfers, copies, CLUT loads, triangles and sprites with every per-pixel feature but
   mipmapping; points, lines and mipmapped draws fall back to the CPU (sync, draw, upload).
   Check mode on TXR0's routes. **(done 2026-12-21; see Findings)**
2. Speed: bin primitives into tiles (today every pixel of a batch's box tests every primitive's
   box; F&F's race has ~60,000 primitives and 6-7 million pixels visited per game frame, about 23
   screens of fill, so binning is a must), fewer syncs, the display circuits on the GPU (no 4 MB download a frame), present straight
   from GPU memory.
3. Points, lines, mipmapping (the LOD's log2 needs a formulation both sides compute identically).
4. vk mode as the fast path in TXR0 and F&F; then the in-game option, then enhancements.

## Files
runtime/gs_vk.c/.h (Vulkan, recording, batching, sync, check), runtime/shaders/gs_common.glsl,
gs_math.glsl, gs_draw.comp, gs_write.comp, gs_copy.comp, gs_clut.comp, gs_selftest.comp; hooks in gs.c (VBLANK sync), gs_mem.c
(transfers, copies, CLUT, the swizzle tables), gs_raster.c (to_gpu: packing, the CPU fallback).
Build: ps2box.mk compiles the shaders with glslangValidator into build/rt/gsvk_spv.h, so a game
needs glslangValidator to build. GSVK_SMALL=1 builds tiny arrays, so check mode fills every array many
times a frame ("gsvk fills:" counts the runs each one forced): TXR0's tests/gsvk_fill.sh runs it.

## Findings 2026-12-21
- Self-texturing sprites (TXR0's flipped self-copy) draw in row bands: rows whose reads and writes
  can't meet in one dispatch run in parallel, the rest serially a row a command, in the CPU's order.
- RADV's double fma() isn't single-rounded, even with a `precise` result (Mesa 26.2.4: 177 of 8192
  off by an ulp on an RDNA 3.5 GPU and an R7 200; NVIDIA 0). The first ddiv used fma for its
  remainder and was wrong in 910 of 8192 cases, which put a texel of TXR0's VBLANK 633 text one over
  on AMD. ddiv now uses Dekker/Veltkamp exact products with plain precise multiplies and adds
  (gs_math.glsl): 0 of 8192 differ. A start-up self-test (gs_selftest.comp) leaves the GS to the
  CPU on a GPU whose ddiv or unfused a*b+c isn't exact; lavapipe fails it (it fuses precise a*b+c).
- GPU timeouts: a slow card (R7 200, double rate 1/16) summed many cheap commands past the kernel's
  ~10 s limit in one submission. Commands per submission now adapt to the measured time (about half
  a second each), and serial work counts heavier.
- Open: on GCN 1 (R7 200), VBLANK 750-4500 of TXR0's Quick Race still hung when several commands
  shared a submission, though each alone took at most 0.14 s; one command per submission ran clean.
  The added host-read and upload barriers didn't change it [verified 2026-12-22, VBLANK 1125-1500];
  [guess: an SI-era RADV problem with many dispatches and barriers in one submission]. GCN 1 isn't a
  target.
- Fill test (GSVK_SMALL=1, TXR0 VBLANK 0-1500 in check mode): every array forced runs (commands 16,
  primitives 1096, setups 2266, transfer words 1896), 0 differences on NVIDIA (with synchronization
  validation, no messages) and AMD.
- Wrap cases (second review): GS memory wraps at 4 MB, so a range past the end now meets every
  range (copies and draws then run serially); a copy whose source outruns its buffer or wraps at
  y 2048 runs serially; a draw whose scissor reaches past FBW is drawn by the CPU; a texture wider
  than its buffer may read anything. tests/gsvk_test.c (make -f tests/gsvk.mk check) runs one case
  of each in check mode: 4 of 4 match on NVIDIA and AMD; 3 of them differ on the code before
  [verified 2026-12-22].
- Third review: region clamp and repeat reach MIN/MAX and (MIN|MAX) past TW x TH (tex_reach sizes
  the texture's span, width and self_bands' rows); a frame or Z range longer than 4 MB, or Z meeting
  the frame while Z is read or written (z_used: ZTE with GEQUAL/GREATER or ZMSK 0), goes to the CPU;
  draws that touch no Z never share a batch with ones that do. gsvk_test's random case (fixed seed,
  random registers on small overlapping base pointers, transfers and copies mixed in, compared every
  10 operations) found differences on be5df9a (seeds 1 and 2) and none after, seeds 1-5 x 3000
  operations on NVIDIA and AMD (about 1,650 draws on the GPU and 800 on the CPU per seed; NVIDIA
  ~115 s, AMD ~143 s with PS2_GSVK_SUBMIT_EACH=1 for GCN 1) [verified 2026-12-22].
- Fourth review: a batch also keeps the bytes its textures read (br_lo/br_hi) and closes when a new
  draw's writes meet them; before, a draw reading rows a later draw of its batch wrote could read
  that output. gsvk_test's random runs now include batches (runs of 2-12 draws sharing
  FRAME/ZBUF/SCISSOR, readers above a texture and writers over it; about 2,800 draws in 1,150 batches
  per 1,000 operations, the largest 8-11) and a directed case (batchread). Without the rule: seeds
  1-3 differ on NVIDIA, seed 1 on AMD, and batchread differs on NVIDIA; with it, seeds 1-5 (NVIDIA)
  and 1-3 (AMD) match [verified 2026-12-22]. PS2_GSVK_REVERSE (a workgroup a dispatch, last first)
  didn't change any of these results; it stays as a tool.
- Check mode is mostly CPU work: long routes run in 750-VBLANK pieces (PS2_GS_CHECK_FROM).
- Two-GPU check for stage 1 (TXR0 Quick Race): AMD (R7 200), all 24 pieces, 0 differences; NVIDIA
  (GTX 1060), VBLANK 620-1500, 0 differences, and with the validation layer, no messages.
