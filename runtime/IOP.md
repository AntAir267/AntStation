# The IOP core (runtime/iopcore.c, iop_kernel*.c, spu2.c)

Runs a PS2 game's own IOP modules (IRX files from its disc) on an R3000 interpreter, with the IOP system
libraries they import rebuilt in C, the IOP's hardware registers and DMA, and an SPU2 that makes sound.
Owner: the AntStation chat (started 2026-11-18). Everything the toolkit does not route here stays on the C
path (sif.c / iop.c, the F&F chat's).

## Where it comes from
Ported to C from ps2-native-recomp (work/ref/ps2-native-recomp, commit 9b0eef1, MIT, "Copyright (c) 2026
Samir Nuri" and "Copyright (c) 2026 exoteric33"; LICENSES/LICENSE.ps2-native-recomp; NOTICE lists it).
Nothing from PCSX2, Play!, PS2Recomp or parallel-gs; no BIOS image.

| ours | from (runtime/src/iop/) | lines | what changed |
| --- | --- | --- | --- |
| iopcore.h | iop.hpp, kernel.hpp, hw.hpp, spu2.hpp | 163 | one internal header |
| iopcore.c | cpu.cpp (execute's instruction semantics, decode, fetch), kernel.cpp (register_hle, call_hle, link_imports, relocate, link_module, start_module, run) | 506 | the interpreter is the plain one-by-one loop as a switch (the decode table, block cache and threaded dispatch are speed work, left out); missing imports are listed; the toolkit interface |
| iop_kernel.c | kernel.cpp (threads, switch, call_guest, alloc, hle_stub, interrupts, boot, run) | 452 | fixed tables, a job heap, memory from sif.c's iop_alloc plus a reuse list; VBLANK edges from the IOP clock |
| iop_kernel_hw.c | hw.cpp | 254 | no SIO2, no watch/trace switches |
| iop_kernel_libs.c | libs.cpp (sysmem .. heaplib) | 867 | ids = lowest free; thvpool, modload, secrman, strtok/vsprintf not yet; ioman is ours (disc files through cd.c) |
| iop_kernel_cdvd.c | cdvd.cpp (CdState, finish_read, read_cycles, start_read, the read job, exports 4-8, 10-15, 28, 37, 75) | 181 | C; one memcpy into g_iop_ram; read errors; disc type from the image size; Mmode kept; #9 sceCdGetToc ours; no sceCdSt*, SC/RC, clock, RM, GetReadPos, layer functions yet |
| iop_kernel_sif.c | sif.cpp (install_iop_side, start/finish_request, rpc_loop, bind, call, the 0x80000008 end) | 512 | the EE side is sif.c; no built-in servers here, no EE call-field overlap guard, no IOP bind retry |
| spu2.c / spu2.h | spu2.cpp | 731 + 16 | summary counters replaced by spu2_stats; SDL3 stream + PS2_SPU2_WAV output |
| tests/iop_test.c | encodings and module-image shape from tests/iop_decode.cpp, iop_thbase.cpp | 349 | checks and expected values ours |
| tests/iop_harness.c, iop_stubs.h, iop.mk, iop_cdvd_test.c | ours | | |

The original's iop_decode test compares its fast interpreter with its plain loop; ours is the plain loop, so
that comparison has nothing to check here. iop_thbase, spu2_summary and adma_progress test features we
either cover differently (iop_test.c) or did not port (the F9 summary).

## HLE libraries (export numbers as ps2sdk's tables)
sysmem 4-10,14; loadcore 4-7,12,27; intrman 4-9,17,18,23; thbase 4-46 (all of 1.1 plus 42-46);
thsemap 4-9,11,12; thevent 4-14; thmsgbx 4-9; thfpool 4-9; sysclib 4-8,10-17,19-23,25,27-30,32,34,36,38,40,41;
stdio 4,6,7; vblank 4-9; timrman 4-8,10,11,16; dmacman 16,17,28,32-35; heaplib 4-7; ioman 4-18,25-31,34 (over runtime/iofs.c: cdrom0: and layer devices such as python2's hdd0:/pfsN:; 20/21 AddDrv/DelDrv, 32/33 symlink/readlink not provided);
sifman 4-8,23,24,29,32; sifcmd 4,6-8,10-25,28,29. cdvdman 4-15,28,37,75 (iop_kernel_cdvd.c, below). A library a loaded module exports (libsd, modhsyn, modmidi)
links module to module. Anything else answers 0 and is listed by iop_missing_*() (the harness prints it).

## cdvdman (iop_kernel_cdvd.c, 2026-11-18)
For The Fast and the Furious's IOPMAIN.IRX, whose only missing imports were cdvdman 4-14, 28, 37, 75.
Names are ps2sdk's export table; each checked against how IOPMAIN calls it [verified: fastfurious-native
work/iopmain/irx.asm, module-relative addresses; the F&F chat checked 28/37/75 too]:
| # | name | IOPMAIN's use | ours |
| --- | --- | --- | --- |
| 4 | sceCdInit | 0xda18, result unused | 1 |
| 5 | sceCdStandby | 0x2690, then sceCdSync(0) x3 | 1 at once |
| 6 | sceCdRead(lsn, n, buf, mode) | 0x2884; 0 = not started | 1, or 0 while a read runs; async (below) |
| 7 | sceCdSeek | 0x4e70; 0 = "cd seeking..error?" | 1 |
| 8 | sceCdGetError | after Read / Sync; switch over 0..0x32, 0 = fine | 0, 0x30 read error, 0x32 past the end |
| 9 | sceCdGetToc(buf) | 0x25d8; 0 = retry, buffer never read | 1, zeros (1024 bytes CD, 2064 DVD [guess]) |
| 10 | sceCdSearchFile(file, name) | 0x1844 | cd_find: lsn, size, name[16]; 1 / 0 |
| 11 | sceCdSync(mode) | always 0 (wait) | 1/17 poll (1 = busy); others block the thread until the read ends |
| 12 | sceCdGetDiskType | 0 none, 0xff illegal, else compared with the EE's type | 0x14 DVD if the image > 360,000 sectors, else 0x12 [guess: threshold] |
| 13 | sceCdDiskReady | (1) must be 2; (0) == 6 retries | 2 |
| 14 | sceCdTrayReq(2, &n) | result & n = tray opened | 1, n = 0 |
| 15 | sceCdStop | not imported | 1 |
| 28 | sceCdStatus | before GetDiskType; 1 (tray open) = failure | 6 reading, 0x0a paused |
| 37 | sceCdCallback(fn) | 0xda40 registers 0x4ee4 (its read-done flag); 0xda5c clears with 0 | old fn back; 0 unregisters |
| 75 | sceCdMmode(type) | 0xda24, the disc type from the EE's command 0 | kept, 1 |

Timing: a read ends 400 us + 250 us per sector of IOP time after sceCdRead (the original's figure, ~8 MB/s
[guess: near a 4x DVD]), as an IOP_JOB_CD_READ job: no host time, so --test runs repeat exactly. Then the
sectors are copied into g_iop_ram in one piece (cd.c's cd_read), sceCdSync(0) waiters wake, and the
callback runs as from the CDVD interrupt (iop_call_guest from the job; like every software event it waits
while the IOP is inside CpuSuspendIntr) with a0 = 1 (SCECdFuncRead). sceCdGetReadPos is not ported yet.

Also in the core since then: **SET_SREG (cid 0x80000001) from the EE** (iop_kernel_sif.c): IOPMAIN's start
routine spins on sceSifGetSreg(31) until the EE sets it to its receive ring (0x5fd8c0) [verified: irx.asm
0x10db8, F&F SPEC.md]. **sif.c (F&F chat) must route the EE's 0x80000001 to iop_core_cmd** (it drops it now,
"nothing to do"), or IOPMAIN's start never returns in the game.

Tests (2026-11-18) [verified]: `make -f tests/iop.mk check`: iop_test 70 checks, 0 failed (unchanged);
iop_cdvd_test 70 checks, 0 failed: every export linked from a hand-made IRX; a 40-sector ISO9660 written by
the test (SearchFile with/without version, any case, a subfolder, a missing file); a read from C: busy,
Read-while-busy 0, Sync(1)/Status while busy, no data and no callback 64 cycles before its time, data and
one callback (a0 = 1) after; past the end: error 0x32, nothing written, callback still runs; Callback(0)
returns the old one and stops callbacks; an IOP thread's Read + Sync(0) blocks until the read's time and
wakes within one slice. `make -f tests/iop.mk harness-ff` (iop_harness --ff, on a PC with F&F's ISO):
LIBSD and IOPMAIN start and return 0 (IOPMAIN after the EE's SET_SREG), **no
import missing**, RPC server **0x00012345** registered, SIF command handlers **0 and 1** added. The CD path
itself runs only after the EE's IOPMAIN command 0 (sceCdInit/Mmode/Callback at 0xda08), which the harness
doesn't send: in-game reads are the F&F chat's run.

## Interface (as built)
- `iop_core_load(path, irx, size, args, argsize)`: links the IRX (relocations, imports), runs its start
  routine on a thread to its return inside the call (guard 2 s of IOP time), returns the module id (1..), or
  -1 when it is not a valid IRX. A module that returns "no resident" (result & 3 == 1) is freed.
- `iop_core_cmd(pkt, size)`: EE -> IOP packets sif.c routes here: 0x80000009 bind (answered with the
  module's own server struct and buffer), 0x8000000a call (queued for the server's thread; the RPC end goes
  back when its function returns), 0x80000008 (the EE's end of an IOP client's bind/call), and any cid a
  module added with sceSifAddCmdHandler (handler runs on the IOP with the packet at 0x1e000).
- `iop_core_run()`: the IOP catches up to the EE kernel's clock (k_now_us; 36.864 MHz; at most 50 ms per
  call, so a host stall skips time instead of running seconds of it). Nothing happens before the first
  iop_core_load. Called by sif.c's sif_pump and every VBLANK (kernel.c).
- IOP memory is sif.c's g_iop_ram; every allocation goes through iop_alloc. Kernel memory: 0x1000-0x19000
  (HLE stubs, IOP RPC packets), interrupt stacks below 0x1d000, routed command copy at 0x1e000.
- Calls into sif.c: sif_route_rpc(sid) at sceSifRegisterRpc, sif_route_cmd(cid) at sceSifAddCmdHandler
  (and 0x80000008 once a module binds to an EE server), sif_ee_write for data into EE memory,
  **sif_ee_send(pkt, size)** for IOP -> EE packets.

Switches (environment, for testing): PS2_SPU2_WAV=path writes the SPU2's output (48 kHz 16-bit stereo);
PS2_SPU2_NOAUDIO=1 opens no audio device; PS2_IOP_TRACE=1 logs modules, threads, RPC traffic and DMA (2 adds
every HLE call); PS2_SPU2_TRACE=1 logs every key on with the voice's settings.

### Needed from sif.c (F&F chat), not done here
1. **A sized IOP -> EE packet**: RPC ends are 48 bytes, IOP binds 36, IOP calls 56; sif_ee_packet takes 32.
   iopcore.c has a weak `sif_ee_send(const void *pkt, u32 size)` that forwards <= 32 bytes and truncates the
   rest (logged once). sif.c should define the strong one: like sif_ee_packet, but copy `size` bytes and set
   byte 0 to `size`. Tested in a scratch copy (work/iop/tk/runtime/sif.c): TXR0 runs with it.
2. **Room in IOP memory**: sif.c gives every C RPC server a 64 KB buffer (about 0xd0000 of the 2 MB by the
   time TXR0 binds GNKSOUND); with GNKSOUND (0x8c5c0 with its bss) and the banks the game puts in IOP heap
   blocks, iop_alloc runs out (fatal). The scratch copy used 16 KB per server and fits.
3. **CDVD N-command 0xd** (read sectors into IOP memory: {lsn, sectors, IOP address, mode} [guess:
   sceCdReadIOPm]): TXR0 streams music this way once GNKSOUND answers. iop.c logs it unhandled; the scratch
   copy reads into g_iop_ram and answers 1.

## Test results (2026-11-18)
- `make -f tests/iop.mk check`: **70 checks, 0 failed** [verified]: ALU and sign/zero extension, delay slots
  (beq/bne/jal/jalr/bltzal/bgez), no load delay (documented choice), lwl/lwr/swl/swr at all 4 offsets,
  sb/sh, mult/multu/div/divu edge cases (INT_MIN/-1, /0 both signs), mtc0/mfc0/rfe; a hand-made IRX
  (R_MIPS_26 relocations, a linked thbase import, a missing import listed and answering 0, start thread);
  SPU2 ADPCM (filter 0 shift 12, filter 1 shift 0, across a block boundary) against the psx-spx formula
  written out independently, linear attack rates 0x28 / 0x30, linear release, exponential release to 0,
  ENDX and silence after an end block, block DMA on channel 4. A deliberate change to a filter coefficient
  and to div-by-0 makes those checks fail [verified].
- **Harness step 1** (`work/iop/build/iop_harness`, TXR0's modules in the game's order, read in place)
  [verified]: LIBSD (0x480c bytes), MODMIDI (0x3b24), MODHSYN (0xd792), GNKSOUND (0x8c5c0 with bss) all start
  and return 0; **no import is missing**; RPC servers registered: **0x00099980** only. GNKSOUND prints
  "gnkSound> Driver version 1.0.0 (C)Genki Jan 25 2001". **0x00099986 is not GNKSOUND's**: the constant is
  only in GNKIMODE.IRX (the i-mode link) [verified: scan of every IRX on the disc for `ori 0x9986`].
  GNKSOUND binds to an EE server **0x00099981** at start and calls it (fn 0, 64 bytes) to send status.
- **Captures** (scratch game folders, toolkit and txr0-native untouched): work/iop/txr0cap (TXR0 as it is,
  GNKSOUND answered with zeros, logs every call and the IOP memory the EE wrote, gnk_calls.bin): 1,653 calls,
  the same in a 1,800- and a 4,000-frame run with pad input: init (fn 0,2,6,5,3), 797 bank chunks of 2 KB (fn
  10 {0, 0, IOP src, SPU dst} + fn 11 wait), banks 2-5 (fn 16/17/19/20 with headers in IOP heap blocks), then
  fn 31/33/29/4/30/44, 8/3/32 twice, and music start fn 36/38/41; then the game stops calling.
  Replaying that against the real modules: 1,652 calls all answered (slowest 3 ms), banks uploaded
  (1.67 MB), but no voice keyed (only libsd's 48 init key ons): the game had not asked for sound yet.
- **In game** (work/iop/txr0core: TXR0 with `iop_modules = LIBSD, MODMIDI, MODHSYN, GNKSOUND`, built on
  work/iop/tk = this toolkit with the three sif.c/iop.c changes above): the boot reaches the title screen
  (frame 1140 dump [verified]); the IOP <-> EE RPC both ways works (EE server 0x99981 bound at 0x60a990,
  status calls answered); sound from IOP second 1 to about 17: **peak 14,929 (-6.8 dBFS), RMS ~5,000 per
  second** [verified: WAV], lag-1 autocorrelation 0.97, 2,666 zero crossings/s (tonal, not noise [guess:
  the title music]). Listening is the maintainer's. Then, about frame 1200 (where the title used to fall back), the EE
  game dies: "hardware access outside known ranges: 907d4dc8" in f_001470f0 (a TIM2/"TLC2" chunk walk) <-
  0x1327d0 <- 0x1312d0 <- 0x141610 <- 0x141790 [verified: gdb]. Same with and without pad input. New
  ground for the TXR0 chat (the game now goes past the point it stopped at); not traced to the IOP core.
- **Harness replay of the in-game capture** (work/iop/eecap1.bin: every EE -> IOP write and routed packet of
  that run; `--eecap eecap1.bin --alloc-base ac2c0` loads the modules where the game did) [verified]:
  1,672 packets, 4,848 memory writes (2.9 MB), 22.8 s of IOP time in 0.16 s, **peak 14,929 (-6.8 dBFS),
  RMS 4,237 (-17.8 dBFS)**, 50 key ons; WAV at work/iop/replay3.wav.

## Open items
- The three sif.c/iop.c items above (F&F chat), then TXR0's iop_modules line (TXR0 chat) and the crash.
- In a window: the SDL3 stream (48 kHz, at most 0.2 s queued, drops beyond). Not tried yet (headless only).
- IOPMAIN (F&F): cdvdman done (above); also imports ioman 7 write to files, sifcmd 8 SetCmdBuffer (a handler table in the module's buffer: AddCmdHandler is
  kept as a list, which is what it needs), vblank 5/6, sysmem 4/5/7/14, libsd (load LIBSD.IRX first or the
  game's own copy). Its raw-command channel (cid 0/1) goes through sif_route_cmd.
- Not ported: modload (LoadStartModule...), thvpool, the original's IOP reboot handling (an IOPRP image
  reboot leaves the core as it is), save states, the speed work (decode table, blocks).
- Exceptions: none raised (syscall/break are logged; ADD/SUB never trap), as the original.
