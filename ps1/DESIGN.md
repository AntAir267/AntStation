# AntStation Toolkit: PS1 layer, design (Stage 1 approved 2026-11-25; Stages 2-6 built)

A PS1 layer was approved on 2026-11-24, proven on an Ace Combat 3 port (ac3-electrosphere). This file is
the plan; Stage 1 (this commit) is the plan, the R3000 translator and its instruction check. Owner: the AntStation
chat. Status markers as in CLAUDE-RULES: [verified] with the evidence, [guess] otherwise.

## Layout (as PSP's: tools/ + runtime/ + a .mk a game includes)

```
ps1/DESIGN.md           this plan
ps1/tools/psxc.py       R3000A (MIPS I + COP0 + GTE) -> C translator: PS-X EXE or raw image (overlays)  [Stage 1]
ps1/tools/psxdisc.py    ISO 9660 on a raw/2048 CD image: ls, SYSTEM.CNF boot name, extract one file      [Stage 1]
ps1/tools/insncheck.py  builds the instruction check's test program (synthetic + a game's own words)   [Stage 1]
ps1/runtime/cpu.h       guest CPU, memory access, the operations generated code calls                  [Stage 1]
ps1/runtime/gte_stub.c  stand-in GTE (plain registers) until gte.c                                     [Stage 1]
ps1/tests/insn_check.c, insn_oracle.c, insn_check.h, ps1.mk, mutate.sh   the instruction check          [Stage 1]
ps1/ps1.mk              build rules a game includes                                                    [Stage 2]
ps1/runtime/            main, memory map, bios*.c, irq/timers/dma, interp.c, gte.c, cdrom.c, gpu*.c,
                        vk*.c, spu.c (on runtime/spu2.c's voices), mdec.c, sio.c (pads + card), game.h, weak.c
tests/games/ac3/        AC3 built out of tree, the proof (as tests/games/mclr)                         [Stage 6]
```

## What AC3 needs (read from ac3-electrosphere and its owner's notes; nothing copied)

- **Program**: the boot file SLPS_020.20 is only a loader; the game is **ACE3.BIN**, a PS-X EXE: load 0x80010000,
  0xad000 bytes, entry 0x8002572c, header gp 0 (crt0 sets gp = 0x800BCB74 [AC3 owner]), stack 0x801ffff0
  [verified: header read by psxc.py]. Target is the Load Word Team English build (SHA-256 15cf074d..., on both
  English discs): it adds a function at 0x80025178-0x80025220 over debug strings, called from the jal at 0x80055A3C.
- **Overlays**: code loaded at run time beyond ACE3.BIN. The AC3 owner gives the window 0x800F0000-0x800FFFFF and
  the most frequent indirect-call targets missing from sal063's table: 0x800FD698, 0x800CD07C, 0x8002A200. Our
  discovery does find 0x8002A200 as a function inside ACE3.BIN [verified: psxc.py report, reached through the gap
  scan]; 0x800CD07C lies past the EXE (0x800BD000) and outside that window [verified: arithmetic], so overlays (or
  code copied to RAM) live there too [guess: a second overlay area in the BSS range]. sal063 runs overlays through
  an interpreter (runtime/ac3_interp.c).
- **Level of its runtime**: hardware level for the GPU (software and Vulkan), SPU, MDEC, XA, CD, plus **236 Psy-Q
  library functions taken native** (runtime/hle/hle_functions.txt: libcd/CD_*, libgpu, libpress DecDCT*, libspu,
  libpad, libcard/_bu_init/_card_*, libetc VSync/callbacks, libapi events/critical sections, libc memcpy..printf,
  setjmp/longjmp), matched by signatures (recomp/psyq_symbols.json) with 3 hand overrides where masked signatures
  are identical (tools/manual_symbols.txt). One binding (PadInitDirect) had to be undone because the HLE skipped
  state the rest of libpad needed. 40 BIOS calls.
- **Namco's own CD layer** on top of libcd (index read 0x8002AE0C, disc status 0x8002B504, stream-on-disc
  0x8002CB58): the two-disc merge (ACE.SPH/ACE.BPH per stream and pack record; 168 of 487 streams only on disc 2)
  works at that level, and file positions come from each disc's own ISO directory.
- **Heavy hardware use**: XA/STR streaming with MDEC movies, the GTE throughout, 30 fps in flight.
- **Port features** (stay AC3's, see the end): widescreen (GTE X scale, the frustum caller at ra 0x8005F950 also
  gets H scaled; flight only), controller menu overlay, Esc filter, rumble, pipeline cache, --settings/--cards.

## The level our runtime works at

**Decision (proposed): hardware registers (MMIO) + BIOS HLE as the base, like the PS2 and PSP layers; Sony-library
HLE only as an opt-in per game, per function, through config/patches.py (PATCH_ENTRY to C), when a profile or an
enhancement asks for it.**

For the hardware level:
- It runs any PS1 game: Psy-Q of every version, games on their own libraries (Namco's CD layer above is one), and
  hand-written code that pokes registers. Library HLE needs each function identified in each game; signature
  matching is the weak link: AC3's own matcher needed manual overrides for byte-identical functions and named
  DecDCToutCallback (0x800ACB34) CdGetToc until fixed by hand, and an HLE that skipped side effects (PadInitDirect) broke the
  library around it. Every new game re-opens that.
- Correctness has a reference: hardware behaviour is documented (psx-spx) and testable with test programs; a
  library reconstruction is checked only against the games that use it.
- It is the toolkit's pattern: PS2 (kernel HLE + DMAC/VIF/GS/SPU2 registers), PSP (kernel HLE + GE lists), so
  hooks, test switches and checks carry over.
- The cost is small on this hardware: a PS1 frame is at most ~0.56 M CPU cycles (33.87 MHz / 60); the GPU's GP0 stream (DMA ch2 walking
  the ordering table) is a few thousand words a frame, cheap to parse in C. The real costs are drawing (the
  renderer) and timing-exact CD/SPU, which library HLE doesn't remove anyway (sal063's keeps hardware-level GPU,
  SPU, MDEC and XA too).

