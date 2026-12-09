# AntStation Toolkit: PS1 layer

The PS1 side of the toolkit: an R3000A (MIPS I + COP0 + GTE) to C translator with exact load delays, and a
hardware-level runtime (memory map, interrupts, DMA, root counters, CD-ROM, the GPU with a software reference
renderer, SIO0 controllers and memory cards, the MDEC, the SPU on runtime/spu2.c's voices, XA audio) under a
BIOS HLE (no BIOS image), with an interpreter for everything that isn't translated (boot loaders) and overlays
translated ahead of time from the player's disc. Started 2026-11-24 for an Ace Combat 3 port, which builds out of
tree from tests/games/ac3 (Stage 6); ps1/DESIGN.md is the plan and the record of each stage.
Our code is Unlicense; borrowed pieces name their source in their header and in NOTICE.

## Layout

```
ps1/DESIGN.md            the plan, the stages, results
ps1/ps1.mk               build rules a game includes
ps1/tools/
  psxc.py                PS-X EXE (or a raw image: overlays, tests) -> C: one function per guest function
  psxdisc.py             ISO 9660 on a .bin/.iso: ls, SYSTEM.CNF boot name, extract one file
  insncheck.py           the instruction check's test program
ps1/runtime/
  cpu.h                  the generated code's interface: CPU state, memory access (RAM and scratchpad inline),
                         load/store/mult/div helpers, COP0/GTE calls, guest_fn (the armed program table)
  ps1.h                  what the runtime's parts share (scheduler, IRQs, the parts' entry points)
  main.c                 options, boot (SYSTEM.CNF -> the boot program), program table arming, stats
  mem.c                  memory map: hardware registers, expansion regions, ROM, cache control; MDEC stub
  hw.c                   time and the event scheduler, I_STAT/I_MASK, COP0, root counters, the field clock
  dma.c                  DMA channels 0-6 (OTC, GPU blocks and linked lists, CD, SPU), DPCR/DICR
  gpu.c, gpu.h           GP0 parsing and counts, the drawing state (E1-E6), VRAM transfers/fills/copies, GP1,
                         GPUSTAT, the display (gpu_display)
  gpu_sw.c               the software renderer (the reference, the default): polygons, rectangles, lines,
                         textures/CLUTs, semi-transparency, dithering, mask bits, drawing area/offset, texture window
  gpu_vk.c, vk_ps1.h     the Vulkan renderer (Stage 5): VRAM as a GPU image in the console's layout, primitives as
                         batched triangles, uploads/copies/fills on the GPU, a read copy for render-to-texture,
                         read-backs, render scale, the precision option; saved pipeline cache
  shaders/               its GLSL (compiled to headers at build time: glslangValidator)
  prof.c                 the guest-time profile (a -DPS1_PROF build): cycles per field by kind, loop sites
  video.c                the picture from VRAM (15/24-bit, display area), the SDL3 window, the Vulkan context
                         (windowed or headless) + presenter, the renderer compare (--renderer both),
                         PNG dumps (frames, VRAM), input: runtime/pads.c controllers, keyboard, pad script
  sio.c                  SIO0: the controller (DualShock: digital, analog, config commands, rumble) and the
                         memory card protocol
  card.c                 memory cards as 128 KB files in a folder; the BIOS's bu00:/bu10: file level
  cdrom.c                disc images (.bin/.cue/.iso, several discs), ISO 9660, the CD-ROM controller, XA routing
                         and the CD volume matrix
  spu.c, ps1_io.h        the SPU: runtime/spu2.c's voice core compiled in unchanged, the PS1 register map, mixing
                         (voices, CD audio, reverb, volumes, capture buffers), SDL3 audio out and --wav
  xa.c                   XA-ADPCM sectors decoded and resampled to 44.1 kHz for the SPU's CD input
  mdec.c                 the MDEC (port of RecompOne's Mdec.cs, MIT): decode, tables, IDCT, YUV->RGB, DMA0/1
  bios.c                 BIOS HLE: A0/B0/C0, kernel RAM tables, events, exception handler and IRQ chains,
                         root counter calls, heap, printf, cdrom: and bu00: files, Exec/LoadExec, card calls
  interp.c               the interpreter (exact load delays, GTE), calls into translated code and back
  ovl.c                  overlays translated ahead of time (each function run only while RAM holds its words), and
                         capturing them (<PREFIX>_OVL_DUMP / _OVL_REGIONS: RAM dumps at interpreter entries)
  gte.c                  the GTE (port of RecompOne's Gte.cs, MIT; fixes from the hardware tests); the widescreen
                         hooks (ps1_gte_xscale, ps1_gte_project_hook) and the precision option's float positions
  game.h, weak.c         what a game supplies (g_game) and its hooks, with defaults
  ps1_vk_game.h          the Vulkan renderer's hooks and objects for a game's own passes, pipelines and shaders (below)
  no_program.c           an empty program table (runs with nothing translated)
  gte_stub.c             plain-register GTE for the instruction check
ps1/tests/
  ps1.mk                 every check (below)
  insn_check.c, insn_oracle.c, insn_check.h, mutate.sh   the instruction check (Stage 1)
  gte_test.c             GTE: ps1-tests' gte/test-all + edge cases, ours vs Gte.cs's rules
  hw_test.c              timers, IRQs, DMA (otc-test's assertions), GPU transfers; drawing rules, SIO0 pad and
                         card protocol, card files (Stage 3)
  sdk/                   a minimal SDK to build ps1-tests' programs with clang (crt0, BIOS stubs, mips1fix.py,
                         elf2exe.py, soft float, psxgpu.h + libgpu.c: the libgpu calls the GPU programs use),
                         run_tests.sh
  gpu_tests.sh, vramcmp.py   ps1-tests' GPU programs: VRAM vs their console vram.png, or output vs psx.log
  ac3_boot.sh            the AC3 boot check's summary
  ac3_route.sh           AC3 on the reference route (virtual pad), frames dumped, sound to a WAV
  av_test.c, wavlevels.py   Stage 4: MDEC/XA/SPU unit checks; a WAV's peak and RMS over time
  ac3_prof.sh, ac3prof/  Stage 5: AC3's guest-time profile (marks on VSync, PutDispEnv, DrawSync, DrawOTag, PutDrawEnv)
```

## A game on the PS1 layer

```
<game>/Makefile         BIN = name, EXE = the PS-X EXE to translate (from the player's disc, never the repo),
                        CONFIG = config, GAME_SRC = game/*.c; include .../AntStation-Toolkit/ps1/ps1.mk
<game>/game/*.c         `const Ps1Game g_game` (runtime/game.h: name, share_dir, env_prefix, boot) and hooks
<game>/config/patches.py    PATCH_ENTRY / PATCH_AFTER / PATCH_JUMP (address -> C), HOOKS (prototypes for funcs.h)
<game>/config/extra_entries.txt   function starts found at run time, one hex address a line
<game>/OVL_DIR (optional)   overlays to translate: NAME.bin (cut from the player's disc at build time), NAME.base,
                            NAME.entries; each becomes gen/ovl_NAME/ (psxc.py --raw BASE --name NAME), and the
                            cross-image pass adds every address they call in the EXE to its entries
```
tests/games/ac3 is the worked example (Makefile, config/, game/, its overlays from ACE.BPB).

Since the AntTools vk move (after v0.7.0), the toolkit builds AntTools' Vulkan bring-up, pipeline cache and PNG writer from its own
submodule, third_party/anttools. **A game moving to that release runs one more command** after moving its pin:
`git submodule update --init --recursive` (a fresh clone: `git clone --recursive`). Nothing changes in its Makefile;
without it, make stops with "AntTools isn't checked out at .../third_party/anttools".
Vulkan switches: `<PREFIX>_VK_VALIDATE=1` as before, `<PREFIX>_VK_DEVICE=<part of the name>` (new; PREFIX is
g_game.env_prefix, else PS1).
`make` translates the EXE into gen/ when it, psxc.py or config/ changes, compiles the runtime and gen/, and links
build/<BIN>. Run: `build/<BIN> [options] disc1.bin [disc2.bin]` (boots SYSTEM.CNF's BOOT like the console, or
g_game.boot) or `--exe PROGRAM.EXE`. Options: `--frames N` (stop after N fields), `--stats N` (a stats line every N
fields: GPU commands, VRAM uploads, CD commands and sectors, DMA, interpreter time, BIOS calls), `--log FILE`,
`--interp` (nothing translated runs), `-v`/`-vv`, `--headless` (no window), `--dump DIR` + `--dump-every N` (the
picture as DIR/field_NNNNNN.png every N fields), `--dump-vram FILE` (VRAM as a PNG at the end), `--cards DIR`
(memory cards DIR/card1.mcd, card2.mcd; default ~/.local/share/<share_dir>/cards with a window, none headless),
`--wav FILE` (the sound as a 44.1 kHz WAV; with a window it also plays through SDL3), `--renderer sw|vk|both` (the
software reference, the default; the Vulkan renderer; both, compared at every dump field: `vkcmp:` lines and
field_N_vk.png), `--cd-log` (the drive's reads, seeks and filters as `cdreq:` lines), `--capture-every N DIR` (VRAM
and RAM as raw files every N fields, their hashes as `capture:` lines), a game's own options (game_option),
`--vk-scale N` (the Vulkan renderer at N times the console's resolution), `--precision 0|1|2` (off =
the original; sub-pixel vertices; plus perspective-correct textures; Vulkan renderer only). The same through
<PREFIX>_RENDERER, _VK_SCALE, _PRECISION; a game may also set gpu_renderer/ps1_precision in game_init (its menu).
The program's own TTY output (BIOS printf/putchar) is stdout. Input: every controller (runtime/pads.c, merged
onto port 1), the keyboard (arrows, Enter Start, Backspace Select, Z/Space Cross, X Circle, A Square, S Triangle,
Q/E L1/R1, 1/3 L2/R2); for tests `PS2_VPADS` (pads.c's virtual pads) or `<PREFIX>_PAD_SCRIPT="FIELD:BUTTON[:FIELDS[:EVERY]],..."`.

How the translated program and the interpreter share the run: the program table (cpu.h `guest_fn`) is armed
only once RAM holds the image psxc.py translated (its FNV-1a hash, checked when a program is loaded and when its
entry point is jumped to), and an indirect call goes to a C function only while the word there is still the
translated one. Everything else (the boot loader, overlays, code past a function's end, a setjmp return point)
runs in interp.c, which calls back into C whenever it jumps to a translated function or a BIOS vector. Each
interpreter entry point is logged once with a hash of its code (`interp: entry ...`): the list the overlay
translation (Stage 6) starts from.

Hooks (game.h; defaults in weak.c): `game_init(c)` before the boot program loads, `game_field(c)` every field,
`game_exit()` at the end; since Stage 6 `game_option` (its own command-line options), `game_pad` (the merged
controllers each field before SIO0 sees them: a menu, a recording), `game_key` (window keys), `game_picture_wanted` /
`game_picture` (draw over the picture: a settings menu, on either renderer), and the variables `ps1_boot` (the program
to start), `ps1_cd_sector_hook` (a virtual drive: AC3's two discs as one), `ps1_display_aspect` / `ps1_window_aspect()`
(the shape the picture is shown at), `ps1_rumble`, `ps1_vk_scale`, `ps1_quit()`. Widescreen (gte.c, Stage 5): `ps1_gte_xscale` (16.16, 0x10000 = off) scales RTPS/RTPT's
screen X; `ps1_gte_project_hook(c, &sx, &sy)`, when set, may change each projection's screen sums; a game sets them
from its own state (AC3: in flight, with its frustum caller patched in its config). A game may choose the renderer
and precision (`gpu_renderer`, `ps1_precision`) in game_init, e.g. from its settings menu; options override.

A game's own rendering (v0.6.1 candidate, ps1/runtime/ps1_vk_game.h, as the PSP layer's vk_game.h; DESIGN.md "AC3
enhancements"), Vulkan renderer only, every default a no-op: `game_vk_draw(Ps1Draw *)` sees each polygon, rectangle
and line first (vertices as floats, per vertex whether the GTE projected it, its SZ and exact screen position:
`ps1_gte_track` keeps the GTE's table for it) and may move it, skip it (`PS1_DRAW_SKIP`) or send it to the late
layer (`PS1_DRAW_LATE`: drawn over the picture after the game's passes, per buffer, when that buffer is shown);
`game_vk_composite(Ps1VkFrame *)` (when `game_vk_composite_wanted()`) records the game's passes over the picture at
the field's end (the frame's command buffer, the picture, VRAM, samplers, the display area, the render scale);
`game_vk_init()` / `game_vk_close()`; `pvk_*` (pipeline cache, shader modules, images, buffers, barriers, push
descriptors, `pvk_pipeline` for a pass's pipeline with optional depth, a second target and instance data);
`ps1_gte_no_depthcue` (RTPS/RTPT leave IR0 0). A game's shaders live in game/shaders/ (`*.vert/.frag/.comp`, its own
`.glsl` includes), compiled by ps1.mk into <build>/inc/NAME_STAGE.h; never committed compiled.

## Checks (make -f ps1/tests/ps1.mk TARGET, from the toolkit folder, on a farm PC)

| Target | What | Needs |
| --- | --- | --- |
| check | instruction check: translated vs the IOP core's interpreter + load delay (Stage 1) | nothing |
| check-ac3 | the same with ACE3.BIN's own words, and its whole translation compiled | AC3 disc 1 |
| gte-check | ps1-tests' gte/test-all (1,150 console-measured cases) on gte.c and on Gte.cs's rules; edge cases; UNR division vs exact | work/ref/ps1-tests |
| hw-check | root counters, IRQ/field clock, DMA6 (otc-test's assertions), DICR, GPU transfers | nothing |
| ps1tests | ps1-tests' gte/test-all and dma/otc-test built for the PS1 (tests/sdk), run on ps1run, output diffed with the console's psx.log | work/ref/ps1-tests, ld.lld-20 |
| ac3-boot | AC3 (LWT) translated, booted from both discs headless for AC3_FRAMES fields; boot log summary | both AC3 discs (on the PCs that have them) |
| gpu-tests | ps1-tests' GPU programs (12) built with tests/sdk, run on ps1run: VRAM vs vram.png (vramcmp.py), or psx.log | work/ref/ps1-tests (gpu/, common/) |
| ac3-route | AC3 headless on the reference route (Start held 6 fields every 120 from 300, a virtual pad), AC3_ROUTE_FRAMES fields, frames every AC3_DUMP_EVERY, the sound's levels | both AC3 discs |
| av-check | MDEC, XA-ADPCM and SPU unit checks (psx-spx formulas worked by hand) | nothing |
| gpu-tests-vk | gpu-tests, then the same programs through the Vulkan renderer: VRAM vs vram.png / psx.log, and vs the software renderer's VRAM | as gpu-tests, a Vulkan device |
| ac3-route AC3_ROUTE_ARGS="--renderer both" | the route with both renderers, compared at every dump field (vkcmp) | both AC3 discs, a Vulkan device |
| tests/games/ac3/check.sh | AC3 out of tree vs AC3's own build (Stage 6): build, ref, route, wide, menu, vk | both AC3 discs |
| ac3-prof | AC3 built with -DPS1_PROF: guest cycles per field by kind, display starts and VSync calls per field, top loop sites (AC3_PROF_FROM/TO, AC3_START_END) | both AC3 discs |
