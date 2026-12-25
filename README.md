# AntStation Toolkit (was ps2box)

Shared toolkit for the PS2 ports, PSP to follow (see ANTSTATION.md; sibling of AntBox and AntiStatic):
a static recompiler for the Emotion Engine plus an HLE runtime (kernel, SIF/IOP, DMA, hardware),
on which each game builds. Started 2026-11-18 from Tokyo Xtreme Racer Zero's translator and
runtime (the PCSX2-checked ones), with The Fast and the Furious's additions merged in.
Maintained in a private true copy; the public repository is an audited export of it.

PS2 games on it: The Fast and the Furious (F&F), Tokyo Xtreme Racer Zero (TXR0).

## Layout

```
ps2box.mk         build rules a game's Makefile includes (sets BIN and ELF first)
tools/
  eec.py          EE (R5900) -> C translator: discovery, one C function per guest function; with
                  --image several images as one program (ERX modules relocated, liberx stubs linked)
  liberx.py       ERX placement/relocation and liberx export/import tables (eec.py, python2's erxinfo)
  insntest.py     instruction check against PCSX2 (test ELF of a game's own encodings)
  pcsx2run.sh     runs the flatpak PCSX2 headless with its own config; guards the user's PCSX2.ini
  ghcheck.py      Ghidra cross-check of discovery
  install.py      sets up a player's own copy: checks the disc image, takes the game's program out of it (config/game.py names the disc)
  chdiso.py       read/extract/verify a CD-type CHD; `iso` writes the 2048-byte image
  ps2elf.py       ELF sections, VU1 overlay table (.DVP.ovlytab)
  eedis.py        instruction survey/disassembly (no rabbitizer needed)
  discover.py     F&F's standalone discovery (its passes are now also in eec.py)
runtime/
  ee.h            CPU state and the operations generated code uses
  mem.c/.h        4 GB guest window through the GS segment, RAM mirrors, scratchpad
  kernel.c/.h     syscalls, threads as fibers, semaphores, INTC/DMAC handlers, alarms, VBLANK
  hw.c            hardware registers, timers, INTC latch, VU0 control registers
  dmac.c/.h       DMA controller (normal/chain/interleave, scratchpad); GIF/IPU to devstub.c
  vif.c           VIF0/VIF1: VIFcodes, unpack, MPG uploads, XGKICK hand-off
  vu1.c, vu.h     VU micro-mode interpreter (VU0/VU1 state, micro memory)
  gif.c/.h        GIF PATH1/2/3: tags, PACKED/REGLIST/IMAGE into the GS (from ps2-native-recomp, MIT; NOTICE)
  gs.c/.h, gs_mem.c, gs_raster.c  software GS, the checking reference: registers and display, local memory
                  and transfers, rasterizer (from ps2-native-recomp, MIT; NOTICE)
  sif.c, iop.c/.h IOP end of the SIF: commands, RPC, LOADFILE, IOP heap, CDVD, FILEIO
  iopcore.c/.h, iop_kernel*.c, spu2.c/.h  the IOP core: a game's own IRX modules on an R3000 interpreter, IOP kernel
                  and library HLE (cdvdman over cd.c: iop_kernel_cdvd.c), SPU2 (from ps2-native-recomp, MIT; NOTICE; record in runtime/IOP.md)
  cd.c            sector reads from the game's disc image
  iofs.c/.h       the IOP's file devices and one fd table for the ioman HLE and the FILEIO server (cdrom0:
                  built in; layers add theirs, e.g. python2's hdd0:/pfsN:)
  pads.c/.h       every controller (SDL): merged for one player, slots by identity for two, VPADS test pads
  pad.c/.h, mc.c  PADMAN, MCSERV (memory card as a host folder, ~/.local/share/<share_dir>/memcard/port0)
  game.h          what a game supplies (g_game) and hooks the toolkit calls
  weak.c          no-op defaults for parts not built yet
  video.c/.h      SDL3 window + Vulkan swapchain presenter; --headless, --dump DIR (PNG frames); keyboard -> pad 0
  movie.c/.h      native PSS player (libavcodec MPEG-2 + PCM audio) a game hooks in place of libmpeg/IPU
  main.c          loads the ELF, starts the kernel
third_party/sdl3  SDL3 build (from the MCLR port; not in git)
tests/insn_main.c harness for insntest.py
tests/all.sh       every unit check below, side by side (bash tests/all.sh)
tests/dma_vu0_test.c, vu.mk  DMA chains and the MFIFO, VU0 macro instructions, sceSifLoadElf (make -f tests/vu.mk check)
tests/pads_test.c  controller checks (make -f tests/pads.mk check): late plug-in, unplug, silent pads, split
tests/gs_test.c   software GS checks (105: swizzles, transfers, primitives, CLUT, display)
tests/vu_vif_test.c VU/VIF regression checks (cases from ps2-native-recomp, MIT; see NOTICE)
tests/iop_test.c, iop_cdvd_test.c, iop_harness.c, iop.mk  IOP core checks (cdvdman on a fake disc too) and the IRX harness (make -f tests/iop.mk check)
tools/export_public.sh the public copy, made and audited by AntTools (third_party/anttools, publish/)
```

