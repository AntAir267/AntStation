# AntStation Toolkit: PSP layer

The PSP side of the toolkit: an Allegrex (MIPS + VFPU) to C translator and the HLE runtime (kernel on fibers, GE on
Vulkan 1.3, ATRAC/SAS/sceAudio, sceMpeg through FFmpeg, saves, native dialog screens, PC Settings) that a PSP game
builds on. Made on 2026-11-18 by merging the two ports' copies of the same code:

- **mclr-native** (Midnight Club: L.A. Remix), where it was written: common base d309c86, HEAD 71dd573.
- **rbu-native** (Rock Band Unplugged), a copy of mclr d309c86 plus mclr's VFPU constant fix (327d1bd): HEAD 15ead87
  (same tree as fd47ed6 before its author rewrite).

Rock Band Unplugged builds on it out of tree with the same translation and the same frames as its own build (see
"Proof"). Midnight Club moves later, by its own chat: its game-only parts stayed in mclr-native (see "Left behind").

## Layout

```
psp/psp.mk            build rules a game's Makefile includes
psp/tools/
  mipsc.py            translator: EBOOT.elf (PRX or fixed-address EXEC) -> gen/ (one C function per guest function)
  pspelf.py           ELF/PRX reader (sections, imports, module info)
  nid_names.txt       import names (NID = SHA-1 prefix of the name)
  install.py          a player's own copy: checks the disc, gets the decrypted program from their PPSSPP (no decryption here)
  insntest.py, insn_main.c, insn_compare.py   instruction check against PPSSPP's interpreter
  fntest.py, fn_main.c, fn_compare.py         leaf-function check against PPSSPP, with lockstep for differences
  ghcheck.py          Ghidra cross-check of discovery
  mkfont.py           rasterises the native screens' font into runtime/font_data.h
  framediff.py        two runs' frame folders: which frames differ, and a sheet
psp/runtime/
  game.h, weak.c      what a game supplies (g_game, hooks) and the hooks' defaults
  cpu.h               guest CPU and the operations generated code uses (guest memory through the GS segment)
  kernel.c/.h         threads as fibers, interrupts, vblank, semaphores, events, message pipes, memory, modules
  main.c              guest memory, the image, options (--test, --headless, --secs, --shot-every, --user, --data, ...)
  disp.c              display, pads (every connected pad merged), scripted input, vblank work, presenting
  ge.c                GE list walker, vertex decode, textures, draws to vk.c; the GE's own thread (off unless a game asks)
  vk.c, vk.h          Vulkan 1.3 back end: per-framebuffer targets at the render scale, saved pipelines
  shaders/            ge.vert, ge.frag (compiled at build time into build/inc, never committed)
  atrac.c, audio.c, mpeg.c, io.c, sys.c, utility.c, ui.c/.h, settings.c, font_data.h
```
Third-party builds (SDL3 shared, FFmpeg static libavcodec/libavutil) are not in git: `PSP_THIRD` points at them,
default the game's own `third_party/` (mclr-native's and rbu-native's copies are identical [verified: diff -rq]).

## A game on the PSP layer