For library HLE (why it stays available): it gives semantic points (DrawOTag, CdRead, StSetRing) that are handy
for enhancements and for bypassing timing-fragile paths. Plan: when a game needs it, a game hook replaces the
function in its config (as AC3's Namco CD merge will), and a library-level helper set can grow in ps1/runtime/hle/
later. A stopgap is allowed if CD-ROM timing blocks AC3: HLE of libcd's CdRead/streaming in AC3's config, logged as
a known deviation, until cdrom.c holds.

**BIOS HLE** (A0/B0/C0 tables, no BIOS image, as RecompOne): the BIOS calls themselves (memory, strings, events,
threads, root counters, file I/O on cdrom: and bu00:, memory card), plus exception handling done in C: an interrupt
runs the C0 SysEnqIntRP chain (game handlers through guest_fn), the default handlers (VBLANK/root counter/CD/DMA
events, DeliverEvent), HookEntryInt/ReturnFromException with the jmp_buf the game gave, then the game's code
continues. Kernel RAM (0x0-0xFFFF) gets the tables games read (the A0/B0/C0 vectors at 0xA0/0xB0/0xC0, the
exception vector at 0x80, the event/TCB tables) so code that patches or inspects them still works [guess: AC3's
own needs to be read in Stage 2].

## Pieces and sources

| Piece | Source | Notes |
| --- | --- | --- |
| R3000 translator | ours (psxc.py, Stage 1) | sibling of eec.py/mipsc.py; below |
| Interpreter (overlays, fallback, lockstep) | ours (interp.c) | load delays + GTE + PS1 memory map; the IOP core's iop_execute is tied to IOP memory and has neither, so a small PS1 one (~600 lines) is written; it doubles as a lockstep oracle for translated functions |
| GTE | port of RecompOne Runtime/Hardware/Gte.cs (MIT, Copyright (c) 2026 flaffy) | the arithmetic core only (RTPS/RTPT/NCLIP/MVMVA/NC*/DPC*/INTPL/SQR/OP/AVSZ/GPF/GPL, flags, the UNR division table, register read/write quirks); its float/camera/interpolation side is left out. Header naming Gte.cs + MIT notice, NOTICE entry, as commit 1c28ad4 did. Hooks: game_gte_project (AC3's widescreen) |
| SPU | runtime/spu2.c's voice core | the PS1 SPU is one SPU2 core: 24 voices, 512 KB, same ADPCM/ADSR/reverb maths (psx-spx); new: the 0x1F801C00 register map, CD audio input (XA + CD-DA) with CD volume, noise/pitch-mod wiring, IRQ address. spu2.c is per-core already (Core cores[2]) [verified: read]; how much needs splitting out of its IOP-clock and PS2 rings is [guess] |
| GPU | ours: software reference (gpu_sw.c) + Vulkan renderer in the PSP GE style | GP0/GP1, VRAM 1024x512x16, texture pages/CLUT/semi-transparency/dither/mask bits, display modes. The reference follows psx-spx's rules and RecompOne's GpuRaster.cs ("old soft raster", MIT) as a model. Correction to the brief: RecompOne's Gpu/Interp (InterpBackend, TransformInterp) is a frame *interpolation* layer (in-between frames at higher rates), not a software renderer [verified: read]; it is the model for a later AC3 60 fps option, an enhancement |
| MDEC | port of RecompOne Mdec.cs (MIT), checked against psx-spx | RLE + IDCT + YUV->RGB 15/24 bit, DMA 0/1 |
| CD-ROM | ours, RecompOne CdController.cs as the model | command/response/IRQ state machine (INT1-5), Setloc/ReadN/ReadS, Mode2 Form1/Form2, XA filter (file/channel) + ADPCM decode to the SPU, sector timing at 1x/2x on the CPU clock, the disc image (.bin/.cue, CHD later); several discs per game (swap on the game's request; AC3's merge stays AC3's) |
| Timers, DMA, IRQ | ours | I_STAT/I_MASK, root counters 0-2 (sysclock, dot clock, hblank sources), DMA 0-6 (MDEC in/out, GPU, CD, SPU, PIO, OTC) on the CPU clock |
| Memory card | ours | SIO0 card protocol + BIOS bu00: functions; 128 KB raw .mcd files, compatible with AC3's existing saves/card1.mcd [guess: same format; check] |
| Pads | runtime/pads.c's merging (every controller, VPADS) + our SIO0 pad protocol | digital, DualShock analog (0x42 poll, config 0x43/0x44/0x45/0x4D, actuators for rumble) |
| Overlays | translated ahead of time + the interpreter | below |
| Precision (PGXP-like) | ours | below |

## The translator (Stage 1, ps1/tools/psxc.py)

Shared approach with eec.py and mipsc.py: one C function per guest function, jal = C call, jr ra = return, a jump
into another function's entry = musttail, local jumps = goto, jump tables = switch, anything else through
guest_fn(address) (program table, then overlays, BIOS dispatchers, interpreter); IRQ_CHECK(c, n) on every backward
branch (n = the loop's length in instructions: the time base for timers and interrupts). Function starts below the
entry (loop bodies) start with a goto, as eec.py since v0.5.1. PS1 specifics:

- **Load delays**, exactly. For each load (lb lbu lh lhu lw lwl lwr, mfc0, mfc2, cfc2) the translator looks at the
  next instruction. If it reads the target or loads into it, the value goes into a temporary and the register is
  written after that instruction: cancelled when it writes the register itself (its write wins), dropped when it
  is a second load into the register, and lwl/lwr merge with the pending value. A branch after a load reads the
  old value and the write lands before its delay slot. Otherwise the write is immediate (identical). If the next
  instruction is also a branch target, the pair is emitted inline and the target gets its own copy. Not exact (and
  listed in report.txt): a load in a branch delay slot whose successor reads the register (the delay would cross
  into the target) and a delay that runs into the next function. ACE3.BIN has none of either [verified: report].
- **Branch delay slots** as on the other sides; a branch into another branch's delay slot runs the slot on its own
  and continues after it. (The walk in eec.py and mipsc.py stops at such a slot and loses the code after it:
  ACE3.BIN has 4 of these, one at 0x800a6340 [verified: generated C before/after]; reported to the owners.)
- **No FPU, no likely branches, no MIPS II.** REGIMM decodes as the R3000 does: bit 16 = ge/lt, link only when
  bits 17-20 are 1000 (rt 0x10/0x11); rt 2/3/0x12/0x13 are plain bltz/bgez [verified: instruction check]. bltzal/
  bgezal link whether taken or not and are calls (their target becomes a function).
- **COP0** (mfc0 delayed, mtc0, rfe) and **COP2 = GTE** (mfc2/cfc2 delayed, mtc2/ctc2, lwc2/swc2, commands with
  their 25-bit word) call the runtime (cpu.h).
- **Overflow**: ADD/ADDI/SUB do not trap (ADDO/SUBO in cpu.h; `-DPS1_OVERFLOW_LOG` logs each overflow with its
  address). A trap would run the BIOS's exception handler, which reports and halts; games built with Sony's GCC use
  addu/addiu, and the trapping forms appear in hand-written library code (ACE3.BIN: 47 add, 98 addi, 21 sub
  [verified: report]) where an overflow would be a crash on the console too. If a game ever relies on the trap,
  the log finds it.
- **Unaligned** lwl/lwr/swl/swr as the R3000 (little endian), checked at every byte offset. Misaligned lw/sw
  address errors are not raised.
- **Discovery** (a PS-X EXE has no sections, code and data share the image): recursive descent from the entry
  through every jal/bal target, branch, j and jump table; then, to a fixpoint, function starts from words outside
  code pointing at a function-like start, lui/addiu and lui/ori pairs in code, and unreached code that opens with
  `addiu sp, sp, -N` or follows a jr (return or BIOS stub) and decodes up to a leaving jump (gap entries). Jump
  tables: the GCC pattern (sltiu bound; lui base, maybe in a saved register set up far before; addu/add; lw; jr)
  [verified: 51 of AC3's 51, same targets]. BIOS calls are `jr t2` to 0xa0/0xb0/0xc0 (guest_fn's BIOS dispatch).
  `--raw BASE --entries FILE` translates an overlay or a test image.

**ACE3.BIN (LWT)** [verified: psxc.py locally, and on a worker inside the check]: 1,946 functions (1,383 hard, 563
soft), 141,723 of 177,152 words reached as code, 51 jump tables, 40 BIOS calls, 148 jalr, 6 jr through guest_fn,
462 GTE commands, 122 delayed loads (every one an lwl/lwr pair: the game has no other load whose delay can be
seen), 4 branches into delay slots, 0 untranslated instructions; the whole translation compiles (clang-20, -O1).
Against AC3's analysis_lwt.json (1,731 functions): 1,722 found, the LWT function and 0x8002A200 among them. Of the 9
not found, 7 are entry points inside code we reach as part of another function (libgte routines entered after a
fall-through, e.g. avsz3 at 0x800a7258; 0x80088130, 0x800b0118) [verified: in our code set], 0x800a6268 is not an
instruction, and 0x800a6428 follows an unconditional `b` (the gap scan starts only after a jr, since after j/b it
split functions at every mid-function jump) [verified: discovery runs]. A call to any of these from an overlay goes
to guest_fn's fallback (the interpreter) until the cross-image scan below adds it. 224 starts are ours only, 219 of them inside their functions (split points: a fall into an entry is a
tail call, same behaviour).

## Overlays

From the first boot, two paths behind guest_fn:
1. **The interpreter** (interp.c): any address no table covers runs interpreted, and calls back into translated
   code through guest_fn whenever its target has a C function. Correct from day one; logs each overlay entry
   (address, a hash of the code around it) to `<share>/cache/overlays.txt`.
2. **Translated ahead of time**, like PS2's VU programs: each overlay image is translated with `psxc.py --raw BASE`
   into its own table, chosen by guest_fn_slow by window and content hash (checked when code in a window is first
   called after a DMA/CD/CPU write into it; a write sets the window's dirty flag). The images come from the
   player's own disc at build/install time, never from the repo: either a list of (disc file, offset, size, base)
   in the game's config when the game's overlay files are known, or captured: the interpreter's log plus a dump of
   the window at first call (`<PREFIX>_OVL_DUMP`) once, and the build translates the dumps. For AC3 the overlay
   files and their loading are Stage 6 work (where in ACE.BPB/SPB they come from is [guess: pack records]).
   A cross-image pass adds entries to the main program for every address an overlay jumps or calls into (the 7
   mid-function libgte entries above are the kind), as RecompOne's ScanCrossImage does.

## Precision (an enhancement option, off = the original)

Sub-pixel vertices, our own design: the GTE keeps a float copy of each SXY FIFO entry (and its depth); the store of
SXY to memory (swc2 / sw of mfc2) puts the float in a shadow table keyed by the RAM address; when GPU vertex words
arrive through DMA or GP0 writes, each word is looked up and, if its shadow still matches its value, the float
position is used (depth for perspective-correct texturing too). Every table hit checks the integer value, so a game
that changes the word gets the original. Option rows: off / sub-pixel / sub-pixel + perspective. AC3 has its own
PGXP in sal063's code (runtime/pgxp.c); ours is written from this design, nothing taken.

## Stages, sizes [guess] and checks

| Stage | Content | Size | Checks (oracles) |
| --- | --- | --- | --- |
| 1 (this) | DESIGN.md, psxc.py, psxdisc.py, instruction check | 1.9k lines | instruction check: synthetic + AC3's own words vs the IOP core + load-delay wrapper; mutation runs; discovery vs AC3's analysis.json |
| 2 | memory map, BIOS HLE (AC3's 40 calls first), exceptions/IRQ, timers, DMA, EXE boot from the disc (SYSTEM.CNF -> ACE3.BIN), CD-ROM data reads, interp.c, gte.c (RecompOne port), ps1.mk, game.h/weak.c | ~5k | GTE check (below); interpreter vs translated lockstep on AC3's functions (fncheck-style); boot log to the first GPU commands; IRQ/timer unit checks |
| 3 | software GPU (reference), display, frame/VRAM dumps, SIO0 pads (pads.c) and memory card | ~3.5k | VRAM hashes vs AC3's current build at the same fields of the reference route (both headless); GPU unit checks from psx-spx rules |
| 4 | SPU on spu2.c's voices, XA/CD audio, MDEC, STR movies | ~3k | ADPCM/ADSR/reverb unit checks (as iop_test.c), MDEC block checks, WAV of the intro vs AC3's build |
| 5 | Vulkan renderer (PSP GE style: batched, saved pipelines, render scale), VRAM sync for read-backs and render-to-texture, precision option, widescreen hook | ~4k | same scenes software vs Vulkan (frame compares, --vk-software), validation layers on NVIDIA, AMD run |
| 6 | AC3 out of tree (tests/games/ac3), overlays translated, the move | ~1k + AC3's game code | the proof below |

The GTE check: RecompOne's GTE is the code; the oracle has to be another source. Options: hand-computed cases from
psx-spx's formulas (as iop_test.c did for ADPCM), AC3's current build run as a black box (its selftest_gte, or its
GTE fed the same register states through a small logging harness: running it, not copying it), or hardware test
programs' published results (downloads listed below, need the maintainer's yes).

## The instruction check (Stage 1)

`make -f ps1/tests/ps1.mk check` (synthetic) and `check-ac3` (plus ACE3.BIN's own words, extracted from the disc
inside the job; T7/the AMD laptop). Each case is a small function in a test image, run from 64 register states (edge and
random values, equal-register and zero variants for branches and ALU, memory operands rebased onto a 4 KB buffer at
every allowed alignment) through the translated C and through the oracle; all 31 registers, HI/LO, COP0, the 64
GTE registers and the buffer must match. Cases: every MIPS I form (shifts at 0/1/15/31, r0 as source and
destination, edge immediates), mult/div edge cases, all loads/stores at all offsets, COP0 moves and rfe, all 64 GTE
moves, lwc2/swc2, GTE commands (stub), 10 delayed loads x 13 followers (reads as rs/rt/store data, overwrite,
read+overwrite, double load, lwl/lwr merge, mtc2, mult, a second delayed move, lwl+lwr chains), branches reading a
just-loaded register, every branch taken and not, the REGIMM decode quirks, bltzal/bgezal, jal, jalr (also with its
target loaded just before), a jump table, a branch into a delay slot, a load in a branch delay slot, a tail call, a
fall into the next function, a jump into the middle of another function, jr through guest_fn, a backward loop.

**The oracle** is runtime/iopcore.c's iop_execute, the IOP core's R3000 interpreter (MIT, from ps2-native-recomp),
unchanged, one instruction per call, with ps1/tests/insn_oracle.c around it for what it lacks: the load delay
(iop_execute writes loads at once, IOP.md's documented choice) and COP0/COP2 as plain registers. How far it can be
trusted: iop_test.c's 70 checks with expected values worked out by hand from psx-spx (ALU, delay slots, lwl/lwr/
swl/swr at all offsets, mult/div edge cases including /0 and INT_MIN/-1, mtc0/mfc0/rfe); and it runs real IOP
modules (TXR0's GNKSOUND chain and F&F's IOPMAIN) to the right sound and disc reads [IOP.md, verified there]. Its
limits: the load-delay rules here and in psxc.py come from the same reading of psx-spx/DuckStation's documented
behaviour (not independent: a shared misreading would pass); GTE maths not covered (stub on both sides); no
exceptions (overflow, address error, break/syscall) and no timing; COP0 beyond SR/Cause/EPC is plain storage. A
hardware-measured test (CPU test programs with results from a console) is the independent check still missing.

**Results** [verified: T7 runs 2026-11-24, work/t7/20261124-192*]: synthetic 1,324 cases x 64 states, 0 failed;
with ACE3.BIN's 606 distinct words over 67 mnemonics, 1,930 cases x 64 states, 0 failed; ACE3.BIN's full
translation compiles. Mutations (ps1/tests/mutate.sh, each in a scratch copy) are caught: no load delay in the
translator 158 cases fail; immediate loads in the oracle 158; no lwl/lwr merge with the pending value 9; wrong DIV
by zero 5; no bltzal link 2; SWL shifted the wrong way 21.

## AC3 proven out of tree (Stage 6)

tests/games/ac3 (as tests/games/mclr): Makefile including ps1/ps1.mk, config/patches.py (the Namco CD hooks for the
two-disc merge at 0x8002AE0C/0x8002B504/0x8002CB58, the widescreen frustum hook at the caller with ra 0x8005F950, the
LWT program), config/extra_entries.txt, game/ac3.c (g_game, settings rows, rumble mapping). Built from the player's
own English discs. Compared with AC3's current build (sal063 + its port changes) on its reference route: Start held
for 6 fields every 120 from field 300, to mission 1 and 4+ minutes of flight, headless, same input on both (our
VPADS or a reader for AC3I recordings, 24 bytes per field, written from the format, not their code):
- the boot's BIOS and CD request sequence (files, sectors) the same;
- buffer swaps per field the same (their run: 19,998 swaps in 36,000 fields, 30 fps in flight);
- VRAM snapshots at fixed fields (their --capture-every and tools/play/vram_png.py on their side, our VRAM dump on
  ours): the same frames, with differences only where the rasterisers differ (counted, shown);
- game state: RAM checksums of the game's own state at fixed fields equal; then the same route at the maintainer's settings.
Then AC3's chat moves to the toolkit (its own submodule pin), as MCLA did.

## What stays AC3's (game code, not the toolkit)

Widescreen (the GTE X scale through game_gte_project and the frustum H fix, flight only, 16:9 / 16:10 on the Deck),
the two-disc merge (Namco CD layer), the LWT English build choice, the controller menu as signed off (hold Select
0.75 s opens the settings overlay, B closes, L1/R1 switch tabs, Start does nothing), the Esc-within-150 ms drop for
the Deck's Desktop Mode, the settings overlay itself (AC3's menus are fixed art), --settings <file> and --cards
<dir> (the launcher install uses them), AC3_TEST_PAD (VPADS covers it). The toolkit gives: every controller merged
into pad 1 with keyboard alongside and rumble on all (runtime/pads.c), DualShock actuators -> rumble, saved
pipelines, memory cards as files in a folder the game names. The Esc filter is a candidate for the shared pad layer
later (any port on the Deck in Desktop Mode has it [guess]).

## Downloads wanted (none made; each needs the maintainer's yes)

| What | Source | Licence | Size | Use |
| --- | --- | --- | --- | --- |
| ps1-tests (CPU, GTE, GPU, timers, DMA test programs with console-captured results) | github.com/JaCzekanski/ps1-tests | MIT [verified: LICENSE] | 29 MB | cloned (the maintainer's yes, 2026-11-25) to work/ref/ps1-tests at f727802; Stage 2's GTE and DMA oracle |
| amidog's PSX CPU/GTE tests | archived on psx-dev sites | none stated [guess] | < 1 MB | second hardware-measured CPU/GTE check |
| DuckStation (AppImage) | github.com/stenzek/duckstation releases | CC BY-NC-ND 4.0 / GPL-3 by version [guess: check] | ~30 MB | run-only oracle (as PCSX2 is for PS2): run test programs and our cases, nothing copied |
| PCSX-Redux OpenBIOS (source) | github.com/pcsx-redux/nugget (openbios/) | MIT [verified] | a few MB | cloned (the maintainer's yes) to work/ref/nugget-openbios at 56e2e25; bios.c's behaviour reference (no code taken) |
No PS1 BIOS image is wanted or needed.

## Open questions for review

1. The level (hardware + BIOS HLE, library HLE opt-in per game) and the libcd stopgap for AC3 if CD timing blocks.
2. Overlays: interpreter from the first boot, translation from captured dumps vs from disc offsets in config.
3. Writing a PS1 interpreter (interp.c) instead of generalising the IOP core's (its memory and HLE are IOP's).
4. Downloads above, especially a hardware-measured test set for the load-delay rules and the GTE.

## Stage 2 (2026-11-24): the runtime, built as approved

### What was built [verified: the NVIDIA build PC runs named below, work/t7/20261124-2*]

ps1/runtime (about 3,000 lines with Stage 1's cpu.h): **main.c** (options, boot from SYSTEM.CNF, program table
arming, stats), **mem.c** (memory map; MDEC/SIO stubs), **hw.c** (scheduler, I_STAT/I_MASK, COP0, root counters,
field clock), **dma.c**, **gpu.c** (GP0 parsing/counts, VRAM transfers, GP1, GPUSTAT; no drawing), **cdrom.c** (images,
ISO 9660, the controller), **spu.c** (registers + sound RAM), **bios.c** (A0/B0/C0, kernel RAM, events, the exception
handler, heap, printf, files, Exec/LoadExec), **interp.c**, **gte.c** (RecompOne Gte.cs port), game.h/weak.c,
no_program.c; ps1/ps1.mk; ps1/tests gte_test.c, hw_test.c, sdk/ (crt0, BIOS stubs, mips1fix.py, elf2exe.py, GTE
helpers, build/run scripts), ac3_boot.sh; psxc.py: the image hash and entry in dispatch.c, loop cost with loads.

### Design changes and decisions made while building

- **The program table is armed, not always on** (cpu.h guest_fn): only once RAM holds the translated image (FNV-1a
  64 of it, emitted by psxc.py), checked at a program load and when its entry point is jumped to; an indirect call
  also checks the target word is still the translated one. AC3's loader SLPS_020.20 loads at 0x80120000 and runs
  interpreted; it Execs ACE3.BIN, which arms the table [verified: boot log "program table on: 80010000-800bd000"].
- **Exceptions in C with host longjmp**: bios_take_irq saves to the TCB in kernel RAM, pushes SR, walks the four
  ExCB chains (verifier, then handler with its result) as guest calls on an exception stack, then runs the game's
  HookEntryInt dispatcher (as a guest call from the jmp_buf's ra/sp/s0-s7/gp, v0 = 1) or the default exit.
  ReturnFromException longjmps (host) back to the end of bios_take_irq; registers come back from the TCB and SR is
  popped. Both of AC3's dispatchers (loader 0x8012cb44, game 0x800a24a4) run this way [verified: 7,624 interrupts
  taken, each ended by B0:17, in 3,600 fields].
- **Interrupts are taken at safe points**: IRQ_CHECK in translated loops, every taken branch in the interpreter,
  ExitCriticalSection, writes to I_MASK/SR, idle waits in WaitEvent.
- **Guest time counts loads**: a loop's IRQ_CHECK cost and the interpreter's time are 1 cycle per instruction plus
  4 per load (ps1-tests' cpu/access-time: about 5 cycles per RAM read). With 1 cycle per instruction, Psy-Q's
  counted timeout loops ran out before the event they wait for: AC3's loader printed "VSync: timeout" every field
  (422 times in 1,800 fields) [verified: run 20261124-204446]; with loads counted: none in 3,600 fields [verified:
  run 20261124-213638].
- **DMA runs to the end at once** (the CPU waits through a DMA on the console; otc-test reads its results right
  after the start); chopping, priorities and transfer time are not modelled.
- **CD-ROM**: responses wait while the game hasn't acknowledged the last one, and a sector due then waits too
  ("held", counted; the console would drop it). Seeks take a fixed 1/30 s [guess]. Real-time XA audio sectors are
  counted and skipped (Stage 4 plays them). Two discs: both images open, cd_select swaps, cd_read_sector/iso_find
  read either one by number; AC3's merge itself stays its Namco-layer hook (Stage 6) as decided. The boot only
  needed disc 1 so far [verified: "now at LBA ... on disc 1"].
- **Root counter sync modes**: timer 2's exact; timers 0/1 reset/gate at blanks approximately (mode 0's pause
  during the blank isn't modelled).
- **No BIOS ROM**: reads of 0xbfc00000 return 0; Krom2RawAdd points into it (a blank font). Psy-Q's _patch_*
  routines compare the handler code behind the C0 table with a pattern and skip when it differs; ours is zeros.
- **Memory cards and pads** answer "none" until Stage 3 (card events: timeout; SIO0: no /ACK, bytes read 0xff).
- **The interpreter** enters translated code at any jump to a function start or BIOS vector and returns to its C
  caller at the entry's return address with sp back at its entry value. Its time is measured without the C it
  calls. Overlay entry points are logged once per (address, code hash).

### Checks

**Instruction check (Stage 1, re-run on Stage 2's cpu.h and psxc.py)** [verified: runs 20261124-202344 and
-213638]: synthetic 1,324 cases x 64 states, 0 failed; with ACE3.BIN's words 1,930 cases x 64 states, 0 failed; the
whole ACE3.BIN translation compiles. The independent load-delay oracle asked for isn't in ps1-tests: it has no
load-delay program [verified: grep over its sources for delay/lwl/lwr finds only cop0.hpp's branch-delay bit]. Its
CPU programs are access-time (timings), code-in-io (code in I/O space), cop and io-access-bitwidth (both need
exceptions raised: coprocessor unusable, bus errors), so none checks load delays. Still open: a hardware-measured
load-delay test (amidog's CPU tests, a download needing the maintainer's yes) or a DuckStation run-only oracle.

**GTE** (make gte-check) [verified: runs 20261124-204446, -213638]:
- ps1-tests' gte/test-all, 1,150 console-measured cases (50 register write/read cases + 50 per command for the 22
  commands): **ours 1,150 of 1,150**. The same cases under Gte.cs's own rules (GTE_RECOMPONE build): 1,108 of 1,150;
  its 42 failures are MVMVA 12, RTPT 5, NCDS/CDP/NCDT 3-4 each, the rest 1-2, all from checking only the final MAC
  sum (the console checks and wraps every partial sum at 44 bits), the depth cue's first stage setting no MAC flags,
  and mx = 3 using RT.
- 30 edge cases worked out by hand (saturation, flags, partial-sum overflow, divide overflow, SX/SY/IR0/SZ
  clamps, mx = 3, LZCR, IRGB/ORGB, SXYP, H's sign, FLAG writes, AVSZ3): 0 fail; 4 differ under Gte.cs's rules (the
  partial-sum flags and the mx = 3 rows).
- UNR division over every SZ3 1-0xffff x 8 H values (393,212 quotients) against exact division: worst error 3
  (a characterisation; the console oracle for it is test-all's RTPS/RTPT cases).
- The test-all program built for the PS1 (tests/sdk) and run on ps1run (interpreted, since its _GTE_OP writes the
  command into its own code): see "ps1-tests programs".

**Hardware unit checks** (make hw-check) [verified: runs above]: 42 of 42: otc-test's 13 assertions against our
DMA6 registers, DICR flags and IRQ3, root counters (target reset, one-shot, 0xffff, /8, sync stop, 263 hblanks a
field as in ps1-tests' timers/psx.log, 991 dots in 5,000 cycles at 320 wide against the console's 983 with its
loop overhead), the field clock, I_STAT acknowledge, GPUSTAT bit 31, GPU transfers and parsing.

**ps1-tests programs** (make ps1tests): built with clang-20 for mips1 + ld.lld (LLVM keeps no MIPS I load delays:
the delay-slot filler is off and mips1fix.py puts a nop after every load), run on ps1run, output diffed with the
console's psx.log. Results [verified: run 20261124-213751]:
- gte/test-all (interpreted): "Passed tests: 1150 / Failed tests: 0", the console's psx.log line for line; our run
  also prints "Total tests: 1150", a line the program gained after psx.log was captured.
- dma/otc-test, interpreted and translated by psxc.py (program table armed over its image): all 13 of psx.log's
  "pass" lines, in order, no "fail" line; plus testOtcBigTransfer and testOtcControlBitsAfterTransferWithChopping
  passing, two tests runTests has that the console's log predates (psx.log has 13 lines for 15 tests).

Not run, and why: cpu/cop and cpu/io-access-bitwidth need exceptions raised (coprocessor unusable, bus errors),
which the runtime doesn't do (DESIGN "Overflow"; a game relying on them would show in the logs); cpu/access-time,
dma/chopping, dma/chain-looping and timers measure cycle timing against a console we don't model to the cycle, and
need psn00bsdk's libgpu/libetc (not downloaded); dma/dpcr needs SPU DMA reads with timeouts (Stage 4). The timers'
expected numbers are used in hw_test instead (hblanks per field, dot clock).

**AC3 boot** (make ac3-boot, headless on the NVIDIA build PC with both LWT discs) [verified: run 20261124-213638, 3,600 fields; again in -213751, 2,400 fields]:
1. SYSTEM.CNF (BOOT = cdrom:SLPS_020.20;1, STACK 801fff00); the loader (479,232 bytes at 0x80120000) runs in the
   interpreter: InitHeap, HookEntryInt (its dispatcher at 0x8012cb44), CdInit ("CD_init:addr=80193490"), ResetGraph,
   its own screens (121,923 polygons by field 1200), CD reads (sector DMA through its libcd).
2. At field ~1368 it Execs ACE3.BIN (A0:43, entry 0x8002572c); the program table arms; the game runs translated:
   its own CdInit and ResetGraph, InitHeap 0x800cbfec + 0x12c018, HookEntryInt (dispatcher 0x800a24a4), InitCard/
   StartCard, the GetB0Table/GetC0Table patches (left alone), its main loop drawing every field (GP0 lists through
   DMA2/OTC each field).
3. Overlays run interpreted from field ~1549: entry points 0x800cce98, **0x800cd07c** (the AC3 owner's second most
   frequent missing target), 0x800cc5d8, 0x800cc764 [verified: interp entry log]. Interpreter totals: 422.8 M
   instructions in 1.86 s host, almost all of it the loader; after the loader ACE3's overlays add about 19 M
   instructions over 2,200 fields (~9 k a field).
4. By field 3,600 (60 s of guest time in 2.13 s host): GP0 2.08 M words (121,923 polygons, 35,622 rectangles, 1,147
   fills, 1,178 VRAM copies, 828 CPU->VRAM uploads of 1.59 M pixels), CD 58 commands, 3,381 data sectors and 366 XA
   audio sectors (a ReadS stream near the end of disc 1, LBA 290,952: an STR movie), MDEC DMA 18 in / 320 out,
   SIO0 polled every field (10,270 control writes by field 2,400 once 16-bit SIO accesses were routed right).
- **Furthest point**: ACE3.BIN's main loop, through its title sequence into an STR movie.
- **First gap**: the MDEC (Stage 4): the movie's decoder waits on it and libpress prints "MDEC_in_sync timeout:"
  (18 times by field 3,600); the movie's frames stay empty. After it: no pad (SIO0, Stage 3: AC3's reference route
  needs Start presses), no drawing (Stage 3), XA audio (Stage 4). Also seen: the loader's first libcd command
  times out once ("CD timeout: CD_cw:(CdlNop) Sync=NoIntr, Ready=NoIntr") and its retry works [guess: the first
  response's timing or the IRQ path before its CD handler is in; to look at in Stage 3/4].

### Tiers (CLAUDE-RULES "Tiered checks")

Per change: `check` + `hw-check` (seconds) and `gte-check` when gte.c changes, `ac3-boot AC3_FRAMES=1800` (about
3 minutes with the build) when the runtime changes. Before a release or the AC3 move: all of them plus `check-ac3`
and `ps1tests`.

### Next (Stage 3)

Software GPU (gpu_sw.c) on gpu.c's parser, display and frame/VRAM dumps, SIO0 pads (runtime/pads.c merging) and
memory cards; then MDEC/SPU/XA in Stage 4, which is where AC3's boot currently stops. (Done: below.)

## Stage 3 (2026-11-24): the software GPU, the picture, pads and memory cards

### What was built [verified: T7 runs work/t7/20261124-220323-257, -221835-682, -221943-582]

About 2,200 lines, all our own code: **gpu.c** (rewritten around Stage 2's parser: the E1-E6 drawing state and
GPUSTAT rules, GP1(09) "allow texture disable", the display ranges, polylines walked vertex by vertex, drawing
handed to gpu_sw.c), **gpu.h**, **gpu_sw.c** (the software reference renderer), **video.c** (the picture from VRAM,
SDL3 window + Vulkan presenter as the PS2 layer's video.c, PNG dumps of frames and VRAM, keyboard, pad script,
runtime/pads.c for controllers), **sio.c** (SIO0: DualShock + memory card protocol), **card.c** (card images, the
BIOS file level); bios.c's card calls and bu00:/bu10: files; main.c options (--headless, --dump, --dump-every,
--dump-vram, --cards); tests: hw_test.c's Stage 3 checks, the SDK's libgpu.c/psxgpu.h/soft float, gpu_tests.sh +
vramcmp.py, ac3_route.sh. ps1.mk links SDL3 (third_party/sdl3) and Vulkan like the PS2 layer.

### Decisions made while building

- **The rasteriser** (gpu_sw.c, written from psx-spx): triangles sorted by y, culled at |dx| >= 1024 / dy >= 512,
  edges in 32.32 fixed point starting at x + 1 - 2^-21 (the top-left rule: spans [left, right), lines [top,
  bottom)); colours and UVs are planes from per-triangle d/dx, d/dy (12 + 12 fraction bits) started at the
  leftmost vertex + 1/2, read at each pixel's integer position. A quad is triangles 0-1-2 and 1-2-3. Lines step
  max(|dx|, |dy|) + 1 points in 32.32 with colours in .12. Dithering (the 4x4 table) on shaded or modulated
  polygons and on all lines while E1 bit 9 is set (flat lines too: ps1-tests' gpu/lines); never on rectangles.
  Rectangle texture flip: x runs back from u0 + 1, y from v0 (ps1-tests' texture-flip console picture, not
  psx-spx's text). Modulation (texel x colour) >> 7 per channel, clamped; texel 0 transparent; semi-transparency
  only where a texel's bit 15 is set. Not modelled: the texture/CLUT caches, interlaced line skipping when not
  drawing to the display area, the texture-disable bit's effect on drawing.
- **The picture**: width from GP1(06)'s range ((x2 - x1) / dot divider + 2, rounded down to 4), height from
  GP1(07)'s (doubled in 480-line interlace), read from VRAM at GP1(05) (15-bit as c << 3 | c >> 2; 24-bit as bytes).
  Headless runs build it only on dump fields. The window lives on the guest thread [guess: fine on X11/Wayland].
- **Controllers** go through runtime/pads.c (every controller merged onto port 1, VPADS for tests) plus keyboard
  and a pad script; the SIO0 side is a DualShock that starts digital (ID 0x41) and follows the game's config
  commands (0x43/0x44/0x45/0x46/0x47/0x4C/0x4D) to analog (0x73), with rumble from the 0x4D mapping. Timing: a byte
  answers 8 bit times after it is sent (BAUD x the mode's factor a bit), /ACK about 400 cycles later with IRQ7.
- **Memory cards**: 128 KB raw images (card1.mcd, card2.mcd) in --cards DIR or ~/.local/share/<share_dir>/cards
  (none in a headless run without --cards: tests never touch a player's saves); slot 1's card is made formatted
  when missing. The SIO0 card protocol (R/W/S, FLAG 0x08 until the first write) for games that talk to the port,
  and for the BIOS level: _card_read/_card_write/_card_info/_card_load finish at once and deliver the HwCARD/SwCARD
  events (EvSpIOE, or EvSpTIMOUT with no card) inside the call; bu00:/bu10: open/create (mode 0x200, blocks in
  bits 16+), read/write (async mode 0x8000 also delivers the done events), firstfile/nextfile, erase, format work
  on the card's directory frames. Not done: rename, the BIOS pad driver (InitPad/StartPad buffers stay 0xff: AC3
  uses libpad on SIO0 directly).

### Checks

**Unit checks** (hw-check, 79 checks, 0 failed) [verified: run -221943-582]: Stage 2's 42 plus 37 worked out from
psx-spx: triangle coverage (10 pixels for (0,0)(4,0)(0,4)), a quad's 16 pixels, the four blend modes (12/24/8/18),
mask check and set, 4-bit and 8-bit CLUT texels, texel 0 transparent, modulation by 0x80/0x40/0xff, the texture
window, x flip, dithering (15/16 at the first two pixels of a 0x80 triangle), a gouraud plane, drawing offset and
area, a 4-point line and a 9-pixel polyline, the fill's 16-pixel alignment, the E1/GP1(09) rules, the 320x240
display; SIO0: digital poll (0x41 0x5A, buttons active low, 4 acknowledged bytes), config mode, 0x45, analog
switch, 0x4D mapping, analog poll (0x73, sticks, 8 acks) driving the motors, port 2 silent; the card's ID, a
sector written and read back with its checksum and 'G', the FLAG cleared; a two-block file across the block
boundary, found by pattern, erased.

**ps1-tests' GPU programs** (gpu-tests; 12 of the 17: built with tests/sdk, which gained a libgpu subset, rand and
soft float; their common/gpu.cpp and dma.cpp compiled from work/ref) [verified: run -221943-582]:
- pixel-exact against the console's vram.png over all VRAM: **quad, triangle (gouraud + dithering),
  texture-overflow, texture-flip, uv-interpolation**;
- **transparency**: pixel-exact on the test's 320x240 screen; the rest of VRAM differs because the console's VRAM
  held white from earlier programs and ours starts black;
- against psx.log: **mask-bit** and **gp0-e1** identical;
- **clipping** and **rectangles**: the differences are the colours and sizes the programs take from rand(): 11,520
  differing pixels in clipping is exactly its six 80x24 blocks (their places and clipping match), rectangles' 12,283
  are its random sizes/colours/UVs; our rand is an LCG guessed for psn00bsdk's, evidently not its own;
- **lines**: 64 pixels differ, all on the two shaded 4-point polylines, whose fourth colour the program never sets
  (stack garbage on the console, 0 here); every other line, flat lines with dithering included, matches;
- **clut-cache**: 921 pixels differ, all in the cases that test the CLUT cache (stale CLUT entries after a CLUT
  upload), which we don't model.
Not run: vram-to-vram-overlap (needs psn00bsdk's font), gpustat (DMA/timing), bandwidth, benchmark,
animated-triangle, version-detect (need psn00bsdk's libraries or a pad).

**AC3 on the reference route** (ac3-route: headless, a virtual pad from field 1, Start held 6 fields every 120
from field 300, 3,600 fields, frames every 60 fields) [verified: run -221943-582, frames in
work/t7/20261124-221943-582/work/ps1/check/ac3boot/frames/]: the loader's screens, then ACE3.BIN: "PRODUCED BY
namco" (field_001080-001320), the AC3 title (field_001740), "Select a menu: New Account / Download / re-Open"
(001800-001920), the account-name keyboard with "Nemo" (001980), the name confirmation YES/NO (002040-002100),
the difficulty menu (002160-002220), "Check the settings?" (002280), sound settings (002400), TV brightness
(002520), screen position (002640), "Do you want to save your account?", the memory card slot choice
(002880-002940), the account slot list and "Save successful" (003000-003240: a 2-block file BISLPSP02020AC3ES
created and written on card 1 through the BIOS's bu00: calls), the story's first screen (003360-003420), then
black from field 003480: an STR movie waiting on the MDEC (libpress: "MDEC_in_sync timeout:"). The pad: 2,164 polls
by field 3,600, the game switched it to analog (ID 0x73). Pictures every 60 fields drew as the console's would
(menus, fonts, 24-bit/15-bit modes switching, 480-line interlace for the menus).

**Stage 2's checks, re-run** [verified: run -221943-582]: instruction check 1,324 cases x 64 states, 0 failed;
ps1tests (gte/test-all 1,150 / 1,150; otc-test interpreted and translated) as in Stage 2.

### Tiers

Per change: `hw-check` (seconds); `gpu-tests` (about a minute) when gpu.c/gpu_sw.c change; `ac3-route` (about 3
minutes with the build, 3,600 fields) when the runtime changes. Before a release or the AC3 move: all of them plus
Stage 2's list.

### First remaining gap

The MDEC (Stage 4): AC3's first STR movie, right after the account is saved, stays black.

## Stage 4 (2026-11-24): MDEC, the SPU on spu2.c's voices, XA audio, sound out

### What was built [verified: T7 runs work/t7/20261124-222208-489 and -222340-147]

About 850 lines: **mdec.c** (port of RecompOne's Mdec.cs, MIT: commands, run-length decode, quantisation, IDCT,
YUV->RGB 15/24-bit and mono, status; header and NOTICE entry), **spu.c** (rewritten: the PS1 register map and
mixing around runtime/spu2.c's voice core), **xa.c** (XA-ADPCM decoding and resampling), **ps1_io.h** (the CPU-free
part of the runtime interface, for spu.c), cdrom.c (XA sectors to xa.c, the CD volume matrix, mute), dma.c (DMA0/1
to the MDEC; DMA1 waits for the decoder), main.c (--wav, SPU/MDEC/XA stats); tests: av_test.c (av-check),
wavlevels.py, ac3_route.sh writing and measuring the sound.

### Decisions made while building

- **spu2.c is used unchanged.** spu.c `#include`s runtime/spu2.c (its static voice, envelope, ADPCM, noise and
  reverb functions become spu.c's) with stand-ins for the five IOP-core functions it calls, so the PS2 side is not
  touched at all. The PS1 map goes onto core 0: voice registers (start/repeat addresses x 4: 8-byte units to
  16-bit words), KON/KOFF via spu2.c's key(), SPUCNT straight into ATTR (same bit layout: enable, mute, noise
  clock, reverb, IRQ, DMA mode, CD on/reverb), the 32 reverb registers into the 22 addresses and 10 volumes
  spu2.c's run_reverb reads (same order: psx-spx's dAPF1..mRAPF2, vIIR..vRIN), mBASE as the reverb start with the
  end at 512 KB. Mixing is spu.c's own (one core, no PS2 rings): voices dry to both sides, EON voices (and CD audio
  when SPUCNT bit 2) into the reverb, the reverb at its output volume, the main volume, mute; capture buffers
  (CD L/R, voices 1 and 3) written at 0x000/0x400/0x800/0xC00 with IRQA checks. 32 samples every 32 x 768 cycles
  (44.1 kHz) on EV_SPU. Not done: pitch modulation (counted), the voice core's RAM is 1 M words (a voice running
  past 512 KB plays silence instead of wrapping), the zigzag XA resampler (linear instead).
- **XA**: real-time audio sectors that pass the Setfilter file/channel (mode bit 3) are decoded at once (4/8-bit,
  mono/stereo, 37.8/18.9 kHz), resampled linearly to 44.1 kHz, put through the ATV matrix and queued for the SPU's
  CD input (a 16,384-frame ring; the CD delivers sectors at 2x so the queue stays near its fill level: 0 dropped
  in AC3's run). CD-DA Play makes no sound (single-file images).
- **MDEC timing**: a decode finishes when its last parameter word arrives; DMA1 waits until the output holds the
  whole block count it asks for (dma_kick from the decoder), since our DMA runs to the end at once.
- **Sound out**: SDL3 audio stream at 44.1 kHz with a window (at most 0.2 s queued); `--wav FILE` (or
  <PREFIX>_SPU_WAV) writes a WAV, headless too.

### Checks

**av-check** (13 checks, 0 failed) [verified: run -222208-489], expected values worked out by hand from psx-spx's
formulas: MDEC 8-bit mono DC block (DC 256 -> IDCT 90 then 32 -> 0xa0 everywhere), status after reading, a 15-bit
grey macroblock by DMA with DMA1 started before the data (waits, then 128 words 0x4210); XA mono 37.8 kHz 4-bit
(4096 then the filter-1 step to 3840; 4,704 samples at 44.1 kHz, the second 3876 by interpolation), XA stereo
(left/right units, shift); SPU: a looping ADPCM block on voice 0 through the PS1 registers peaks at 4093 (4096 x
envelope x volume x main volume), ENDX bit 0, the envelope at the top, SPUSTAT's mode bits, key off releases to 0,
IRQ9 from the capture buffer at IRQA 0 and its clear, CD audio at half CD volume -> about 3999.
ps1-tests has no SPU or MDEC program (its common/mdec has tables only): none to run.

**AC3 on the reference route, 12,000 fields (200 s)** [verified: run -222208-489, frames in
work/t7/20261124-222208-489/work/ps1/check/ac3boot/frames/]:
- the opening STR movie plays after the account is saved (field_003480-003600: the dark night scene), then the
  briefing (DATA SWALLOW screens) with its STR video windows: clouds (field_004080), the NVS newscaster
  (field_004380), Rena Hirose (field_004500), with their text; then "CONNECTED" (field_005760), the aircraft
  screen (EF2000E), the radio lines over the first flight frames (field_006240) and **"ENGAGE": mission 1 in
  flight** (field_006720, mission clock 00:01), flying to field 12,000 (clock 00:45, targets on the radar);
- MDEC: 63 decode commands, 38,088 blocks, 1,108,224 words out through DMA1, nothing left waiting; libpress's
  "MDEC_in_sync timeout:" is gone;
- XA: 1,425 audio sectors decoded (37.8 kHz music, 18.9 kHz briefing voices), 3,957,794 frames into the SPU's CD
  input, 0 dropped; SPU: 182 key-ons, 2.17 MB uploaded, reverb on in the menus (SPUCNT 0xc081);
- the WAV (route.wav, 200.2 s): **peak 31,401, RMS 2,274.9**; RMS per 10 s: 0 (0-10 s, the loader's silence),
  then 3285, 1525, 2844, 4187, 2905, 1859, 1787, 2298, 2302, 2383, 2095, 1919, 1825, 2179, 2095, 1843, 1739, 1842,
  1739: sound throughout menus, movie, briefing and flight.

**The final tree, all checks** [verified: run -222340-147]: instruction check 1,324 x 64, 0 failed; hw-check 79/79;
av-check 13/13; ps1tests as Stage 2; gpu-tests as Stage 3; ac3-route 12,000 fields with the same counts, WAV
levels and 200 frames as above.

### Tiers

Per change: `av-check` (seconds) for spu.c/xa.c/mdec.c; `ac3-route AC3_ROUTE_FRAMES=12000` (about 4 minutes with
the build) reaches mission 1 and measures the sound. Before a release or the AC3 move: all checks of Stages 1-4.

### First remaining gap

Speed in flight: the mission clock advances 44 s over the 88 s (5,280 fields) between field 6,720 and 12,000, so
the game runs its flight at about 15 fps here where AC3's own build reaches 30 [guess: our guest-time charges for
translated code (1 cycle an instruction + 4 a load, Stage 2) make a flight frame overrun its 1/30 s; to measure
with a swap count against AC3's 19,998 swaps in 36,000 fields]. After it: the Vulkan renderer (Stage 5).
(Measured in Stage 5: the guess was wrong; the route's Start presses pause the game in flight. See "Stage 5".)

## Stage 5 (2026-11-24): flight speed, the Vulkan renderer, precision, the widescreen hooks

### Flight speed: not a runtime fault; the route pauses the game [verified]

The "half speed" of Stage 4 (mission clock 44 s over 88 s of fields) is the reference route itself: it holds Start
6 fields every 120, which in the menus advances them and in flight opens and closes AC3's PAUSE menu, so the game
is paused for half of every 240 fields [verified: frame field_009000 of run 20261124-222340-147 shows "PAUSE /
EXIT / AUTO VIEW / HUD / RESTART MISSION / LEAVE MISSION"]. Evidence, all on the NVIDIA build PC:
- **Swaps** (GP1(05) display-start writes, now counted in the gpu stats line): the same route for 36,000 fields
  gives **19,725 swaps** against AC3's own build's 19,998 (run 20261124-223313-999; 1.4% fewer, from the menus and
  loading; their run's exact input timing isn't ours). In flight exactly **150 swaps every 300 fields (30 fps)**,
  paused or not (fields 6,600-12,600).
- **Mission clock, flying unpaused** (the route with no Start press after field 6,700: `AC3_START_END=6700`):
  00:09 at field 7,200 and 01:39 at field 12,600, **90 s of clock in 5,400 fields = 90 s**: real time.
- **Guest time per field in flight** (ac3-prof, the -DPS1_PROF build, fields 9,000-9,600 flying unpaused, run
  20261124-223627-149): one display start every 2 fields; VSync called with mode 2 once a frame (Psy-Q's VSync at
  0x800a2098, entered as the AC3 owner's symbol list names it [verified: the mark fires]); every field 566,2xx
  cycles = 263 x 2,152.86 (the field clock exact), of which the interpreter 4, BIOS calls 40, idle jumps 0: all
  the rest is translated loops. The biggest single site is VSync's wait loop (f_800a2210, L800a2238): **34% of
  flight's guest time is spent waiting for the next vblank**, so a frame's work takes about 1.3 fields of the 2 it
  has. The guest cycle charges (Stage 2's 1 + 4 per load in loops, straight-line code free) neither overrun a
  frame nor break the Stage 2 timeout fix ("VSync: timeout" not printed). Nothing was changed in the timing.
- The AC3 owner's lead (sal063's VSync HLE waits until n fields since the previous return; a CD "debt" adds
  fields): our VSync is AC3's own translated Psy-Q code reading the VBLANK count its IRQ handler keeps, and it
  waits as the console does (one VSync(2) a frame, 1 swap per 2 fields); no CD wait shows in the profile.
Tools added for this: `prof.c` + `-DPS1_PROF` (each loop site counts its cycles; per-field rows of cycles by kind,
display starts and marked calls), `ac3-prof` (marks from tests/ac3prof/patches.py: VSync, PutDispEnv, PutDrawEnv,
DrawOTag, DrawSync), `AC3_START_END` for the routes. The normal build pays nothing for them.

### The Vulkan renderer (gpu_vk.c, vk_ps1.h, shaders/; video.c's Vulkan context)

About 900 lines of new C (gpu_vk.c, vk_ps1.h; changes to video.c, gpu.c, main.c besides) and 210 of GLSL, our
own, in the PSP GE renderer's style (Vulkan 1.3 dynamic rendering, synchronization2, push descriptors, per-frame vertex/upload streams, batched draws, saved pipeline cache). Switched
by `--renderer sw|vk|both` (or <PREFIX>_RENDERER, or gpu_renderer set in a game's game_init from its menu); the
software renderer stays the default and the reference until the maintainer has played the Vulkan one.

- **VRAM on the GPU in the console's layout**: one A1R5G5B5_UNORM image of 1024 x 512 halfwords x the render scale,
  with the channels swapped in the shaders so each texel's 16 bits are the console's halfword (a mandatory blendable
  format: blending runs at the console's 5 bits). Everything that writes VRAM happens there: primitives, fills
  (clears), CPU->VRAM uploads (a write pass reading the halfwords from a texel buffer, keeping the mask rules) and
  VRAM->VRAM copies (the same pass reading VRAM). So render-to-texture, CLUTs written by the game, copies and
  24-bit MDEC pictures all live where the console has them. Bit 15 is alpha, and a D16 depth image keeps it too:
  the mask check is a depth-bounds test (0..0.5), every write sets the depth to its bit 15.
- **Textures** are read in the shader from a second image, the read copy (a draw can't sample its own target): VRAM
  is tracked in 16x16 blocks; a primitive whose texture page area (its UV box through the texture window) or CLUT
  touches a block drawn since the last copy first copies the drawn blocks across. 4/8-bit texels go through the CLUT
  in the shader from the raw halfwords; texel 0 is transparent.
- **Rasterisation as gpu_sw.c's**: positions get half a console pixel (half / scale above 1), so Vulkan's top-left
  rule at pixel centres covers the pixels gpu_sw.c's spans [left, right) on lines [top, bottom) do. At scale 1
  without the precision option each triangle carries gpu_sw.c's own fixed-point planes (start, d/dx, d/dy for r, g,
  b, u, v, computed on the CPU by the same code) and the shader evaluates its exact sums per pixel; otherwise they
  are interpolated (affine, or perspective-correct with the precision option). Rectangles carry exact corner UVs
  (flips included); lines are drawn pixel by pixel with gpu_sw.c's stepping; dithering at the console pixel;
  modulation in integers as gpu_sw.c.
- **Semi-transparency by dual-source blending**, exact at 5 bits: the shader writes what is added and the factor on
  what is there: opaque F + 0B; B+F; B+F/4 as (F >> 2) + B; (B+F)/2 as (F >> 1) + B x (1/2 +- 1/128) by F's lost
  bit (F even 15/31, odd 16/31), so no sum is a tie and round-to-nearest gives the console's truncated value; B-F
  in a reverse-subtract pipeline (a textured B-F primitive's opaque texels in a pass of their own). A probe at start
  draws all 4 x 1,024 F x B pairs and checks them; where B/2+F/2 still comes out wrong (NVIDIA's blend unit), that
  mode is computed in the shader from the read copy instead (see Checks).
- **Batching**: one draw call per run of primitives with the same pipeline (4: add/subtract x mask check) and drawing
  area (scissor); breaks for a texture hazard or a VRAM write. AC3's 12,600-field route: 11.0 M primitives (18.2 M
  triangles) in 289,839 draw calls (23 a field), 161,779 VRAM writes, 70,547 read-copy updates.
- **Read-backs**: VRAM->CPU transfers read the area back first (the whole VRAM through a buffer; a nearest blit to
  native size above scale 1). The picture is a display pass (15-bit at the render scale, 24-bit from the native
  halfwords) into an RGBA image that video.c presents (or reads back for --dump).
- **Pipelines**: all 7 made at start from a VkPipelineCache saved in ~/.local/share/<share_dir>/cache/ps1_pipelines.bin
  (written at exit): 7 pipelines in 0.3 ms (RADV) / 0.8 ms (NVIDIA) from a warm cache [verified: the AMD laptop runs
  20261124-230843-370, 20261125-004752-986]; with 7 pipelines made before the first frame there is no first-run
  stutter to record. No game shader code exists (the shaders are ours; SPIR-V is built, never committed).
- **Render scale** (`--vk-scale N`, 1-8): AC3 at 3x draws and reads correctly (frame field_009000 of run
  20261124-235121-167: HUD, text and the city at 960x720).
- **Headless**: video.c makes a Vulkan device without a window for the Vulkan renderer (checks, dumps, compares).

### Precision (sub-pixel) option: ours, off = the original

`--precision 0|1|2` (Vulkan renderer only; `both` forces 0). gte.c keeps, for each RTPS/RTPT result, the screen
position before rounding (the MAC0 sums / 65536) and SZ3, keyed by the SXY word itself in an 8,192-entry table
(entries older than 65,536 GTE commands don't count); when a polygon vertex word arrives, gpu_vk.c looks it up and
uses the float position (1) and the depth for perspective-correct UVs (2). A word the game changed has no entry
and keeps its integer position. hw-check covers it (x 210.5 kept for a vertex stored as 210). Checked visually on
AC3 at 3x with precision 2 (run above); no frame compare (it is meant to differ).

### Widescreen hooks (gte.c, game.h)

`ps1_gte_xscale` (16.16; 0x10000 = off) multiplies RTPS/RTPT's H/SZ x IR1 before OFX; `ps1_gte_project_hook(c,
&sx, &sy)` may change each projection's screen sums. AC3 (Stage 6, its own code) sets the X scale in flight only
and patches its one frustum caller (ra 0x8005F950) in its config, as its owner's notes describe. hw-check: RTPS of
(100, 50, 1000) with H 500 gives x 210 normally, 197 at 3/4 (160 + 37.5), and the hook's +5/-3 lands at 215, 142.

### Checks

**Final runs** [verified: the AMD laptop, the final code: run 20261125-005320-597 on its NVIDIA RTX 5070 with the validation
layer, run 20261125-005548-920 on its RDNA 3.5 laptop GPU (RADV); the NVIDIA build PC was busy at the end, so the NVIDIA run
is the AMD laptop's]:
- **Validation layer: no messages** (gpu-tests-vk and the whole AC3 route). The first T7 run had three (the depth
  image lacked TRANSFER_DST for its first clear; fixed).
- **Blend probe at start**: AMD 0 wrong of 4 x 1,024 F x B pairs; NVIDIA 153 wrong in B/2+F/2 (e.g. F 1, B 1 gives 0,
  not 1: its 5-bit blend rounding defeats the factor trick, which RADV gets right), so on NVIDIA that mode is drawn
  in the shader from the read copy (F_DSTREAD: the area is copied across first when drawn since) and the probe
  then finds 0 wrong. Cost on AC3's route: 319,522 draw calls and 101,365 read-copy updates against AMD's 289,843
  and 70,547.
- **ps1-tests' GPU programs through Vulkan** (gpu-tests-vk: the 12 programs with `--renderer vk`, VRAM read back
  from the GPU, and with `--renderer both`), on both GPUs: **identical to the software renderer in 11 of 12**,
  every pixel of VRAM: quad, triangle, transparency, rectangles, texture-overflow, texture-flip, uv-interpolation,
  lines, clipping, mask-bit, gp0-e1. So against the console the Vulkan renderer scores as Stage 3's software one
  (quad, triangle, texture-overflow, texture-flip, uv-interpolation pixel-exact; mask-bit and gp0-e1 = psx.log;
  the known rand()/stack-garbage differences in clipping, rectangles, lines). The 12th, clut-cache: the Vulkan VRAM
  differs from the console in 768 pixels (the CLUT-cache cases, neither renderer has the cache) where the software
  one differs in 921; the other 153 are rows 52-68 (the reversed and random texture cases), where the Vulkan
  renderer matches the console and gpu_sw.c doesn't [verified: vramcmp; why gpu_sw.c differs there is open].
  Getting there: float UVs had uv-interpolation 339 pixels off (fixed by the exact planes); fractional blend sources
  had transparency/rectangles/lines 1 LSB off on NVIDIA (fixed by whole sources, then the probe).
- **AC3, both renderers in one run** (`ac3-route AC3_ROUTE_ARGS="--renderer both"`, 12,600 fields, flight unpaused,
  picture and all of VRAM compared every 300 fields: 42 fields through the loader, menus, the account save, the
  STR movie, the briefing and mission 1 in flight): **42 of 42 identical, and the final VRAM identical, on both
  GPUs**. (Before the probe the NVIDIA run had 20 of 42 identical, the rest up to 755 pixels of the radar 1 LSB low
  in green: B/2+F/2; run 20261125-004711-272.)
- **Render scale 3 with precision 2** on AMD: AC3 to field 9,000 draws and reads correctly at 960x720 (run
  20261124-235121-167, frames; looked at: HUD text crisp, no edge seams once the half-pixel shift became 1/(2 x
  scale)). Not compared (meant to differ).
- hw-check 84 of 84 (79 + the 5 GTE hook/precision checks).

### Tiers (Stage 5)

Per change to gpu_vk.c or the shaders: `gpu-tests-vk` (a few minutes; needs a Vulkan device) and, for anything
AC3 shows, `ac3-route AC3_ROUTE_FRAMES=12600 AC3_DUMP_EVERY=300 AC3_START_END=6700 AC3_ROUTE_ARGS="--renderer
both"` (about 6 minutes) on one GPU. Before a release or the AC3 move: both on NVIDIA with `--vk-validate` and on
AMD, plus Stages 1-4's list. `ac3-prof` for pacing questions.

### What's left before AC3 can move (Stage 6)

- AC3 out of tree (tests/games/ac3, built from the player's discs): config/patches.py with the Namco CD hooks for
  the two-disc merge (0x8002AE0C/0x8002B504/0x8002CB58; the route so far only needed disc 1), the widescreen X
  scale set in flight and its frustum caller (ra 0x8005F950) through the new hooks, its settings rows (renderer,
  scale, precision, widescreen) in its overlay menu, rumble mapping, --settings/--cards as its install uses.
- Overlays translated ahead of time (16 interpreter entry points on the route; 591 M interpreted instructions in
  12,600 fields, mostly the loader) and the cross-image entry pass.
- The proof against AC3's current build: same BIOS/CD request sequence, swaps per field (ours 19,725 vs their 19,998
  in 36,000 fields: to line up input timing with an AC3I-recording reader), VRAM snapshots, RAM checksums; then a
  route on the maintainer's settings and their first play of the Vulkan renderer before it becomes the default.
- Open from this stage: gpu_sw.c's rows 52-68 in clut-cache; XA "dropped" CD-audio frames (3,216 on the 12,600-field
  unpaused route, both renderers alike: the ring overflows in long flight music) to look at; the NVIDIA build PC 4070 rerun of
  the final shaders when the NVIDIA build PC is free.

## Stage 6 (2026-11-25): AC3 out of tree, overlays translated, the XA fix, the proof

### What was built [verified: the AMD laptop runs work/t7/20261125-0150* and -0155*, named below]

**tests/games/ac3** (README.md there: files, run, the move): Makefile on ps1.mk (ACE3.BIN cut from the player's disc 1
and checked by SHA-256; `make ovl` cuts the overlays), config/patches.py (two hooks), config/overlays.txt, game/ (about
700 lines: ac3.c, ac3_disc.c, ac3_input.c, ac3_menu.c, ac3_settings.c), tools/ovl.py, and the proof's scripts
(ac3i.py, run.sh, refrun.sh, cmp.py, check.sh). All our own code: the AC3 owner's DESIGN-linux.md and the game's
behaviour were read; nothing taken from sal063's tree. The owner's features, re-done:
- **Both discs as one drive** (ac3_disc.c, through the toolkit's new `ps1_cd_sector_hook`): disc 2's sectors after
  disc 1's (LBA 303,929 +; the MSF past 99 minutes is carried as BCD digits over 9 by the game and the drive alike),
  the stream index ACE.SPH merged when the game reads it (168 of 487 streams point at disc 2, disc number 3), sector
  headers from disc 2 rewritten to the merged address, and Namco's disc-status call 0x8002B504 answered from the
  scene's own disc table when the scene loader asks (its two call sites in the overlay, checked word by word)
  [verified: "168 of 487 streams" as the owner's build prints; the route's 51 CD requests equal theirs, below].
- **Widescreen in flight** (ac3.c): `ps1_gte_xscale` = (4/3) / the window's shape (4:3 to 16:9) while the scene's
  mode word ([gp + 748] + 44) is 2, ReadGeomScreen (0x800A70E8) called from the frustum setup (ra 0x8005F950)
  answers H scaled the same, and the picture is shown at the window's shape (the toolkit's new `ps1_display_aspect`)
  [verified: 4,468 fields of 9,000 widescreen; frames in flight differ in ~21,000 of 76,800 pixels from widescreen
  off; looked at: the ground reaches both edges at 16:9, nothing culled]. `ps1_gte_project_hook` wasn't needed. Not
  done: the AC3 port's renderer keeps the HUD unstretched; here the 2D HUD stretches with the picture (oval radar).
- **Settings** (ac3_settings.c): the owner's ac3_settings.ini format, unknown keys kept; ours renderer (sw default),
  scale, precision, widescreen (default on, as the port), rumble. --settings FILE (the install's), --cards DIR (the
  toolkit's, same raw 128 KB card1.mcd).
- **The menu** (ac3_menu.c, the toolkit's new `game_pad` / `game_picture` hooks; AC3's own menus are fixed art, the
  owner's decision): hold Select 0.75 s (or F1) opens/closes it, a shorter press reaches the game as a 100 ms Select,
  D-pad/left/right/A change rows, L1/R1 tabs, B closes, Start/Select do nothing; drawn over the picture on either
  renderer with the toolkit's DejaVu atlas, at the picture's pixel shape. **The Deck's Esc filter** (`game_key`): Esc
  waits 150 ms and is dropped beside a controller button, else closes the menu or ends the run [verified: check.sh
  menu: opens at field 644, Widescreen changed and saved, B closes at 900, a 10-field Select reaches the game at
  1010, an Esc beside Cross is ignored, a lone Esc ends the run at 1655, the settings file keeps an unknown key].
- **Rumble**: the toolkit already sends the DualShock motors to every controller; the setting switches it
  (`ps1_rumble`) and the stats count motor changes. Not exercised: the route's mission 1 never drives the motors.
- `--boot-exe` starts ACE3.BIN itself (the owner's build does; the console runs SLPS_020.20 first), `--play-input`
  reads AC3I recordings (written from the format, not their code).

**Toolkit additions** (generic): game.h hooks game_option, game_pad, game_key, game_picture_wanted/game_picture;
ps1_boot, ps1_cd_sector_hook, ps1_display_aspect/ps1_window_aspect, ps1_rumble, ps1_vk_scale, ps1_quit, cd_sectors;
main.c --cd-log (cdreq: lines), --capture-every N DIR (VRAM/RAM files + hashes); ovl.c and psxc.py's overlay mode;
ps1.mk OVL_DIR; CD register trace (<PREFIX>_CD_TRACE).

### Overlays translated ahead of time

psxc.py `--raw BASE --name NAME --entries FILE` translates an image as f_NAME_<address> with ovl.c holding its words
and a (function, first word, words) table; every call or jump to another function goes through guest_fn, and
ovl.c runs a function only while RAM holds exactly its words (binary search + compare), else the next image, else
the interpreter. The images: tools/ovl.py find matched the interpreter's entries and RAM dumps (ovl.c's
AC3_OVL_DUMP) against the disc's files; all three are **ACE.BPB records loaded unchanged** (0x11a95 bytes at
0x800cbfec, 0x24014 at 0x800cbfec, 0x22e34 at 0x800f0000; a third region 0x80100000+ turned out to be the third
record's tail). config/overlays.txt lists file, offset, size, address and 41 entry points (the route's 15
interpreter entries, then two more rounds: functions reached only through pointers). With the entries plus the
program's pointer/lui/gap passes: 286 + 415 + 316 functions; the cross-image pass added 191 addresses the overlays
call to ACE3.BIN's entries (1,951 functions).
Interpreter on the route (12,600 fields, --boot-exe), ACE3.BIN only / with the overlays [verified: runs -015508, -020112]:

| by field | 600 | 1,800 | 3,000 | 4,200 | 4,800 | 12,600 |
| --- | --- | --- | --- | --- | --- | --- |
| instructions | 10.4 M / 4.5 k | 44.8 M / 10.6 k | 75.8 M / 86.6 k | 166.4 M / 209 k | 188.3 M / 213 k | 188.3 M / 249 k |
| host seconds | 0.066 / 0.000 | 0.320 / 0.000 | 0.564 / 0.001 | 1.269 / 0.002 | 1.436 / 0.002 | 1.438 / 0.004 |

So per field: menus and briefing 37,000 -> 50 instructions a field (0.25 ms -> 0 of host time), flight 4 -> 4 (the
overlays barely run in flight); interpreter entry points 15 -> 0; 1,172,757 overlay calls ran translated, none found
its words changed. What still runs interpreted (249 k instructions) is code past a function's end (FELL_OFF). The
two builds' runs aren't field-identical (capture hashes differ from field 600): translated code charges guest time
only in loops (Stage 2), the interpreter every instruction, so interrupts land at other points; both make the same
CD requests and reach flight.

### The XA ring drops: fixed [verified]

The cause was the scheduler: every periodic event rescheduled itself from "now", and "now" is the safe point that ran
it (a loop's IRQ_CHECK, up to a loop's length late). The SPU's tick (24,576 cycles) lost proportionally more than
the CD's sector (225,792 cycles), so the SPU ran ~0.27% slow against the drive: 210.08 s of samples in 12,600
fields that last 210.64 s, and in long flight music the 16,384-frame ring overflowed. Now each event counts from
when it was due (hw.c sched_due): the field clock (also exact now: 263 x 2,152.86 cycles as a running sum), the SPU
tick and the CD sector. The Stage 5 route (loader, Start until field 6,700, 12,600 fields): old tree c52c69b **3,216
dropped**, 210.08 s of sound; this tree **0 dropped**, 210.64 s, the ring at most 9,408 of 16,384 full [run
-014726]. AC3's route the same (0 dropped, 9,408).

Found on the way: **the CD controller's interrupt enable started at 0**. The BIOS leaves it 1Fh; Psy-Q's CdInit
sends CdlNop without setting it, so the first command never raised its interrupt and libcd waited out its timeout
("CD timeout: CD_cw:(CdlNop)", the Stage 2 note): 963 fields at ACE3.BIN's start, 1 timeout in the loader. With 1Fh:
no timeout, the first read at field 16 (was 963) [verified: CD register trace, run -013238].

### The proof against AC3's own build (ac3-electrosphere 5318d73) [verified: runs 20261125-015508, -020112, -020424]

Reference: 5318d73's git archive (plus its glslc) built unchanged on the worker with its CMake (LWT variant, gcc,
Release; its recomp/main/ac3_funcs.h include served by the LWT folder: a link, no edit), its plain `ac3` (the
enhanced renderer's effects off by construction), `--boot --play-input` headless. Both sides: the same AC3I
recording (Start 6 fields every 120 from 300 to 4,500, none after; ac3i.py), fresh cards, 12,600 fields, captures
every 600 fields, sound to WAV; ours --boot-exe at the original settings.
- **CD requests: 51 of 51 identical in order** (every ReadN/ReadS start LBA and Setfilter, from the first index read
  to the flight music); our only extra reads are three of the ISO directory (LBA 16-22) that their HLE CdSearchFile
  answers without reading. BIOS requests can't be compared: their build answers libcd/libapi in C and makes none.
- **Swaps: theirs 8,298, ours 8,240** in 12,600 fields (0.7% fewer); 1 per 2 fields in flight on both.
- **Timing**: the drive's position at the captures shows where the two diverge. Theirs starts the title music stream (ReadS
  202750) ~120 fields sooner; in the menus our build runs ahead at times (field 600: ours on "Select a state", theirs still
  on "Is this name correct?"), so the fixed-field Start presses land on different screens, and both converge: from
  field 5,400 the music stream positions differ by a constant ~1,080 sectors = 7.2 s (ours later). Their libcd is C
  (CD reads finish on their own clock, VSync HLE with a CD "debt"); ours is the drive at 2x with seek times. Same
  game, other time base: both reach mission 1 and fly it to the end of the route.
- **VRAM** at each capture: textures, CLUTs and the font area equal; the differences are the two framebuffers (in
  flight ~41,000 of ~46,000 differing halfwords lie in the 320 x 480 display area; the rest are the off-screen
  render-to-texture areas), from the 7 s offset (other frames of the same flight: HUD layout, altitude, speed and
  radar identical in kind, positions differ) and the rasterisers. A pixel-level rasteriser comparison against their
  gpu_sw isn't possible without aligned frames; ours is pinned to the console by ps1-tests (Stage 3/5).
- **RAM**: 370-474 of 512 4 KB pages equal at every capture; ACE3.BIN's code and constant data (0x10000-0xb4000)
  equal throughout; differing pages: kernel RAM (our BIOS tables vs none), the game's variables/BSS, stacks, the heap
  where overlays and streams sit, all moved by the timing offset.
- **Sound**, RMS per 10 s, theirs/ours: 1122/1055 3168/3296 3494/4265 1786/2136 ... flight 3148/3460 3169/3455
  3234/3525 3273/3532 (ours ~8% louder in flight; their SPU output peak 20,187, ours 22,057). [guess: their SPU
  mixes the CD input at another level or with their Gaussian/zigzag resampler; not looked into.]
- **Renderers on AC3's route**: --renderer both, 21 of 21 capture fields' pictures and VRAM identical, final VRAM
  identical (AMD); the toolkit route (loader, Stage 5's) 42 of 42.

### Checks of the final tree [verified: commit 88fafb8 on the AMD laptop: RDNA 3.5 laptop GPU (RADV) run 20261125-020112-607,
NVIDIA RTX 5070 with the validation layer run 20261125-020424-119 (the NVIDIA build PC was marked busy: both the AMD laptop's)]

On both GPUs, every Stage 1-5 check and tests/games/ac3/check.sh build ref route wide menu vk:
- instruction check 1,324 x 64 and with ACE3.BIN's words 1,930 x 64, 0 failed; hw-check 84/84; av-check 13/13;
  gte-check 1,150/1,150 (Gte.cs's rules 1,108 as before); ps1tests as Stage 2; gpu-tests as Stage 3; gpu-tests-vk
  11 of 12 identical to the software renderer on both GPUs (clut-cache 153 pixels, Stage 5's known rows), NVIDIA's
  blend probe 153 wrong in B/2+F/2 then 0 with it in the shader, as Stage 5;
- the toolkit's own AC3 route (loader, Start until 6,700, --renderer both): 42 of 42 fields identical, final VRAM
  identical, **0 CD-audio frames dropped** (ring at most 9,408 of 16,384);
- AC3 out of tree: builds with 0 warnings in game/; the route: 0 interpreter entry points, 1,172,757 overlay calls
  translated, 0 dropped; the comparison exactly as above (51/51 CD requests, 8,298 vs 8,240 swaps, the same capture
  numbers on both GPUs: the software renderer and the game logic are deterministic); wide 4,468 fields; menu as
  above; --renderer both on AC3's route 21 of 21 fields and the final VRAM identical;
- **validation layer: no messages** (NVIDIA run, every Vulkan step).

### Tiers (Stage 6)

Per change to the PS1 runtime: hw-check, av-check, `tests/games/ac3/check.sh build route` (about 2 minutes on the AMD laptop:
both builds, the route, the comparison against the stored reference run). Before a release or AC3's move: all of
Stages 1-5's list plus check.sh's six steps on AMD and on NVIDIA with --vk-validate.

### Left open

The HUD in widescreen (stretched; the port's renderer redraws it), the enhanced renderer's world effects (port side,
after the move), the sound level difference, the rumble path not driven by the route, gpu_sw.c's clut-cache rows
52-68 (Stage 5), the NVIDIA build PC 4070 rerun when the NVIDIA build PC is free (both runs were the AMD laptop's).

## AC3 enhancements (2026-11-27): the AC3 port's renderer features, rebuilt on the toolkit

The maintainer's decision 2026-11-27 ("Rebuild effects first"): before AC3 moves onto the toolkit, its port's enhanced renderer
(sal063's renderer/hw, unlicensed: run and looked at, notes and settings names read, facts about the game's data
learned; no code or shaders taken) is rebuilt as our own code: toolkit hooks (ps1/runtime/ps1_vk_game.h) and AC3 game
code (tests/games/ac3/game/ac3_vk.c, ac3_fx.c, ac3_far.c, ac3_world.c, shaders/).

### What theirs draws (reference frames) [verified: T7 runs, kept in work/ac3/enhref-5318d73]

tests/games/ac3/enhref.sh builds ac3-electrosphere 5318d73 unchanged (refrun.sh's build) and runs its ac3_enhanced on
the measure route (ac3i.py: Start every 120 fields from 300 to 4,500, then none) in a virtual KWin window (1280 x 720,
render scale 2, frame limit off), screenshots every 300 fields from 5,100 to 8,700, one run per settings variant: off
(world_fx 0, widescreen 1), base (world_fx alone), each feature alone (world_fx + it), all (their defaults), and all but
each (their --no-* options). Their features lean on each other (far terrain shows only with atmosphere; alone most
change nothing), so "all but one" defines each best. Pixels whose luma moves >= 3 / >= 16 against all-on, over the 13
frames (the route flies mission 1 over the city and the bay):

| feature (ini key) | all vs without | what it adds | game data it needs | active |
| --- | --- | --- | --- | --- |
| world_fx | 53-63% / 31-35% | the group switch: none of the rows below without it; alone ~0% | | flight |
| atmosphere | 44-46% / 19-24% | the game's depth cue off (GTE IR0 = 0 in flight), so everything the game draws shows at full colour to its draw distance, and its own haze by distance and sky towards the horizon | camera, the sky colour the game clears with, depth | flight, map loaded |
| far_terrain | 19-23% / 16-17% | the map's tiles past the game's draw distance, to the horizon, under the haze (only with atmosphere) | tile grid and tile meshes, camera | flight |
| clouds | 16-25% / 6-12% | volumetric cumulus above and around the horizon, grey undersides, lit tops | camera, sun | flight, not under a roof |
| ocean | 4-16% / 3-8% | the sea's polygons as moving water: lighter, reflections of the city and sky | sea texture and level (from the tiles), camera, sun | flight |
| gi | 4-17% / 0% | soft light on the ground (sun and sky), no strong change | terrain, camera, sun | flight |
| forest | 0-8% / 0-2% | detail on wooded hills (only fields 5,100-6,000 show any) | tiles classed as forest | flight |
| sun | 0% / 0% | the sun's disc and glare: never in view on this route | sun direction and colour | flight |
| perspective, pgxp | 7-13%, 24-26% / 0-1%, 5-12% | perspective-correct textures, sub-pixel vertices | GTE | always |
| widescreen HUD | | the radar round, the HUD across the full width, its 2D text and markers stretched | | flight |

### Toolkit hooks (v0.6.1 candidate): ps1/runtime/ps1_vk_game.h, as PSP's vk_game.h

All in gpu_vk.c (Vulkan renderer), each default (weak.c) a no-op, so a game without them draws exactly as v0.6.0
[verified: T7 RTX 4070 run 20261127-140907-845, with the validation layer, on the final tree].
- `game_vk_draw(Ps1Draw *)`: every polygon, rectangle and line before it reaches VRAM, with float vertices, per vertex
  whether it is a GTE projection (`gte`), its SZ and its exact screen position (`sx, sy`: the precision option's table,
  kept while `ps1_gte_track` is set, as for precision), texture page and CLUT. Returns KEEP, SKIP, or LATE; may move
  the vertices (exact planes are then dropped for that primitive). This is the 2D/3D classification: AC3's in flight
  are 3D (every vertex the GTE's), partly 3D (the game split or clipped a projected polygon: 271,270 of 2.2 M on the
  route) or 2D (no GTE vertex: the sky's bands and, after the frame's first 3D primitive, the HUD).
- The late layer (`PS1_DRAW_LATE`): primitives kept per buffer (the shown display area holding their drawing area's
  corner) and drawn into the picture after the game's passes, each field that buffer is shown, with ps1.frag's own
  rules (a specialization constant writes RGBA order into the RGBA8 picture; the B/2+F/2-in-shader path is off there).
  AC3's HUD goes there while its world effects are on, so haze, clouds and bloom never touch it.
- `game_vk_composite(Ps1VkFrame *)` when `game_vk_composite_wanted()`: after the display pass, before the late layer
  and before the picture is shown or dumped: the frame's command buffer, the picture (RGBA8, COLOR_ATTACHMENT), VRAM
  (shader-read), VRAM's depth (mask bit), nearest/linear samplers, the display area, the render scale, the frame slot.
- `game_vk_init()` / `game_vk_close()`, `pvk_*`: pipeline cache (saved with the toolkit's), shader modules, images,
  buffers, barriers, push descriptors, `pvk_pipeline()` (full-picture or vertex passes; optional depth, second target,
  per-instance binding). ps1.mk compiles game/shaders/*.vert/.frag/.comp into <build>/inc/NAME_STAGE.h (game .glsl
  includes; the toolkit's shaders folder on the include path); never committed compiled.
- `ps1_gte_no_depthcue` (gte.c): RTPS/RTPT leave IR0 0 (AC3's atmosphere turns the game's own fog off).
- Not kept: a scene depth written beside the mask bit in VRAM's D16 (tried first: semi-transparent primitives, e.g.
  AC3's band of cloud sprites at the horizon, overwrote the depth of what they cover, and D16 left ~600 units of depth
  resolution at the game's draw distance). AC3 draws its kept opaque polygons again into its own D32 depth instead.
- Checks (step 2): AC3 out of tree with every enhancement off (`check.sh build vk`): software vs Vulkan **21 of 21
  capture fields identical, final VRAM identical, validation layer 0 messages**, as v0.6.0; hw-check 84/84, gte-check
  1,150/1,150, av-check 13/13; check.sh menu as before (three tabs now). The AMD run is still to do (the AMD laptop offline).

### AC3's world effects (step 3): tests/games/ac3/game, our own design [verified: T7 runs named below]

Settings rows (the Effects tab of AC3's menu, the AC3 port's ini keys, each 0 = the original; all default 0 until
timed on the RDNA 3.5 laptop GPU): world_fx (the group; alone it is the post pass), far_terrain, atmosphere, sun, clouds, ocean,
forest, gi. Vulkan renderer, in flight only (the snapshot below needs the flight's world struct). The HUD goes to the
late layer while they're on; the radar and gauges, which draw in small areas of their own and sample a map the game
renders off screen during the frame, stay in VRAM and are kept clear of the effects (the gauges' areas whole, the
radar's disc only: its area is square, the disc narrowed by the widescreen factor, so clouds pass its corners).

What the effects read (ac3_world.c, ac3_fx.c), each [verified] in our runs (AC3_WORLDLOG, AC3_PRIMLOG, AC3_FX_DEBUG):
world = [gp + 736]; rotation 9 s16 at +76 (4.12, world to camera); view = [world + 40], camera 3 s32 at view + 4
(20.12); sun 3 s16 at +108, colour s16 at +140/146/152; tile grid [world + 584], tile table [world + 588]. The GTE's
depth unit is the world unit (flat sea polygons rebuilt from SZ and screen position land at y -1,024 within a few
units at 26,000-29,000 away; land at -1,126; the camera at -6,500; up is -y). The world's projections run with
OFX/OFY 0 and the drawing offset (160, 120 + buffer) as the screen centre; the GTE's own registers can't be read at
draw time (the GPU runs the frame's list after the game has moved on to its HUD, OFX 160 by then). Buffers (0, 0)
and (0, 256). A snapshot of all this is taken at each frame's first 3D primitive, per buffer, and used when that
buffer is shown.

Per frame, at the field's end (ac3_fx.c): the picture copied; the frame's opaque 3D polygons (kept from
game_vk_draw: exact positions and SZ; a split polygon's own vertices take its GTE vertices' mean SZ) drawn again into
a D32 depth (32 / SZ) and a material image (sea or not); far terrain into the copy and that depth; the world pass
(shaders/ac3_world.frag) from the copy into the picture; then the post pass. Each feature against the AC3 port's
(side-by-sides, ours left at field F + 420, theirs right at F: our build runs 7 s behind on this route, Stage 6; in
work/ac3/sbs/, T7 run 20261127-1404, render scale 2, 16:9):

| feature | ours | theirs | side-by-side | GPU (4070, 640x480) |
| --- | --- | --- | --- | --- |
| HUD (widescreen) | nothing to do: the game builds its radar and gauges with the GTE and moves them into place, so the GTE's X scale already keeps them round with the layout across the width | the same | off_6600 | 0 |
| world_fx alone | bloom (bright parts at half size, two blurs) and a gentle contrast curve | barely visible alone | base_6600 | 0.10 ms (all passes, copies) |
| atmosphere | depth cue off (ps1_gte_no_depthcue), haze by distance towards the game's horizon colour (its lowest sky band), lit towards the sun; the sky darkened towards the zenith | the same idea; theirs is a little brighter and more contrasty | atmosphere_6600 | +0.00 |
| far terrain | the game's own tile meshes (layout in ac3_far.c) for every cell from 14,000 out to 40 cells, one instance per cell, textured from VRAM as the console reads it, a hair behind the game's ground; the game's own ground past SZ 19,000 replaced where a cell has polygons | the same result: the city to the horizon | far_7200, all_6600 | +0.05 ms |
| clouds | their own pass at half the picture's size (ac3_cloud.frag, upsampled in the world pass), 28 steps to the scene depth: the AC3 port's layer (7,500 to 13,500 above the sea: 8,500-14,500 up on mission 1) and wind ((30, 12) world units a second), both read from its settings as facts; a broad coverage field bent by a second noise, lumps from a middle one, a narrow edge (distinct clouds with sky between); a flat base and a rounded crown that rises with the cover; frayed into wisps by a finer warped noise; lit from above (bright crowns and thin edges, darker dense cores and bases) and towards the sun; thinning out from 45,000 to 200,000 away into the haze (tuned 2026-11-30 against their frames by the numbers below) | puffy grey cumulus with bright crowns; where each cloud sits differs (below) | clouds_fields (fields 6,600 / 7,200 / 7,800 / 8,400 stacked), clouds_6600 | see RDNA 3.5 laptop GPU below |
| ocean | the sea's polygons (the texture lying flat at the lowest level: 02b/4e94 at -1,024 on mission 1) as moving water: wave normals from noise, Fresnel sky reflection, the sun's glint, the picture found along the reflected ray | lighter water with reflections; alone it hides under the game's fog in both | ocean_7800, all_8100 | +0.01 ms |
| forest | relief on green ground: world-space noise lit by the sun | trees on wooded tiles; alone hardly visible in both | forest_5100 | +0.00 |
| gi | sun and sky light from normals rebuilt from depth, light occlusion; gentle | gentle (no pixel by 16 levels) | gi_8400 | +0.00 |
| sun | disc and glow in the sky, glints on the sea | the same | sun_7200 (the sun is never in view on the route: nothing to compare) | +0.00 |
| all | | | all_6600, all_8100 | 0.33 ms average, 0.36 at most |

Checks of the final tree (run 20261127-140907-845, T7 NVIDIA, validation layer on): effects off identical as
above; an all-effects run to field 7,800: **0 validation messages**; 0 warnings in game/.

RDNA 3.5 laptop GPU timings (the AMD laptop, whole-PC run 20261127-153454-229, its logs since deleted: the numbers here are its record; RADV, render scale 4: the AC3 port's own default, the
one in use: the installed game has no settings file, so its defaults apply; 1280 x 960 picture, AC3's route to field 9,000,
effects on 4,247 flight fields; GPU timestamps around the effects' passes, the frame's own drawing not included):

| effects on | average ms / field | worst ms / field |
| --- | --- | --- |
| world_fx alone (copies, depth pass, world pass, bloom) | 0.57 | 1.32 |
| + atmosphere | 0.57 | 1.50 |
| + far terrain | 0.69 | 1.48 |
| + sun | 0.57 | 1.50 |
| + clouds | 2.67 (2.46 after the half-size pass; 2.06 final, run 20261130-091507-340) | 3.81 (3.18; 3.13) |
| + ocean | 0.60 | 1.41 |
| + forest | 0.60 | 1.54 |
| + gi | 0.58 | 1.41 |
| all | 2.92 (2.70 with the half-size clouds; 2.27 final) | 4.05 (3.33; 3.18) |

The whole run without effects takes 0.66 ms of wall time a field at scale 4 on the AMD laptop (emulation, drawing, readback
for the dumps); a field is 16.7 ms. With all effects on at their worst the field stays under 5 ms: every effect holds
the full frame rate on the RDNA 3.5 laptop GPU (the main laptop's RDNA 3.5 laptop GPU has more compute units), so by GAME-GOALS' rule each may default on.
Not changed yet: the defaults stay off until they have been seen in play. Clouds are the only one with a real cost
(1.5 ms with the final clouds: 2.06 ms against 0.57 for the common passes).

Clouds against theirs, by numbers (tests: work/ac3/cloudstats.py; clouds alone against effects off in the same
build, ours at field F + 420 and theirs at F, fields 5,400 / 6,000 / 6,600 / 7,200 / 7,800 / 8,400; the sky rows 40-340
of 720 with the HUD masked; cover = sky pixels whose luma moved by 10 or more, in three bands from the top to the
horizon; luma percentiles of those pixels; mean change of all sky pixels). Means over the six fields:

| | cover top / middle / horizon | luma p10 / p50 / p90 | mean change |
| --- | --- | --- | --- |
| theirs | 15.7 / 22.1 / 41.3 % | 104 / 118 / 141 | 6.3 |
| ours, first rework (14 steps, full size) | 8.5 / 27.1 / 64.5 % (one build earlier: 4.6 / 19 / 49) | 102 / 120 / 151 | 9.9 |
| ours, 2026-11-27 | 16.2 / 28.9 / 38.8 % | 101 / 119 / 145 | 8.0 |
| ours, final (2026-11-30) | 15.7 / 28.5 / 26.1 % | 104 / 120 / 142 | 6.4 |

Per field, the sky's mean luma difference from their frame: 9.1, 10.4, 11.0, 9.9, 12.1, 14.7 at fields 5,400 to 8,400
(mean 11.2), against 3.2 with every effect off in both builds (the game's own sky): what remains is where each cloud
sits. Ours can't be made to sit where theirs do without their noise itself: they sample a 64^3 Perlin-Worley
volume and a 256 x 256 weather map that their program builds at start from its own integer hash, seeds and octave
sums, blended with the previous frames (90 % history), and matching them point for point would mean writing their
generator and shader mapping out again, which this project doesn't do (no code or algorithm taken from that tree).
What could be taken as facts is: the layer's heights and the wind. The means, the brightness range, the opacity and
the cloud shapes now match; the horizon band has less cover than theirs (26 % against 41 %), and their own clouds
alone move the sky there more (part of it their haze at the horizon).

AMD check (the AMD laptop's Radeon, run 20261127-152743-007): effects off 21 of 21 identical, validation 0; all-on frames
as on NVIDIA. Final NVIDIA check after the last cloud work (T7, validation layer, run 20261130-091507-339): effects off
21 of 21 identical, final VRAM identical, 0 validation messages; all effects to field 7,800: 0 messages.

Still to do: far terrain's sea tiles get no ocean shading (they aren't in the material image); trees (theirs
draws them, ours only shades wooded ground); the sun never in view on the route.

Tools: tests/games/ac3/fxrun.sh (our build per variant: off, all, no-KEY, KEY, frames every 60 fields; AC3_WORLDLOG,
AC3_PRIMLOG, AC3_FX_DEBUG=1 sea in red, =2 far terrain tinted, AC3_FX_NEAR/FROM, cloud and haze tuning variables);
tests/games/ac3/enhref.sh (theirs).

### Tiers (AC3 effects)

Per change to ac3_fx/ac3_far or the shaders: `check.sh build` and `fxrun.sh work/ac3/fx KEY all` (about 2 minutes),
compared with work/ac3/enhref-5318d73. Per change to the toolkit hooks: also `check.sh vk` (enhancements off 21/21).
Before a release or the move: on AMD and on NVIDIA with --vk-validate, and the RDNA 3.5 laptop GPU timings.