PS1 layer (ps1/README.md is its layout and game interface, ps1/DESIGN.md the plan and results): Stage 1 the
translator and instruction check, Stage 2 (2026-11-24) the runtime: BIOS HLE, interrupts, DMA, timers, CD-ROM,
the GPU's command side, the interpreter for overlays and the GTE; AC3 boots its loader and ACE3.BIN headless.
```
ps1/tools/              psxc.py (R3000 -> C, exact load delays), psxdisc.py (ISO 9660), insncheck.py
ps1/runtime/            cpu.h, main/mem/hw/dma/gpu/cdrom/spu/bios/interp/gte.c, game.h, weak.c
ps1/ps1.mk              build rules a PS1 game includes
ps1/tests/              instruction, GTE, hardware and ps1-tests checks; sdk/ for building ps1-tests programs
```

Konami Python 2 layer (python2/DESIGN.md is the plan and the record of each stage), on the PS2 core: stages 1-4
(2026-11-30) are the HDD as files (hddfs), the P2IO board model, the usbd HLE and multi-image/ERX translation.
```
python2/python2.mk      included after ps2box.mk by a Python 2 game
python2/runtime/        hddfs, p2io/acio/dallas/sci_thrilldrive, p2cfg (python2.ini), usbd, erx
python2/tools/          erxinfo.py (an ELF's or ERX's liberx tables)
python2/tests/          python2.mk (unit tests on synthetic data), check.sh (farm entry), regen_compare.sh
```

## Pinning (2026-11-23)
Each game pins its own toolkit version: a git submodule at third_party/antstation (URL
https://github.com/AntAir267/AntStation.git) checked out at a tag, `PS2BOX ?= third_party/antstation` in
its Makefile, SDL3/.venv pointed at a local build. To change toolkit code, build against the live folder
(`make PS2BOX=<path to the toolkit checkout>`) until the change is tagged, then move the pin. Release notes
say "Regenerate: yes/no".

Since the AntTools vk move (after v0.7.0), the toolkit builds AntTools' Vulkan bring-up, pipeline cache and PNG writer from its own
submodule, third_party/anttools. **A game moving to that release runs one more command** after moving its pin:
`git submodule update --init --recursive` (a fresh clone: `git clone --recursive`). Nothing changes in its Makefile;
without it, make stops with "AntTools isn't checked out at .../third_party/anttools".
A game that shows nothing new for 20 s says so on stderr (`[HANG] no flip for N s`, runtime/hang.c; PS2, PSP and PS1; it only
reports). `ANTSTATION_HANG=N` sets the seconds, 0 turns it off; `ANTSTATION_HANG_TEST=N` stops the game after N s to test a check.

`PS2_GS=vk` draws the PS2's graphics on the GPU with Vulkan compute instead of the CPU, and `PS2_GS=check` runs both and compares GS
memory; `PS2_GS=soft` (the CPU) is the default. New and experimental: runtime/GSVK.md. PS2 builds need `glslangValidator` for its
shaders. Its checks: `make -f tests/gsvk.mk check` (needs a GPU with 64-bit shader maths).

Vulkan switches for the window (runtime/video.c): `PS2_VK_VALIDATE=1` (the validation layer; the old
`TXR0_VK_VALIDATE` still works), `PS2_VK_DEVICE=<part of the name>` (pick the GPU).

## A PS2 game on AntStation

```
<game>/Makefile        BIN = name, ELF = path, include $(PS2BOX)/ps2box.mk
<game>/game/*.c        defines `const Ps2Game g_game` (runtime/game.h): boot ELF name, share
                       folder, disc image, LOADFILE version, the game's own RPC servers and SIF
                       commands; plus its hooks (C called from PATCH_ENTRY)
<game>/config/patches.py   PATCH_ENTRY / PATCH_AFTER / PATCH_JUMP (address -> C), HOOKS
                       (prototypes), CODE_END (only for ELFs without section headers),
                       PATCH_EXCLUDE = [(start, end), ...]: code ranges discovery never walks and
                       eec.py never translates (encrypted or self-modifying bodies). The only way in is
                       a PATCH_ENTRY at the target address, which becomes that function's whole body
                       (a hook); any call, jump, branch or fall-through into an excluded range without
                       one fails the build with "ADDR calls/jumps to TARGET inside PATCH_EXCLUDE range
                       ...". report.txt lists the ranges and hooks; entries.txt marks hooks "hook".
                       PATCH_TABLES = {jr address: (table, entries)}: a switch whose table eec.py can't
                       find itself (report.txt lists the unresolved ones)
<game>/config/extra_entries.txt   function starts found at run time
```
A program of several images sets `IMAGES` (eec.py's `--image ...` arguments) and `IMAGE_FILES` (the files to
watch) before the include; `ELF` is then the main one. A game with real IOP modules names them in
`g_game.iop_modules` (the start of a name is enough for modules it loads from memory); `g_game.file_name` can
redirect or hide a file asked for through the newer file library (sceFs).
`make` regenerates `gen/` when eec.py or config/ changes, then builds `build/<BIN>`.
Game files stay in `~/.local/share/<game>/` (disc/ with the ELF, the .iso, memcard/).
Python: `.venv` has rabbitizer 1.16.2 (from pip).
