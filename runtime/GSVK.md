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
  in GS order: DRAW (a primitive plus its packed Setup), WRITE (host -> local data, packed as it came), COPY (local ->
  local), CLUT (a CLUT load the CPU's CLD logic decided on).
- **A sync point runs them in order** as compute dispatches with barriers between: every VBLANK,
  before a local -> host transfer (vk mode), and before any draw the GPU can't do yet.
- **Draws are batched**: consecutive draws into the same FRAME/ZBUF become one dispatch over their
  joint bounding box; each invocation owns one pixel and runs the batch's primitives over it in
  order. A draw whose texture overlaps memory the batch writes starts a new batch (render-to-texture
  sees finished pixels).
- **Uploads and CLUT loads don't end a batch** unless they touch it. The batch's command is put when it closes, so
  what is put while it is open runs before it. That is right for an upload that misses everything the batch has
  drawn (one byte range, frame and Z) and read (its textures' 256-byte blocks), and for a CLUT load whose palette misses what it
  has drawn. Anything that can't be told exactly ends the batch: an upload wider than its buffer or past 2048 or 4 MB. So do
  copies, waves and row bands, always, and HOIST_CMDS waiting commands, so that the GPU gets work in time. A texture with a
  region mode or mipmaps counts as reading all of its range.
- **The CLUT is a ring of versions** (CLUT_VERS, 1 KB each): a load writes the CLUT before it, with its entries put in, as the
  next version, and a draw's setup names the version it uses (word 43, from bit 8). A batch ends before the ring comes round to a
  version it uses.
- **A batch's tile lists always fit**: when the next primitive might not, a new run starts. Only two primitives too big for a
  whole run's lists together are drawn without tiles.
- **Exact by construction**: gs_pixel.glsl is a line-for-line port of the software rasterizer: the
  same 64-bit integer edge test with its tie rule, double-precision attributes in the same operation
  order (`precise`, no fused multiply-add), division by the fastest of three routines that rounds correctly on this
  GPU (a GPU's double divide needn't, nor its fma be fused; see "The divide"). Pixels narrower than 32 bits share words, so their writes
  use atomicAnd/atomicOr on their own bits. Needs shaderInt64 and shaderFloat64 (NVIDIA, AMD RDNA,
  the Deck's RADV all have them); without them the software GS draws.
- **Rounding**: with the GPU GS on, the CPU's drawing maths runs in round-to-nearest, as the GPU's
  does; the software GS alone keeps the game thread's EE rounding (toward zero), so PS2_GS=soft
  pictures are unchanged. Which a PS2 matches is open: nearest moves some of TXR0's menu text a pixel
  left. A PCSX2 software-renderer capture of the same screen decides the default later.
- **Check mode** (PS2_GS=check) runs both: at every sync the GPU's memory and CLUT are downloaded
  and compared with the CPU's; differences are logged with their address, and the GPU then takes the
  CPU's state so one difference isn't counted again.

## The divide
gs_math.glsl's ddiv comes in three versions, chosen by specialization constant 0 of gs_draw, gs_wave and gs_selftest:
the GPU's own divide; an exact one from plain multiplies and adds that stops when its remainder proves the answer; and the same
always trying the neighbours too. pick_divide (gs_vk.c) runs the self-test on them in that order at every start, and the shaders
that draw are built with the first that is right in every case; none, and the software GS draws. Never pick by vendor: what one
driver rounds right the next may not. The cases are about 75,000 ordinary ones and 1.6 million with quotients next to a halfway
point between two doubles, where a divide goes wrong first; half of those are as near as doubles allow. Each case also takes 1 / b with a
constant 1, as the mip levels do, since a driver may turn that into a reciprocal of another precision. The log's "gsvk self-test" lines say which was taken.
- A divide by fma is not among them: RADV's fma isn't exact, and where it is, a power of two over a divisor whose mantissa is all ones
  still came out an ulp low, which a triangle with one Q does meet (gsvk_test's "pixel Q").

## Switches
- PS2_GS=soft (default) | vk | check. PS2_GS_VALIDATE=1 adds the Vulkan validation layer.
- PS2_GS_CHECK_FROM=VBLANK: check mode draws on the CPU only until then (long routes in pieces).
- PS2_GSVK_FORCE=1 uses the GPU even when the start-up self-test fails (diagnosis).
- PS2_GSVK_NOWAVE=1 (self-reading triangles serially, not in waves of tiles), PS2_GSVK_NOBAND=1 (self sprites in one serial piece), PS2_GSVK_BANDLOG=1, PS2_GSVK_TIMELOG=1
  (submission times), PS2_GSVK_SUBMIT_EACH=1 (one command per submission): diagnosis.
- PS2_GSVK_REVERSE=1: parallel draws run one workgroup per dispatch, the last first, with barriers
  between (tests: shows results that lean on the order groups run in). Slow.
- PS2_VK_DEVICE=<name part> picks the GPU, as for the window.
- PS2_GS_RECORD=FILE,FROM,TO (gs_rec.h; any renderer): the GS's state at VBLANK FROM and everything it gets until TO. A test tool.
- Later: an option in each game's own menu, once it has been played.

## Stages
1. Memory, transfers, copies, CLUT loads, triangles and sprites with every per-pixel feature but
   mipmapping; points, lines and mipmapped draws fall back to the CPU (sync, draw, upload).
   Check mode on TXR0's routes. **(done 2026-12-21; see Findings)**
2. Speed. **(done 2026-12-23, except showing the picture straight from GPU memory)** A batch is cut into 8x8
   tiles, each with its own list of primitives; a sprite reading its own output, or with its Z in its
   frame, goes in bands of exact pixel rows; a triangle reading its own output only up-left or only down-right of
   each pixel goes in waves of tiles (tx + ty rising), or, down-right, all at once from a copy of its texture's bytes; copies inside one buffer go in runs of rows; CLUT loads take
   one invocation an entry; every 32 commands go to the GPU while the CPU records on (4 slots, no added
   delay); a VBLANK brings back only the memory the display circuits read, and nothing at all when neither GS memory nor a
   display register changed since the last one: the picture kept from then is shown again (gs.c vsync; the software GS does
   it too, check mode never). PS2_GSVK_PROF=N prints where
   the time goes. PS2_GSVK_NOTILES=1: whole batches (comparison).
3. Points and lines. Mipmapping is **done 2026-12-23**: the level's log2 is a series of plain adds,
   multiplies and exact divides that both sides compute alike (gs_log2); the software GS alone keeps the C
   library's.
4. vk mode as the fast path in TXR0 and F&F; then the in-game option, then enhancements.

## Files
runtime/gs_vk.c/.h (Vulkan, recording, batching, sync, check), runtime/shaders/gs_common.glsl,
gs_math.glsl, gs_pixel.glsl (one primitive at one pixel), gs_draw.comp, gs_wave.comp (triangles that read their own output), gs_write.comp, gs_copy.comp, gs_clut.comp, gs_selftest.comp; hooks in gs.c (VBLANK sync), gs_mem.c
(transfers, copies, CLUT, the swizzle tables), gs_raster.c (to_gpu: packing, the CPU fallback).
Build: ps2box.mk compiles the shaders with glslangValidator into build/rt/gsvk_spv.h, so a game
needs glslangValidator to build. GSVK_SMALL=1 builds tiny arrays, so check mode fills every array many
times a frame ("gsvk fills:" counts the runs each one forced): TXR0's tests/gsvk_fill.sh runs it.

## Measuring without the game
Record a stretch of a game with PS2_GS_RECORD, then `make -f tests/gsreplay.mk` and `PS2_GS=vk work/gsreplay/gs_replay FILE`
(options: the top of tests/gs_replay.c). It plays the stretch into the real GS code, N times from the same state, and prints
wall and CPU time a picture, the GPU's time per kind of command, submits, dispatches and batches, the live times beside them,
and a hash of GS memory, CLUT, registers and the shown picture for every VBLANK. --hashes from PS2_GS=soft and --expect with
vk prove a change bit-exact; soft runs in round-to-nearest there, as check mode does. tests/gsreplay_ab.sh times two checkouts
in turns, by wall and by GPU time. A plain replay has no game between the calls, so the GPU gets no free time to catch up in: --pace cpu puts the
game's own CPU time back; --loops N plays the stretch N times a pass. A timed pass ends when gsvk_prof_get says the GPU is done:
it must go on waiting for everything submitted. `make -f tests/gsreplay.mk check` checks the two against each other on a random recording.
Recordings hold game data: keep them in an ignored work folder.

## Who owns what (the speed work, from December 2026)
Several changes to the Vulkan GS are made side by side, each on its own branch. Each part below belongs to one of them; edit
another part only after its branch is merged. Every part has its own test cases, in tests/gsvk_cases_NAME.h, which
gsvk_test.c includes.

| Part | Code | Cases |
|---|---|---|
| Interrupt handlers' $gp | kernel.c (nothing of the GS) | irq_gp_test.c |
| Uploads | gs_mem.c gs_xfer_write, vk_xfer_write, put_pixel; gs_vk.c gsvk_write_rect, gsvk_write, rect_aliases; gs_write.comp; gs_test.c's stub | upload |
| Pixels | gs_pixel.glsl, gs_math.glsl, gs_selftest.comp; gs_vk.c selftest, pick_divide and the pipelines in gsvk_init; gs_raster.c shade, triangle, the vertex words in to_gpu | pixel |
| Waves | gs_wave.comp; the snapshot (binding 7) in gs_common.glsl; gs_vk.c gsvk_draw_waves, record_waves, the K_WAVE lines of cmd_work; gs_raster.c waves_ok and its call | wave |
| Batches | gs_vk.c close_batch, put_tiles, add_prim, gsvk_draw, gsvk_clut, gsvk_copy, upload_closes, clut_closes, clut_off; gs_clut.comp; clut_color and its two calls | batch |
| Showing, then the queue | gs.c vsync, gs_display_image; gs_vk.c slots, begin, end_submit, end_wait, reserve, run_cmds (but not record_waves), adapt_cap, gsvk_sync, gsvk_vblank, fetch, gsvk_upload | display |

The hooks between them:
- `make_pipe(code, bytes, spec, nspec)`: specialization constants, constant_id 0 to nspec - 1, for a shader variant picked at start-up.
  0 is the divide in every shader that includes gs_math.glsl; others start at 1.
- One pixel of a primitive (gs_pixel.glsl) goes `tri_covers` (weights and Z; no memory read), `visible` (scissor, SCANMSK, destination
  alpha, Z: reads only the pixel's own frame and Z bits), `tri_attrs`, then `shade` (texture, fog, alpha test, blending, writes).
  gs_raster.c has the same order in `visible` and `shade_visible`. Words 6-7 of a triangle's primitive are its 1 / area, from to_gpu.
- Binding 7 (B_SNAP): 4 MB on the GPU for a copy of GS memory: the texels of a triangle that reads only ahead of itself. Only
  gs_wave.comp reads it (read_texel); gsvk_init needs 8 buffers a shader.
- `record_waves(cmd)`: records a K_WAVE command and binds the pipeline of its way (WAY_WAVES, WAY_COPY, WAY_SELF: gs_wave.comp's
  constant 1). run_cmds stamps its time afterwards and binds again for the next command.
- `upload_closes(...)`, `clut_closes(...)`: must the open batch end before this upload or CLUT load? 0 means the command goes in
  front of the batch. gsvk_write_rect asks upload_closes, once for all the pixels a GIF packet or a HWREG write brings (a pixel left
  outside a rectangle that shrank under the transfer asks for itself); gsvk_write then records the commands.
- `clut_off()`: where in the CLUT buffer the current CLUT starts; gsvk_upload and the download use it.
- `gs_touched()` (gs.h): every writer of GS memory calls it, so g_gs_touched 0 means the shown picture can't have changed since it
  was cleared, unless a display register did. gsvk_test's "touched" case holds the writers to it. gs.c's vsync clears it, once
  it has built a picture, and compares the display registers itself. Whatever gs_display_image comes to read besides them and GS
  memory (the field, say) must join that comparison. `gsvk_vblank(-1, NULL)` is a VBLANK with nothing to bring back.
- PS2_GSVK_PROF and gs_replay count waves apart from draws, by the tiles they run, and the triangles a picture that read their own
  output.

Where it starts, on an RTX 4070, a recorded stretch of a race in Thrill Drive 3, GPU ms a picture [measured 2026-12-24]: waves 18.2
and other draws 18.3, 41.0 with everything; with the waves still in gs_draw.comp 55.6, 20.9 and 81.0. 54 ms of wall time instead of
96 in a plain replay.
With cheaper pixels (the same stretch, medians of five turns, GPU ms a picture) [measured 2026-12-24]:

| | RTX 4070 | Radeon laptop GPU (RDNA 3.5) |
|---|---|---|
| before | 41.2 | 63.4 |
| 1 / area from the CPU | 38.2 | 56.6 |
| hidden pixels stop first | 28.1 | 40.5 |
| the divide picked at start-up | 23.3 (the GPU's own) | 35.2 (the exact one with a proof) |

54.7 ms of wall time became 40.0 on the first and 72.3 became 43.9 on the second; the software GS, 161 became 143. The self-test
takes 40-65 ms at start-up.

Uploads as raw bytes [measured 2026-12-24, the same stretch, 5 rounds in turns, ms a picture]: wall time 55.6 to 46.2 in a plain
replay and 74.6 to 61.0 with --pace cpu on an RTX 4070 (CPU 31 to 11, the GPU's uploads 2.9 to 0.8), 73.1 to 67.6 plain on an
RTX 5070 Laptop. Commands 2,519 to 1,720 and submits 71 to 46 a picture: FLUSH_CMDS now holds more work a submission.

The waves since, the same recording and GPU [measured 2026-12-24]: 18.1 ms a picture; 10.0 with the triangles that read ahead
drawn from a copy; 5.3 with the texel addresses, weights and Z test of the others worked out before the 15 steps; 4.9 without the
tiles their triangle doesn't touch.

All of it together [measured 2026-12-25, the same stretch, 3 rounds in turns, medians, shared PCs, ms a picture; every build and card
70 of 70 pictures exact]. "Batches" is uploads and CLUT loads in front of an open batch; before it is where the first table above began:

| | RTX 4070 | RTX 5070 Laptop | Radeon laptop GPU (RDNA 3.5) |
|---|---|---|---|
| plain replay, wall: before | 54.0 | 73.4 | 72.9 |
| all but batches | 14.7 | 19.8 | 28.0 |
| all | 9.9 | 12.9 | 20.7 |
| --pace cpu, wall: before | 72.5 | 89.6 | 87.7 |
| all but batches | 33.1 | 36.2 | 43.3 |
| all | 32.6 | 34.1 | 38.7 |
| GPU (plain): before | 41.0 | 65.6 | 64.6 |
| all but batches | 13.9 | 19.9 | 27.0 |
| all | 8.8 | 13.6 | 19.7 |

HOIST_CMDS 64 (the default) beat 16 and 32 on all three cards; 32 comes within 1.1 ms.

After any of these: tests/gsvk.mk check on an NVIDIA and an AMD GPU, a recording with --expect, forwards and with
PS2_GSVK_REVERSE=1, and PS2_GS=check on it.

## Findings 2026-12-21
- Self-texturing sprites (TXR0's flipped self-copy) draw in row bands: rows whose reads and writes
  can't meet in one dispatch run in parallel, the rest serially a row a command, in the CPU's order.
- RADV's double fma() isn't single-rounded, even with a `precise` result (Mesa 26.2.4: 177 of 8192
  off by an ulp on an RDNA 3.5 GPU and an R7 200; NVIDIA 0). The first ddiv used fma for its
  remainder and was wrong in 910 of 8192 cases, which put a texel of TXR0's VBLANK 633 text one over
  on AMD. ddiv then used Dekker/Veltkamp exact products with plain precise multiplies and adds
  (gs_math.glsl; since December 24 one of three versions): 0 of 8192 differ. A start-up self-test (gs_selftest.comp) leaves the GS to the
  CPU on a GPU whose ddiv or unfused a*b+c isn't exact; lavapipe fails it (it fuses precise a*b+c).
- GPU timeouts: a slow card (R7 200, double rate 1/16) summed many cheap commands past the kernel's
  ~10 s limit in one submission. Commands per submission now adapt to the measured time (about half
  a second each), and serial work counts heavier.
- A Radeon laptop GPU (RDNA 3.5)'s kernel gave up on the GPU after about 2 s, not 10 ("ring gfx timeout"; the limit is a guess from the times): one
  submission of 427 serial rows took 1.5-2.0 s there [measured 2026-12-24]. Serial draws count 8 times heavier since
  (SERIAL_DRAW_COST), so it splits into about 0.25 s each.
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
- Texture reach (2026-12-22): a sprite's texture range comes from the texels its own pixels read
  (prim_reach; triangles since 2026-12-23, from their vertices), not the texture's stated size. Fast and the Furious copies its 640-wide back buffer
  every frame as ten strips of a texture stated 1024 wide; counting 1024 made it look like an overlap
  with the frame, and the copy ran as 4,480 serial rows (0.5 frames/s on its title, on an RTX 4070). Now
  it's one batch. gsvk_test's widecopy and edgeread hold both sides [verified: v0.13.0 fails widecopy; a
  build one texel short fails edgeread with PS2_GSVK_REVERSE=1, on NVIDIA and AMD; the random test
  doesn't notice that one].
- Stage 2 (2026-12-23), TXR0's Quick Race on an integrated Radeon, shared PC, a VBLANK's time: title 708 ms before (on an
  RTX 3060), 16 after; mid-race 221 and 12. Pictures a second while racing: soft 11.8, vk 20.6; the CPU's
  own work (VU1) is the limit now. The title's cost was one sprite squashing the screen into its own lower half,
  row y reading row 2(y - 112): 7 bands instead of 112 rows a pixel at a time.
- An AMD card (GCN 1) stalled 34 times in two days of these tests and then failed. Test scripts should read the kernel
  log and stop at the first GPU stall, not work around it.
- Check mode is mostly CPU work: long routes run in 750-VBLANK pieces (PS2_GS_CHECK_FROM).
- Two-GPU check for stage 1 (TXR0 Quick Race): AMD (R7 200), all 24 pieces, 0 differences; NVIDIA
  (GTX 1060), VBLANK 620-1500, 0 differences, and with the validation layer, no messages.