```
<game>/Makefile        BIN = name, ELF = ~/.local/share/<game>/elf/EBOOT.elf, SHARE, NAME; include .../psp/psp.mk
<game>/game/*.c        `const PspGame g_game` (name, share_dir, env_prefix, app_id, module_name) and any hooks
<game>/config/patches.py   PATCH_AFTER / PATCH_ENTRY (address -> C), PATCH_JUMP (address -> where to continue),
                       HOOKS (C prototypes of what they call; written into gen/funcs.h)
<game>/config/extra_entries.txt   function starts found at run time ("jump to unknown guest address"), one hex address a line
<game>/config/game.py  the supported disc for tools/install.py: TITLE, GAME_ID, ISO_SHA256, ELF_SHA256, ELF_SIZE
```
`make` regenerates gen/ when the ELF, the translator or config/ changes, then builds build/<BIN> (-j$(JOBS), default 4).
`make install` copies gen/image.bin to SHARE/elf and adds the app menu entry. Game files stay in ~/.local/share/<game>/
(game/ = the disc's files, elf/ = EBOOT.elf and image.bin, save/ = saves, settings.ini, cache/pipelines.bin).
Translator by hand: `python3 -I psp/tools/mipsc.py EBOOT.elf gen config`.

Test switches are the game's prefix + name (`genv("KEYS")` reads RBU_KEYS for Rock Band): KEYS, MONKEY, SHOT_T,
WATCH_ADDR, GE_DUMP, TEX_DUMP, DEC_CHECK, NO_MERGE, WAV, AUDIO_TEST, ATRAC_DEBUG, ATRAC_WATCH, ATLOG, TIME_CALLERS,
DLG_INPUT, SAVE_INPUT, OSK_INPUT, VK_VALIDATE, VK_SOFTWARE, VK_DEVICE, SCALEF.

### Hooks (game.h; defaults in weak.c, a game defines the same name to replace one)

| Hook | Default | Used by |
| --- | --- | --- |
| `game_mem_init()` (with `psp_map_ram`) | nothing | MCLR: display lists and vertex blocks past the PSP's RAM |
| `game_init()` | nothing | MCLR: menu row index fix after the image loads |
| `game_vblank()` | nothing | RBU: miss log, song-end log, RAM dumps |
| `game_buttons(b)` | b | RBU: Select opens PC Settings; MCLR: Back on the main menu |
| `game_texture(hash, rgba, w, h, f)` | nothing | RBU/MCLR: Xbox button prompts drawn on the game's own icons (`paint_text`, `paint_button`, `paint_bar`, `px_blend` exported) |
| `game_settings_count/row/change/load/store/apply` | no rows | RBU: Audio lag and Video lag at the top of PC Settings, lag= and vlag= in settings.ini |
| `game_vblank_period()` | 16683 us | MCLR: 120 Hz races |
| `game_tick_deferrable()` | 0 | MCLR: a tick waits for a late frame in fast races |
| `game_pad_read_delay_us()` | 2000 | MCLR: 100 us in fast races |
| `game_ge_async()`, `game_ge_snap/apply(slot)` | never; nothing | MCLR: the GE on its own thread in races, with per-list camera/car state |
| `game_ge_marker(data)` (v0.5.0) | not one | MCLR: its display-list markers (GE NOP with data): scene pass and glow pick, glow over, second-draw begin/end, city lights on/off |
| `game_texture_at(hash, addr)` (v0.5.0) | nothing | MCLR: where the sea's and the car shadow's textures are |
| `game_ge_draw_begin(GeDraw *)` (v0.5.0) | keep | MCLR: second city draw's own target (and dropping what it skips), the sea held under the water, watchers |
| `game_ge_draw_texture(GeDraw *)` (v0.5.0) | keep | MCLR: soft focus layers fed the sharp frame; the far haze dropped |
| `game_ge_draw(GeDraw *, GeUBO *, DrawState *)` (v0.5.0) | keep | MCLR: second draw's camera, road detail, haze, traffic fade (GeUBO.game), city lights' blend, car shadow held back, scene note and reflection texture swap |
| `game_present()`, `game_frame_wanted()`, `game_frame(rgba, w, h)` (v0.5.0) | nothing; no | MCLR: its watchers' frame end and the image watcher's read-back |
| `game_target_depth(addr)` (v0.5.0) | no | MCLR: the scene target 0x04088000 gets a sampled depth view (VkgTarget.dsamp) |
| `game_pad_triggers(pad, b, lt, rt)` (v0.5.0) | b \| L \| R | MCLR: Xbox layout, triggers as gas and brake |
| `game_stick_menus()` (v0.5.0) | 3 (both axes) | MCLR: up/down only, and not in races |
| `game_right_stick(rx, ry)` (v0.5.0) | nothing | MCLR: camera orbit |
| `game_test_input(&mx, &my)` (v0.5.0) | 0 | MCLR: scripted driving (MCLR_AUTODRIVE, AUTOCRASH, TP) |
| `settings_load/apply_start/rows/change` (v0.5.0: weak) | the toolkit's page | MCLR: its own PC Settings page and settings.ini keys |

Renderer side (v0.5.0): `vk_game.h` exports the Vulkan back end's objects to a game's own passes (device, pipeline cache, the GE
layout, the frame in flight and its uniform stream, targets with their views and layouts, barriers, images, deferred frees,
pass start/end, state reset, stream room) as `vkg_*` functions; `ge_game.h` has GeDraw and GeUBO. A game's shaders live in
game/shaders/ and are compiled by psp.mk (a game's ge.vert/ge.frag replace the toolkit's); ge.frag's binding 2 is a second
texture for them (`g_vk_tex2`/`g_vk_samp2`, white until set). `GAME_CFLAGS` adds flags for the game's own C.

Plus PATCH_* hooks into the translated code, declared in HOOKS.

## What came from where

From both (the common base): translator, kernel, GE, Vulkan back end, audio, movies, saves, dialogs, settings page.

From rbu-native (generic gains): mipsc.py fixed-address ELF EXEC support (pointer scanning, jump tables bounded by
the switch's sltiu, .init/.fini as code, prologue sweep, `goto` for code above a guessed entry), the run-time entries
file, vuc2i/vc2i writing a quad; kernel: sleep/wakeup counts, message pipes, thread status queries, event flag
poll/clear, MaxFree/TotalFree memory, QueryModuleInfo, volatile memory, per-thread interrupt state, no switch or poll
inside interrupt handlers; GE: finish callbacks held until interrupts are on (ge_deliver_callbacks), lists queued from
callbacks run after the current one, sceGeListSync; ATRAC: streams in whole packets, refusing adds bigger than the free
space or with nothing written, mono output, halfway buffers; io: case-blind devices, sce_lbn raw sector runs, UMD
ioctls, directories, mkdir/rmdir/remove, memory stick insert callback; pads: triggers press L/R, stick moves menus in
all directions, sceCtrlReadLatch; settings page: held left/right repeats, Select closes; RBU_WAV writes mono too;
111 more import names. All 259 HLE entry points of rbu (a superset of mclr's 206) are kept [verified: symbol lists].

From mclr-native 71dd573 (generic gains): saved Vulkan pipelines (<user>/cache/pipelines.bin, timing logged at exit),
fractional render scale and `vk_set_native` (render at the window's size; plumbing only, see merge notes), plain
(nearest) blit when the frame is presented at its own size, depth worked out in double (vp_scale.w/vp_center.w), a
discard-free pipeline when no alpha test can fail (KILL specialization constant), the GE's own thread (behind
game_ge_async), --perf timings (list, present, fence, game wait), tick deferral and dropped missed ticks (behind
game_tick_deferrable), k_at_exit on game exit and window close, ge_sync before fullscreen and settings changes,
io_archive (the archives the game stats, for the runtime's own reads), 32 settings rows, ATLOG, fntest.py +
fn_main.c + fn_compare.py, framediff.py.

From rbu-native, game-only (moved to its game folder, not here): lag calibration (rbu_judge_time, rbu_draw_time,
rbu_draw_secs, PATCH_AFTER table, Audio/Video lag rows), its Xbox prompts on the 0x9e01a74dcc198a70 button sheet,
Select opens PC Settings, the miss/song/RAM-dump test aids, the disc identity for install.py.

## Left behind in mclr-native (Midnight Club only; for its own move)

Everything game-only now has a hook (v0.5.0) and builds out of tree from tests/games/mclr (see v0.5.0). Still in mclr-native,
not needed by the build: its tools covgen/covdiff/testrun/watchsum/sheet/portable/release and the mc3/citylight/formats/mist
folders, and citylight.bin (20 MB, read from mclr-native's committed copy at build time).

## Proof: Rock Band Unplugged out of tree (2026-11-18, RDNA 3.5 laptop GPU, RADV)

Game folder work/rbu-oot (scratch): Makefile including psp.mk, config/ (patches.py with the lag hooks, extra_entries.txt,
game.py), game/rbu.c (g_game, lag calibration, Select opens PC Settings, Xbox prompts on its button sheet, test aids), all
moved unchanged from rbu-native 15ead87. Reference: rbu-native 15ead87 built with its own Makefile in work/rbu-ref.
- Translation [verified]: 4,582 of 4,582 functions identical to rbu-native's own gen/ (which its HEAD mipsc.py reproduces
  byte for byte); image.bin, dispatch.c, hle.h, hle_weak.c, report.txt identical; funcs.h differs only by the three hook
  prototypes (HOOKS) that rbu kept in cpu.h.
- Run [verified]: both builds `--test --headless --secs 90 --shot-every 60` on rbu's Quickplay route (RBU_KEYS: X x6,
  Down, X, X at 2100/2400/2700; into a song by vblank 5340). Reference against itself: 89 of 89 frames and every log line
  identical. Toolkit build: every vblank/list/draw/flip count line identical; 49 of 89 frames identical, 40 differ by a few
  pixels (at most 0.01% of a frame, mostly by 1). With the depth change of ge.vert reverted, 89 of 89 frames identical:
  the differences are mclr's depth-in-double fix. The reference logs two "Sound Unit id != 0x28" ATRAC errors that the
  toolkit build doesn't; with rbu's ATRAC tail move put back as well, logs and frames are identical: mclr's tail fix
  removed two bad packets (the tail covered a first packet).
- Not run: the PPSSPP instruction and function checks (translator output is unchanged for this game), validation layers.

## Pinning a version
A game adds the toolkit as a git submodule at third_party/antstation (URL =
git@github.com:AntAir267/AntStation-Toolkit.git, private, since 2026-11-23) checked out at a tag, and its
Makefile points ANTSTATION there. The checkout is inside the game's repo, so worker syncs carry the
tagged toolkit, never the toolkit's working main. Moving up = check out a newer tag, then the game's
own checks. Rock Band Unplugged pinned this way first (v0.1.0, 2026-11-18).

Since the AntTools vk move (after v0.7.0), the toolkit builds AntTools' Vulkan bring-up, pipeline cache and PNG writer from its own
submodule, third_party/anttools. **A game moving to that release runs one more command** after moving its pin:
`git submodule update --init --recursive` (a fresh clone: `git clone --recursive`). Nothing changes in its Makefile;
without it, make stops with "AntTools isn't checked out at .../third_party/anttools".
Vulkan switches keep their names (prefix + VK_VALIDATE, VK_SOFTWARE); prefix + `VK_DEVICE=<part of the name>` picks
the GPU (new).

## Building on the worker PCs
psp.mk's PSP_THIRD (SDL3 + FFmpeg builds, ~23 MB, not in git) defaults to the game's own third_party/ (the toolkit's
out-of-tree test games use mclr-native's) and must exist at that path on every PC a job can land on. Present on the NVIDIA build PC and the GTX 1060 PC; copied to the AMD laptop and
the studio PC 2026-11-18 (it was missing there, and unpinned --share-gpu jobs go to the AMD laptop first). A new worker needs the
same one-time copy: `tar czf - mclr-native/third_party/{sdl3,ffmpeg-rel}` from the projects folder into `t7 shell --on X
"tar xzf - -C ~"`.

## Changes since v0.1.0

### v0.2.0 (2026-11-18): system functions Burnout Legends needs, general to any game
- NID names: 62 added to tools/nid_names.txt, each checked by hashing to an import of Burnout Legends'
  BOOT.BIN [verified: SHA-1 prefix = import NID]. Two sceDemoMod NIDs (f1e6202f, 1763ef9a) stay unnamed.
- runtime/net.c (new): no network. Init/Term succeed; connect, host, scan, sockets, name lookups fail with
  "wireless off" / "not connected" answers; the network settings dialog opens and closes cancelled; Game
  Sharing is refused. The error values are [guess]: check each game's online menu.
- kernel.c: sceKernelGetThreadExitStatus, GetSystemTimeWide, LoadModule / LoadModuleBufferUsbWlan /
  StartModule (Sony's modules are built in: an id back, nothing run), SelfStopUnloadModule (exit),
  sceIoChangeAsyncPriority, sceRtcFormatRFC2822LocalTime, sceUmdGetErrorStat.
- sys.c: sceUtilityGetSystemParamString (nickname "Player"). disp.c: sceDisplayWaitVblankCB.
- ge.c: sceGeListEnQueueHead (= EnQueue: lists run whole); UpdateStallAddr, Break, Continue log
  "UNSUPPORTED" (a game streaming lists would need a stepped GE; Burnout never calls them).
- mpeg.c: the YCbCr movie path (AvcDecodeMode, DecodeFlush, QueryYCbCrSize, InitYCbCr, DecodeYCbCr,
  DecodeStopYCbCr, AvcCsc in all four pixel formats). The picture stays on the host; the approach was read
  in zmbkilla's psprecomp fork (MIT) for comparison, the code is our own.
- Rock Band imports 16 of these (network inits, Netconf, LoadModule/StartModule, RFC2822) but its test route
  calls none [verified: no UNIMPL lines for them in the v0.1.0 runs]; gen/ unchanged and the route's 89
  frames and 100 log lines identical to v0.1.0 [verified: work/runs/v020 vs oot1].
- Not yet checked: any of the new functions running in a game (Burnout Legends is the first).

### v0.2.1 (2026-11-18)
- io.c sceIoDread: disc0:/umd0: listings no longer return "." and "..". Burnout Legends walks the disc
  recursively without checking for them (0x08a43710) and stalled before its first draw. The memory stick
  keeps the host's listing. Rock Band's route: 89/89 frames and the log identical [verified: runs v020/v021].

### v0.2.2 (2026-11-18)
- runtime/watch.c (new): `<PREFIX>_WATCHW=addr,vblank` guest write watch, from rbu-native's game/rbu.c
  (moved unchanged but for its name). From that vblank the page holding addr and its 0x4xxxxxxx mirror are
  read-only; each store covering addr logs the host code offset (addr2line -f -e BIN OFFSET gives the guest
  function and the gen/ line), and each store is single-stepped through. Called from disp.c before
  game_vblank. Checked [verified]: Rock Band run with RBU_WATCHW=0x08b7ba50,10 logged 40 hits, the first
  resolving to f_08a8764c; without it the route's 89 frames and log are identical to v0.2.1. A game that
  keeps its own copy must delete it when moving up (both would arm on the same variable).

### v0.2.3 (2026-11-18): the every-controller check
- The PSP input already met GAME-GOALS' rule (every pad merged, plug in any time, keyboard merged, each
  stick from the pad pushing it furthest, a resting stick ignored); it had never been checked with a second
  controller or a late plug-in. disp.c now takes `<PREFIX>_VPADS="vblank:pad:op,..."`: SDL virtual
  gamepads plugged in ("+"), unplugged ("-"), holding PSP buttons (hex, as KEYS) or a stick ("x<n>", "y<n>"),
  through SDL's own added/removed events. A headless run with VPADS opens only its virtual pads (a real
  pad on the desk was being picked up and could change the run).
- Check [verified: work/runs vpad2 vs v022]: Rock Band's Quickplay route pressed through VPADS, with a
  silent pad and a resting-stick pad plugged in all along, presses split over two pads, pad 1 plugged in
  at vblank 1000, pad 0 unplugged at 1500 and back at 1700: 89/89 frames identical to the KEYS route.
  The normal route is unchanged (v023 vs v022). tools/runvpad_example.sh is that script.
- Not covered: the keyboard can't be scripted headless; controls aren't rebindable yet; SDL names every
  virtual pad after the first (shared GUID), so the log says "Test pad 2" for all (cosmetic).
- PSP games have no split screen; player slots by controller identity belong to the PS2 layer.

### v0.3.1 (2026-11-18): movies, from Burnout Legends' first PMF
- mpeg.c: only streams the game registered (RegistStream type 0 AVC, 1 ATRAC3+) are kept at demux; until a
  game registers any, all are kept as before. Burnout registers only video and its kept audio held 32 ring
  packets forever, so the movie never ended [verified by its chat: run r3, 0x08a65250].
- mpeg.c sceMpegAvcCsc: alpha opaque (0xff / 5551 bit / 4444 0xf), as the AvcDecode path writes; with 0 its
  movies were black [guess: drawn with alpha test or blending; to confirm in its next run].
- Rock Band's route unchanged (v031 vs v023) but it plays no movie there, so this is unchecked in a game
  that uses the AvcDecode path with audio (MCLA's movies would be the check).

### v0.3.2 (2026-11-18)
- mpeg.c: a movie's last access unit (nothing after it to end it) is handed out once all of the stream
  (its size from QueryStreamSize) has been put, so the last frame decodes. Rock Band's route unchanged
  (v032 vs v031; no movie there). Open, Burnout Legends: its title loop movie (startB.pmf) stops being read
  557 KB before the end at 14 s and freezes at 22 s. Re-read by its chat [verified: disassembly]: those packets
  were start.pmf's (its whole stream); startB was only prefetched. The stall was start.pmf's last AU never handed
  out, so the game's end check never fired: this fix. Its put callback (0x08a64f70) writes at the address given
  and never reads ring +4/+8, so the base-address and packet-count behaviour is fine for it. Rerun pending.

### v0.3.3 (2026-11-18)
- mpeg.c: the end-of-stream check keeps the last 8 queried stream sizes and ends when the bytes put reach one
  (within a packet); counts reset at RingbufferConstruct, Create and FlushAllStream. v0.3.2's single size was
  overwritten by Burnout querying startB.pmf's header before start.pmf played [verified by its chat: run r5].
  Rock Band's route unchanged (v033 vs v032). Burnout rerun pending.

### v0.3.4 (2026-11-18)
- mpeg.c: --trace lines for RingbufferConstruct/Destruct, Create, Delete, Finish, FlushAllStream (with the
  caller), QueryStreamSize and the end-of-stream AU, each with bytes_put; for Burnout's title-loop stall
  (startB.pmf ends without its last AU). Trace only, no behaviour change.

### v0.3.5 (2026-11-18)
- mpeg.c: each end of stream re-bases the byte count, so movies chained in one stream each end (Burnout:
  start.pmf then startB.pmf in one handle and ring, then startB again to loop [verified by its chat: r8]).
  Edge case left: if the next movie's packets are put before the last AU is asked for, that AU ends at the next
  movie's first AU delimiter instead and the count isn't re-based [guess: Burnout waits for an empty ring].
  Rock Band's route unchanged (v035 vs v033).

### v0.3.7 (2026-11-18)
- atrac.c sceAtracDecodeData: a streamed buffer with no whole packet left returns 0x80630023 (buffer is empty)
  instead of 0x80630010 (no data). Burnout Legends' decoder thread waits only on 0x80630023 and spun forever,
  stopping game time 5 s after Start [verified by its chat: r10-r12, disassembly 0x08a78580-0x08a7873c]; the
  value is zmbkilla's psprecomp fork's SCE_ERROR_ATRAC_BUFFER_IS_EMPTY. Non-streamed buffers keep NO_DATA.
  Rock Band (streams five stems) [verified by its chat 2026-11-23, via t7]: v0.3.7 vs v0.2.3 on its 90 s route, 89/89
  frames and count lines identical, 0 ATRAC decode errors either way.

### v0.4.2 (2026-11-23): ideas from psprecomp v0.6.0 (14749c1), in our own code
Read in work/ref/psprecomp (MIT); no code copied, so no NOTICE entry. Checks: tests/games/rbu/check.sh (Rock Band
Unplugged as the toolkit's check game: its game/ and config/ from work/rbu-oot; gen/, build/, out/, runs/ ignored), run
2026-11-23 on the main laptop's RDNA 3.5 laptop GPU (the AMD laptop away) [verified: work/t7/20261123-113633/run.log].
- io.c: sceIoOpen, OpenAsync, Getstat and Dopen refuse a NULL name with 0x80010016 (EINVAL) and "" with 0x80010002
  (ENOENT) before any host access (Getstat also a NULL output). An open never returns a directory as a file: a host
  directory (memory stick, or the disc folder) and an ISO directory record (disc0:/, disc0:/DIR) give ENOENT [guess for
  the PSP's own code for a directory; ENOENT as for ""]. Getstat on the memory stick maps host errors (ENOENT/ENOTDIR
  0x80010002, EACCES 0x8001000D, other 0x80010005) and fill_stat now writes ctime/atime/mtime (host times in UTC; ctime is
  Linux's status change time), which Dread's entries get too. Disc stats (from the ISO) are unchanged.
  Check: tests/psp_io_test.c (`make -f tests/psp_io.mk check`: io.c on a made-up ISO and memory stick), 28 of 28.
- disp.c: sceCtrlPeekLatch (and its name in nid_names.txt): ReadLatch's latch without waiting and without moving its
  "last read" state. ReadLatch unchanged. Rock Band doesn't import it, so not run in a game.
- mipsc.py LOOP_HOOK (config/patches.py; off by default; True = every 4096 back edges, or a number): each backward
  local branch gets `LOOP_POLL(c);` (cpu.h: a countdown, then k_loop_poll), as eec.py's IRQ_CHECK on the PS2 side and
  psprecomp 4820743's PSP_LOOP hook; gen/dispatch.c then defines guest_loop_every. kernel.c k_loop_poll runs due
  interrupts (vblank, timeouts, GE callbacks) and lets a higher-priority ready thread in, as k_poll does, but not inside
  an interrupt handler or with interrupts or dispatch off, and without moving --test time on (so test runs take the same
  course). For a game that spins in a call-free loop while a timer or interrupt should get in.
  Check: off, Rock Band's gen/ is identical to v0.4.1's (4,582 of 4,582 functions, every other file byte for byte); on,
  41,122 safe points in 2,504 functions and nothing else changed once they are removed (dispatch.c differs by the
  guest_loop_every line). Route with it on: 89/89 frames and 100/100 log lines identical to v0.4.1. Cost not measurable
  here: 51.7/52.4 s wall per 90 s --test route on, 52.8/51.6 s off (in test mode nothing comes due between polls).
- Not changed, already so: psprecomp 9b5fb59 (a `j` to an address the body owns is a goto even at a function entry).
  Our walk ends [entry, next entry) at the next entry and never owns another entry, and local() already makes a jump to
  the function's own entry a goto [verified: v0.4.1's Rock Band gen/ has 128 `goto L<own entry>` and 0 self tail calls].
- Not ported, not our problem: #31 (9f6a4f7, code after a linking jalr): ours emits `guest_fn(jt)(c);` and goes on at
  a+8. #32 (0f57b26, call frames kept out of bodies so sibling calls stay tail calls): it fixes psprecomp's return-site
  frame stack; ours has none (jal is a C call, `jr ra` a C return), so nothing blocks musttail. Our own limit instead:
  `jr ra` returns to the C caller even if the guest changed ra (psprecomp's ra_is_jump handles that); no game seen.
- Route (Rock Band 90 s Quickplay, tests/games/rbu/runcmp.sh + cmpruns.py): v0.4.2 vs v0.4.1, twice, 89/89 frames and
  100/100 log lines identical. Not run: NVIDIA (T7) and validation layers (no Vulkan code changed).

- [verified by Rock Band's chat 2026-11-23, its pin 354c6b1]: v0.4.2 vs v0.3.7 in tree, LOOP_HOOK off: all 14 gen files
  identical (sha256); 90 s route on the RDNA 3.5 laptop GPU and the NVIDIA build PC's RTX 4070, both with validation: 89/89 frames, 0 count-line
  differences, 0 validation messages, 0 ATRAC errors (covers the NVIDIA run v0.4.2's own check didn't do).
### v0.5.0 (2026-11-24): hooks for a game's own renderer, and Midnight Club built out of tree
Hooks (game.h, defaults in weak.c; table above): `game_ge_marker` (run_list, command 0x00 with data), `game_texture_at` (bind_texture,
after a decode), `game_ge_draw_begin` (draw(), before the merge check), `game_ge_draw_texture` (draw(), after bind_texture; a drop is
honoured after the sampler), `game_ge_draw` (draw(), just before vk_draw; a drop marks the state dirty), `game_present` /
`game_frame_wanted` / `game_frame` (vk_present), `game_target_depth` (rt_create), `game_pad_triggers` / `game_stick_menus` /
`game_right_stick` (pump), `game_test_input` (ctrl_buttons), and settings.c's four page functions made weak. New headers:
ge_game.h (GeDraw; GeUBO, the uniform block, with `game[4]` where MCLR keeps its traffic fade) and vk_game.h (the Vulkan back end
exported as `vkg_*`, the VkgFrame/VkgTarget structs, VkgTarget.dsamp). vk.c: ge.frag binding 2 (g_vk_tex2/g_vk_samp2, white until a
game sets them). psp.mk: game/shaders/ compiled (a game's ge.vert/ge.frag replace the toolkit's), GAME_CFLAGS.
Generic pieces from mclr-native: none were left to take. Every mclr-only hunk in its shared files (atrac, audio, io, kernel, mpeg,
sys, ui, utility, main, cpu.h) is the pre-merge version of code the toolkit already has newer (rbu's gains, v0.2-v0.4.2), and the rest
is Midnight Club's; ac9765f and 9d73e4c (headlight cones, mist strips, steam, traffic in the reflections) touched only its own code.
Regenerate: no (translator and name tables unchanged).

**Proof: Midnight Club: L.A. Remix out of tree** (tests/games/mclr; `check.sh`, runs on a worker with the game's files). Game folder:
Makefile (citylight.bin copied from mclr-native's committed file into build/), config/ (patches.py: mclr's PATCH_AFTER/ENTRY/JUMP
tables and 42 HOOKS prototypes, empty extra_entries.txt, game.py), game/ (mclr_disp.c, mclr_ge.c, mclr_settings.c, mclr_vk.c, mclr.c,
glow.c, citylight.c, mc3_ptx.c, dbg.c and headers, shaders/ ge, glow, scene), all moved unchanged from mclr-native 9d73e4c except:
the glue where a hook now calls (mclr_ge.c's three draw hooks are the same blocks cut at the hook points; game_ge_snap/apply hold
GeOp's fields per slot), mclr_vk.c's name map for vk_glow.h/vk_scene.h (vk.c's statics to vk_game.h), and citylight.c's incbin path.
Reference: mclr-native 9d73e4c with its own Makefile and mipsc.py (check.sh takes `git archive 9d73e4c` of the worker's mclr-native, else a ref-9d73e4c.tar.gz of it placed beside check.sh, never committed: the proof runs used that tarball, as the NVIDIA build PC's copy is at ac9765f).
- Translation [verified, T7 and the AMD laptop]: 17,945 of 17,945 functions identical; dispatch.c, hle.h, hle_weak.c, image.bin, image.h,
  report.txt identical; funcs.h differs only by the 42 HOOKS lines (mclr keeps them in cpu.h).
- Route (runcmp.sh: tools/testrun.sh's keys to free roam, then MCLR_AUTOCRASH=7700,2, --test --headless --secs 150, car watcher):
  - T7 RTX 4070 [verified: work/t7/20261124-113848]: the maintainer's settings (their settings.ini, 5x, every effect on, 120 Hz races, GE thread),
    a frame every 300 vblanks: 36/36 frames, 224/224 log lines and the watcher's 2 impacts identical. Effects off at 1x (all watchers),
    every 60: 134/134 frames, 168/168 log lines, 47/47 watcher events identical.
  - the AMD laptop RDNA 3.5 laptop GPU [verified: work/t7/20261124-120709, 20261124-123829]: effects off 134/134 frames, 168/168 lines, 47/47 events identical,
    0 validation messages. At the maintainer's settings 10/36 frames identical and the draw counts differ by a few dozen per second from vblank
    6780 (vblank, list and flip counts and the impacts identical): mclr's own build differs from itself the same way run to run on
    that card (ref vs ref again: the same 26 frames, 30 count lines), so it is the game's own spread at those settings on RADV
    (GE thread and 120 Hz races), not the toolkit.
  - T7 RTX 4070 with the validation layer (t7 --vk-validate) [verified: work/t7/20261124-123829, which holds the AMD laptop rerun's log
    too]: the maintainer's settings 36/36 frames, 224/224 lines, 2/2 events; effects off 134/134, 168/168, 47/47; 0 validation messages in all
    four runs. NVIDIA is deterministic at the maintainer's settings here (two runs, both identical), RADV isn't (above).
- Rock Band Unplugged (tests/games/rbu/check.sh against v0.4.4's 71a5417, T7) [verified: work/t7/20261124-113915]: gen/ identical
  (4,582 functions, every file), route 89/89 frames and 100/100 lines, with LOOP_HOOK too; io check 28/28.
- What MCLA's chat does to move: add the toolkit as a submodule at v0.5.0, take tests/games/mclr's Makefile, config/ and game/ as its
  own (ANTSTATION pointing at the submodule; citylight.bin from its own runtime/), delete its runtime/ and tools/mipsc.py, pspelf.py,
  nid_names.txt, install.py, fntest/insntest/framediff (now the toolkit's), keep its own tools; its MCLR_MONKEY random play becomes
  the toolkit's (random presses, not mostly driving) unless it wants it back through game_test_input. Then its own checks.

## Merge notes (choices that weren't obvious)

- Base for the runtime: rbu's files, with mclr's generic hunks ported in, except vk.c, which is mclr's with its
  Midnight Club parts taken out and rbu's names made the game's (rbu changed only names there).
- ATRAC first fill: mclr's version (the tail past the last whole packet moves once reading passes it) over rbu's (moved at
  SetData, which can cover the first packet when the tail is longer than the header): in Rock Band it removed two bad
  packets (see Proof).
- GE finish callbacks: rbu's ge_deliver_callbacks (counts g_ge_finishes, takes callbacks queued while delivering) over
  mclr's (which reset the queue before the loop, so a callback queued during delivery could overwrite an undelivered one).
  Lists hand over to the GE thread defer a finish only when a finish callback is set (rbu's condition; mclr always).
- Ticks: mclr's "a missed tick is dropped, not made up in a burst" (`next_vblank <= now` resets) applies to every game, as
  on a PSP, where a held vblank interrupt fires once. Tick deferral itself is the game's choice.
- Present: on "lists that drew" (mclr's ge_work) instead of "draw count changed" (rbu's): the same for lists run on the
  game's thread, and right for lists on the GE's thread.
- Depth in double assumes the projection's z and w rows have no x/y terms (true of PSP perspective and ortho matrices)
  [guess for other games; verified for MCLR by mclr's checks].
- Settings: rbu's rows and keys (scale=1..6, default 3) are the toolkit's; mclr's resolution= key with 0 = "match the
  screen" stays its own row for now (vk_set_native is here). Game rows come first, game lines last in settings.ini, so
  Rock Band's settings.ini reads and writes as before.
- install.py takes the game's config/ first (`install.py CONFIG ISO USERDIR`); the disc identity is the game's.
- fntest.py: data/bss/scratch addresses come from the program's sections (layout()); for MCLR's ELF they give exactly its
  old constants (0x08bef000, 0x08cc4000, 0x08c2be84) [verified]. The PPSSPP config it starts from: FN_PPSSPP_INI, else
  mclr-native's work/insnpp copy.
- framediff.py: the first frame is `--from N` (MCLR's 7700 was fixed).
- Run-time entries live in config/extra_entries.txt, the PS2 side's name (rbu had tools/entries.txt).
- mipsc.py writes no "generated" marker line (eec.py does); the audit spots gen/ by shape.
- The Midnight Club dialog title had no colon ("Midnight Club L.A. Remix") while its window had one: one `name` now.
