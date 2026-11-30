# AntStation Toolkit: Konami Python 2 layer, design (2026-11-30, design only, no code yet)

Konami's Python 2 arcade board is a retail fat PS2 (SCPH-50000) with the network adapter and a 40 GB HDD, plus a
USB I/O board (the "Python 210", P2IO) carrying JAMMA, analog inputs, coin mechs and two Dallas security dongles.
This layer runs Python 2 games on the PS2 core: the EE program is translated with tools/eec.py, the game's own
IOP modules run on the IOP core, and the Python 2 extras are rebuilt here. First user: Thrill Drive 3 (game code
D44, the td3-native project; its DESIGN.md "What Python 2 adds over a retail PS2" and "HDD layout" are the
inventory this plan starts from). Owner: the AntStation chat. Claims are [verified] with the evidence, or [guess].

Sources read for this plan:
- The toolkit as of v0.6.2: runtime/IOP.md, iopcore.h, iop_kernel_libs.c (ioman), iop.c (LOADFILE, FILEIO),
  sif.c (C servers, sif_route_rpc/cmd), pads.h, pad.h, video.c (keyboard merge), ee.h (guest_fn), tools/eec.py,
  the publishing audit (AntTools), ps1/DESIGN.md.
- td3-native's DESIGN.md and its extracted boot program (`work/extracted/ee_b_0x177140.elf`, Konami's "p2io-boot",
  the decrypted copy that sits inside the dump's loader) and the unpacked boot image: import/export tables and
  strings only, read by a script on 2026-11-30. Nothing from them is copied here beyond names and numbers.
- 987123879113's PCSX2 fork, `pcsx2/USB/usb-python2/` (usb-python2.h/.cpp, devices/acio.*, thrilldrive_handle.cpp,
  thrilldrive_belt.cpp, patches.cpp), read file by file through `gh api` on 2026-11-30 for behaviour only. It is
  GPL-3: no code is copied, and the protocol tables below are our own description. "[verified: fork]" means the
  fork does it this way; the fork is itself a reconstruction, so the game's own traffic is the final check.

## Fixed decisions (from the TD3 hand-over, 2026-11-30)

1. **No decryption in the toolkit**: no code, keys or key material of any kind. The layer reads already-decrypted
   files from a folder the player provides. The publishing audit (AntTools) already fails on key-shaped data.
2. **Dongles**: two 40-byte Dallas 1-wire images from the player's own files, paths in settings, never in git.
3. **HDD**: file-level HLE of the hdd/pfs IOP modules over the host folder tree of unpacked partitions, like
   cdvdman's HLE. No ATA or APA disk model, no disk image. Writes only under `__common/<mcode>/`.
4. **P2IO**: a device model under an HLE of Sony's usbd, so the game's own python2.irx and p2io.irx run unchanged.
5. **Inputs** through runtime/pads.c (every controller, keyboard too); wheel force feedback to rumble.
6. **Overlays**: ERL/ERX linking and multi-image translation in eec.py; the boot program's services left open.
7. **Network link play and DNAS**: stubs.

Where this plan refines a decision, the section says so; the list is in "Changes to the hand-over" at the end.

## What the evidence says about the module stack

From the import/export tables in the unpacked boot image [verified: a script walking every IRX import table
(0x41e00000 magic) and each module's .iopmod name, 2026-11-30]:

| module (.iopmod name) | imports | exports |
| --- | --- | --- |
| KONAMI_PYTHON2 (python2.irx) | **usbd v1.2: 4-11, 13**; thbase, thevent, thsemap, intrman, sysclib, stdio, loadcore | `python2` v1.1 |
| p2io (p2io.irx) | **python2 v1.1: 4-9, 12-41**; sifcmd 17, 19, 22, 24, 25 (an RPC server); thbase, sysclib, stdio | `p2io` v1.1 |
| hdd, pfs, atad, dev9 | the HDD stack (hdd imports atad 4, 9, 11, 13-18) | `atad`, `dev9` |
| kinmdl | ioman v1.4 4-16, 20, 21 (AddDrv/DelDrv: a file device driver) | `kinmdl` |
| FILEIO_service | ioman v1.4 4-18, 20, 21, 25-34 | |

So the USB boundary is clean: only python2.irx talks to usbd, through 9 functions, and p2io.irx sits on top
of python2.irx and serves the EE over SIF RPC. **usbd HLE is practical; the RPC fallback is not needed** (kept
below as the plan B only if usbd's callback semantics turn out to need its real thread model).

The boot program (`KNAC_00001`, "p2io-boot") is not a plain loader: it is a shared-library host [verified:
29 liberx export tables ("eRxLiB" markers, library name pointers resolved through its program headers):
avscore, dnas_ins, libgraph, libdma, sysmem, loadcore, modload, libnet, eekernel, eepatch, eetlb, eetty, sifcmd,
fileio, iopldfl, iopreset, iopsmem, deci2api, eetimer, glue, insock, LibgccCommon, LibcMalloc, LibcSetjmp,
LibcStdio, LibcStdlib, LibcString, LibmDouble, LibmFloat; and liberx import stubs ("ErXsTuB") for `app`,
`cdtor`, sysmem, loadcore, modload]. The game (`app.bin`) and the ERX modules import Sony's EE libraries and
Konami's AVS core from it by name and index. Its strings show the AVS file layer (avs_fs_addfs/mount/open,
filesystems "cdrom", "nvram", "fs"; `/dev/nvram/%s.xml`, `/dev/raw/%d`), partition names
(`hdd0:PP.KNAC_00001,...,128M,PFS`, `hdd0:PC.KNAC_00001.00672.%s,...,1G,PFS`, `hdd0:__common`, `hdd0:_tmp`) and
a usage line `[-a {host|hdd|hdd_nocrypt}] [-b {host|hdd}] [-k mcode,softid,hwkey]` [verified: strings].
[guess: `-a hdd_nocrypt` makes the boot program read the application unencrypted from the HDD: a developer mode
that fits decision 1 exactly, since the player's folder then holds plain files and nothing needs bypassing.]

## The level the layer works at

**Proposed: translate the boot program as well, and HLE below it (IOP modules, usbd, files), not its 29
libraries.** HLE of avscore (hundreds of entries [guess: the export table's length]) plus Sony's EE libraries
would be a second operating system to write and to keep correct; translating it is what the toolkit already
does for every EE program. Decision 6's open item becomes narrower: the ABI is liberx export tables, which
eec.py can link at build time; what stays open is which entry loads ERX modules and how it picks addresses.
Decision 1 (where the plaintext comes from) is TD3's and the maintainer's; this plan only needs "a plain
folder", whichever way it is made.

```
 EE (translated: boot program + app.bin + ERX modules, one build)      IOP core (real modules)
   avs_fs / Sony fileio ── SIF RPC 0x80000001 ──► FILEIO (C, iop.c) ─┐   p2io.irx ─► python2.irx ─► usbd (HLE, new)
   iopldfl / LOADFILE ───── SIF RPC 0x80000006 ──► LOADFILE (C) ─────┤                               │
   p2io client calls ────── SIF RPC (p2io's sid) ──────────────────► p2io.irx      P2IO device model (new)
                                                   iofs (new) ◄──────┘◄── ioman HLE (sound IRXs' file reads)
                                                     ├─ cdrom0: (cd.c, as today)
                                                     └─ hdd0:/pfsN: (python2 hddfs, new) ─► host folders
```

## Pieces: reuse vs new

| piece | where | reuse / new |
| --- | --- | --- |
| EE translation | tools/eec.py | reuse; **extend** for several images and ERX relocation (below) |
| IOP modules (python2, p2io, libsd, modmidi, korgivag, cri_adxi) | runtime/iopcore.c, iop_kernel*.c | reuse as is; LOADFILE gets a "from EE buffer" path |
| usbd | python2/runtime/usbd.c | **new**: HLE library on the IOP core (iop_register_hle, as cdvdman) |
| P2IO device, ACIO bus, cabinet boards | python2/runtime/p2io.c, acio.c, sci_thrilldrive.c | **new** |
| Dallas dongles | python2/runtime/dallas.c | **new**, files from settings |
| HDD/PFS | python2/runtime/hddfs.c | **new**, over a **new** shared device registry runtime/iofs.c |
| file device registry | runtime/iofs.c + .h | **new, shared**: ioman HLE (today cdrom0: only, iop_kernel_libs.c) and the C FILEIO server (today a stub answering -1, iop.c) both go through it; cdrom0: becomes its first device |
| pads | runtime/pads.c, pad.c | reuse; **add** `pad_get_state(port)` so the layer reads the same merged state (controllers + keyboard + PS2_PAD_SCRIPT) the PS2 pad sees |
| extra keys (Test, Service, Coin) | runtime/video.c | **add** a small hook: a layer may claim keys (F1 Test, F2 Service, 5 Coin) [guess: MAME's defaults, familiar] |
| settings | python2/runtime/p2cfg.c | **new**: `<share>/python2.ini`, plain key = value (the PS2 side has no settings file yet; ps1's is per game) |
| network, DNAS | python2/runtime/netstub.c | **new** stubs |
| sound | runtime/spu2.c via the game's IRXs | reuse |

Not loaded on the core: hdd, pfs, atad, dev9 (replaced by hddfs), kinmdl [guess: Konami's device that reads the
encrypted files; with plain files it has nothing to do; open question 4], smap/inet/dnas modules (netstub),
padman/sio2man (the toolkit's C PADMAN path answers instead; the core has no SIO2 [verified: IOP.md]).

## HDD: hddfs (decision 3)

The player gives two folders (settings `hdd_dir`, `plain_dir`):
- `hdd_dir`: the unpacked partitions, one folder per partition named as on the disk (`PP.KNAC_00001`,
  `PP.KNAC_00001.00672.D44-JA`, `__common`, `__sysconf`, ...) [verified: td3-native `Unpacked Files/`].
- `plain_dir`: the same tree holding only the files that are encrypted on the disk, already decrypted (app.bin,
  ENTRY.TBL, game.rc, the IRX/ERX files, nvram XML). A file found here wins over `hdd_dir`.
- Saves: `<share>/hdd/`, the same tree again, written by the layer only. Reads look in saves, then `plain_dir`,
  then `hdd_dir`. The player's two folders are never written.

Behaviour:
- `hdd0:NAME,...` opens: the first comma field is the partition; it exists when its folder does. A create
  string (fields for size and "PFS") on an existing partition succeeds; on a missing one it succeeds only for
  `_tmp` and `__common/<mcode>` style partitions, created under saves [guess: what the boot program needs on a
  fresh disk]. `PC.` names map to the same `PP.` folder unless a `PC.` folder exists [guess: open question 6].
- `hdd0:` directory reads list the partitions (dopen/dread), so code that enumerates them sees the tree.
- Mounts: `mount("pfsN:", "hdd0:PART")` (any N; TD3 uses pfs0:, pfs1:, pfs3:, pfs8: [from the hand-over]) binds
  pfsN: to that partition; umount unbinds. Paths are matched case-insensitively against the host names.
- Files: open/close/read/write/lseek/getstat/dopen/dread/mkdir/remove/rename, PFS-style stat (mode bits, size,
  times from the host file) [guess: the iomanX stat layout; checked against the first calls logged].
- **Writes**: only below `__common/<mcode>/nvram/` and `__common/<mcode>/raw/` (`raw/gamedata.xml` is a save
  [verified: td3-native, "binary-XML save"]) and the `_tmp` partition; anything else answers -EACCES and is
  logged. A write copies the file into saves first (copy-on-write), then writes there.
- devctl/ioctl2 on hdd0:/pfs: (free space, partition status, PFS flush): answered with fixed, sensible values
  (40 GB disk, plenty free) and logged [guess: the requests are learnt from the boot program's logged calls].
- Sizes: read/write are plain host I/O. No timing model at first [guess: the AVS layer doesn't depend on HDD
  latency]; a per-request delay can be added in IOP time (as cdvdman's) if something races.

Both entry points use it: the EE's fileio library reaches the C FILEIO server through SIF RPC 0x80000001 [guess:
Sony's FILEIO sid; the boot program exports `fileio` and the IOP side is FILEIO_service, verified above]; IOP
modules (cri_adxi streaming, korgivag banks) reach it through the core's ioman HLE. FILEIO's function numbers and
argument layouts are taken from the boot program's logged calls (the stub already logs fno and arguments), each
marked [verified] as it is seen.

## usbd HLE (decision 4)

A library `usbd` v1.2 registered with iop_register_hle (as cdvdman), exports 4-11 and 13 (the ones python2.irx
imports [verified above]); the rest answer 0 and are listed as missing. Names and meanings [guess: ps2sdk's
usbd export list and usbd.h, to confirm against python2.irx's calls]: 4 RegisterLdd, 5 UnregisterLdd,
6 ScanStaticDescriptor, 7 SetPrivateData, 8 GetPrivateData, 9 OpenPipe, 10 ClosePipe, 11 TransferPipe,
13 GetDeviceLocation.

- One device on one port: device id 1, the P2IO's descriptors placed once in IOP kernel memory (device,
  configuration, one vendor-class interface, endpoints EP3 interrupt IN 16 bytes interval 3, EP1 bulk IN 64,
  EP2 bulk OUT 64; VID 0x0000, PID 0x7305) [verified: fork descriptor table].
- RegisterLdd: keep the driver's ops; once the core is running, call its probe(1) and, when probe accepts,
  connect(1). Unplug and replug are a test switch only (P2IO_USB_REPLUG=vblank) [guess: useful to check the
  driver's disconnect path; a cabinet never does it].
- ScanStaticDescriptor(dev, from, type): walks the descriptor block as usbd does (next descriptor of that type
  after `from`). OpenPipe(dev, ep): 0 = the control pipe; else one pipe per endpoint. Control requests
  (SET_CONFIGURATION and the like) complete with success.
- TransferPipe(pipe, buf, len, option, done, arg): queued; completion is an IOP job at a fixed IOP time (EP3
  every 3 ms of IOP time after the previous poll [guess: bInterval 3 at full speed]; bulk after 125 us [guess]),
  which copies data into g_iop_ram and then calls `done(result, count, arg)`.
- **Callbacks run in thread context**: one IOP thread owned by the layer (entry = an HLE stub, waiting in W_HLE
  between completions) calls the driver's callbacks through iop_call_guest, so a callback may use the
  non-interrupt thread calls [guess: real usbd runs callbacks from its own thread; the cdvd callback runs as an
  interrupt, which would be wrong here]. Time is IOP time only, so --test runs repeat exactly.

Plan B, only if this fails: HLE p2io.irx's RPC server in C (as the toolkit's PADMAN) and skip both modules. It
loses the drivers' own state machine (retries, sequence numbers), which is why it is not plan A.

## The P2IO device model (decision 4)

Protocol [verified: fork usb-python2.cpp/.h and devices/acio.cpp, read 2026-11-30, unless marked]:
- **EP2 bulk OUT (host to board)**: bytes are ACIO-unescaped and appended to a command buffer (a command may span
  transfers). Escaping: a 0xFF byte means "the next byte is inverted"; on the way out 0xAA and 0xFF are sent as
  0xFF followed by the inverted byte. A command is `AA len seq cmd params...`, `len + 2` bytes in all; bytes
  before an AA are dropped.
- **EP1 bulk IN (board to host)**: the reply to the oldest complete command: `AA`, then escaped
  `[n] [seq] [status 0] [payload]`, n = the count of bytes after it. With no reply pending the fork returns one 0
  byte; we follow it [guess: the real board NAKs; the driver copes with both].
- **EP3 interrupt IN**: a 12-byte report in a 16-byte endpoint: a little-endian u32 of JAMMA bits, active low
  (bit clear = pressed; idle 0xF0FFFF80), then four big-endian u16 analog channels. **Bit 1 of the u32 flips on
  every poll**; a board that stops flipping it raises a security error. TD3 bits: Start 0x100, shift down 0x200,
  shift up 0x400; Test 0x10000000, Service 0x40000000, Coin 1 0x20000000, Coin 2 0x80000000. Analog: 0 = wheel
  (0xFFFF full left, 0 full right, centre 0x7FDF), 1 = accelerator, 2 = brake (0 released, 0xFFFF full), 3 unused.

| cmd | name | our reply payload |
| --- | --- | --- |
| 0x01 | GET_VERSION | "D44\0", 1, 6, 4 (per game in settings: `p2io_version`) |
| 0x02 | RESEND | the last reply again [guess: the fork has no handler] |
| 0x03 | FWRITEMODE (0xAA) | 0, and nothing else (firmware write is never modelled) |
| 0x05 | SET_WATCHDOG | 0; the value is logged [guess: no reset modelled] |
| 0x22 / 0x23 | SET_AV_MASK / GET_AV_REPORT | 0 / 0x00 = 31 kHz (default) or 0x80 = 15 kHz (setting) |
| 0x24 | LAMP_OUT (0xFF = all) | 0; lamp bits kept for a future on-screen lamp row |
| 0x25 | DALLAS sub 0/1/2/3 | 0/1 select slot and read, 2 read the selected: [loaded flag] + 40 bytes; 3 write: 0 + echo (the image is never rewritten) |
| 0x26 | SEND_IR | 0 |
| 0x27 | READ_DIPSWITCH | DIP n at bit (4 - n), masked 0x7F |
| 0x28 / 0x29 / 0x2A | GET_JAMMA_POR / PORT_READ / PORT_READ_POR | 4 zero bytes / 0 / 0 |
| 0x2F | JAMMA_START | 0 (success) |
| 0x31 | COIN_STOCK | 0, then coin counts of slots 1 and 2 as big-endian u16 |
| 0x32 / 0x33 / 0x34 | COIN_COUNTER (0x1x = merge) / BLOCKER / COUNTER_OUT | 0; counters logged |
| 0x38 | SCI_SETUP port, op, param | 0; op 0 opens the port's device [fork: 0xFF closes, guess] |
| 0x3A | SCI_WRITE port, len, bytes | len; the bytes are unescaped and fed to the port's device |
| 0x3B | SCI_READ port, len | count, then up to len bytes from the device |

- Coins: a Coin press counts once per press into the slot's total; the game credits from COIN_STOCK, not from the
  JAMMA coin bits [fork's comment, with its own "(?)": guess].
- **SCI port 1 (Thrill Drive's cabinet), an ACIO bus**: packet `AA node code(BE16) seq len payload sum`, sum = the
  byte sum from node through payload; replies set bit 7 of the node, carry their own len and sum, and are
  escaped as above. Node 0 code 0x0001 answers the node count. Node 1, the wheel board ("HNDL" in the fork, an
  invented identity): 0x0002 identity, 0x0100 init, 0x0120 force feedback (byte 6 = signed force, byte 9 = 0xFE
  means calibration). Node 2, the seat-belt board: 0x0002, 0x0100, 0x0102, 0x0110 answer 0; 0x0111 four zero
  bytes; 0x0113 three bytes, the third 0 = belt fastened. These live in sci_thrilldrive.c, picked by settings
  (`sci1 = thrilldrive`), so other Python 2 games add their own boards beside it.
- **Wheel calibration**: while the calibration flag is set, the reported wheel follows the force command
  (0xFFFF - 0xFFFF x force / 127), as a real wheel pushed by its motor would; without that the boot check fails
  [fork comment; guess on the real board]. Otherwise force goes to rumble (below).
- **Dallas images** (dallas.c): 40 bytes from `dongle_black` (game) and `dongle_white` (I/O). Both byte orders are
  accepted, serial first or payload first (MAME's), told apart by their CRCs: the serial's Dallas CRC-8 (over 7
  bytes, in byte 7) and the payload's inverted CRC-8 seeded 0xFF (over 31 bytes, in byte 31). Replies always
  send serial then payload. A bad or missing file reads as an empty slot (flag 0) and is logged once.

## Inputs (decision 5)

Read every VBLANK from `pad_get_state(0)` (all controllers merged, keyboard and test script on top, as the PS2
pad sees them), so GAME-GOALS "Every controller works" holds without new code:

| cabinet | controller | keyboard |
| --- | --- | --- |
| wheel | left stick X (full scale, small dead zone setting); D-pad left/right ramps to full lock | arrows (ramped) |
| accelerator / brake | R2 / L2 analog (pressure 11 / 10); Cross / Square full | 3 / 1, Z / A |
| shift up / down | R1 / L1 | E / Q |
| Start | Start | Enter |
| Coin 1 | Select | 5 (hook) |
| Test / Service | Select + L3 / Select + R3 [guess: a chord nobody presses by accident] | F1 / F2 (hook) |

Free play by default: the real setting is the game's own operator (test) menu, stored in nvram [guess]; once TD3
finds it, the layer's first-run nvram defaults set it. Until then `auto_coin = 1` adds one coin per Start press
(the layer can't see the game's credit count), and turns itself off once free play is set.
Force feedback: |force| / 127 drives the large motor through pads_rumble(0, ...) for 50 ms per command, scaled by
`ffb_rumble` (0 = off); the sign is ignored [guess: TD3 sends periodic updates, so short pulses join up].

## Overlays and ERX modules (decision 6)

Images in one TD3 build [verified where noted]: the boot program (ELF: code 0x00100000, data from 0x00196680,
IOP-module blob at 0x01800000 [td3-native, verified there]); `app.bin`, a "MWo3" overlay at 0x00300000 with a
plain header file `app.bin.info` [td3-native: magic verified, fields guess]; ERX modules: `p2chk.erx`, `gfx.erx`,
`envmap.erx`, `cdtor.erx`, `libp2io.erx` (diagnostics package) and `dlbody.erx` (network update, never run).

eec.py changes (shared tool, used by any game with several images):
- `eec.py --image elf:BOOT --image raw:APP@0x300000 --image erx:FILE@ADDR ... OUTDIR CONFIG`: one walk over all
  images; jal and jump targets in another image become direct C calls; one funcs.h.
- **Dispatch per image**: guest_table today is one array over guest_text_start..end [verified: ee.h]; the images
  spread over 0x00100000 up to the ERX heap, so one table would be mostly holes. dispatch.c emits a table per
  image plus a short range list; guest_fn checks the main image inline as now and the list in guest_fn_slow.
- **ERX relocation at build time**: ELF relocatable modules (ET_REL or Sony's own types [guess: the ERX header
  type, read from the first plain file]) are relocated to ADDR with the same MIPS rules as the IOP core's IRX
  loader (R_MIPS_32, 26, HI16/LO16 pairs [verified: iopcore.c relocate]); liberx import stubs (ErXsTuB) are
  linked to the export tables (eRxLiB) of the images already given, so the translated stubs jump straight to
  their targets.
- **Same addresses at run time**: the ERX loader entry in the translated boot program is replaced through the
  game's config/patches.py (PATCH_ENTRY) by python2/runtime/erx.c, which reads the module (through iofs),
  places it at the build's address from a generated table, applies the same relocation and links, and calls the
  module's start. The bytes in memory then match what was translated (checked by hash at load; a mismatch is a
  fatal with the module's name). The toolkit has no EE interpreter, so an address no image covers stays fatal.
- `app.bin`: loaded by the boot program's own overlay code [guess: `overlay_init`]; at 0x300000 it needs no
  relocation if the MWo3 header says so [guess]. Whether it carries an `app` export table (the boot program
  imports `app` v1.1 [verified]) is read from the plain file.
- Generated tables and images come from the player's plain folder at build time, as PS1 overlays come from the
  player's disc: nothing of the game enters the repo.

**Open (decision 6)**: which boot program function loads ERX modules and allocates their memory, which one
loads app.bin, and what `-a hdd_nocrypt` changes. These need the plain boot program and are TD3's to read.

## Network and DNAS (decision 7)

netstub.c: LOADFILE requests for smap, inet, netcnf, dnas_net and msifrpc answer "loaded" without running them
(the C path does this today for any module not in `iop_modules` [verified: iop.c]); their RPC servers answer
"no link" [guess: sids from the boot program's binds, logged]. dnas_ins calls run translated; if they wait for
the network forever, a config hook makes them fail fast. Link play: the cabinet-search sees no other cabinet.

## Settings (`<share>/python2.ini`, read by p2cfg.c; nothing here is in git)

`hdd_dir`, `plain_dir`, `dongle_black`, `dongle_white`, `dips = 0000`, `av_mode = 31k`, `auto_coin = 1`,
`ffb_rumble = 100`, `wheel_deadzone = 4`, `sci1 = thrilldrive`, `p2io_version = D44:1.6.4`, `boot_args`
(passed to the boot program, e.g. `-a hdd_nocrypt` [guess]). A game sets its defaults in g_game; the file wins.
Per GAME-GOALS, player options (DIPs, AV mode, rumble, dead zone, auto coin) also need an in-game place: the
cabinet's own test menu covers what it has; the rest goes in the toolkit's overlay menu when that exists for
PS2 [guess: a later stage]. The file stays for paths and power users.

## File layout

```
python2/DESIGN.md            this plan
python2/python2.mk           included after ps2box.mk: adds python2/runtime/*.c and -I python2/runtime, the
                             multi-image eec rule (IMAGES = elf:..., raw:...@..., erx:...@...), the tests
python2/runtime/p2.h         the layer's interface (init from g_game, VBLANK tick, settings)
python2/runtime/p2cfg.c      python2.ini
python2/runtime/hddfs.c      hdd0: and pfsN: over the host folders, registered with runtime/iofs.c
python2/runtime/usbd.c       usbd HLE on the IOP core, the callback thread
python2/runtime/p2io.c       the P2IO board: endpoints, command parser, JAMMA report, coins, dips, AV
python2/runtime/acio.c       ACIO framing (escape, checksum, node bus) for SCI ports
python2/runtime/sci_thrilldrive.c   TD3's wheel and seat-belt boards
python2/runtime/dallas.c     dongle images and CRC checks
python2/runtime/p2input.c    pad state to cabinet inputs, force feedback to rumble
python2/runtime/erx.c        ERX placement, relocation and liberx linking at run time
python2/runtime/netstub.c    network and DNAS stubs
python2/tools/erxinfo.py     lists an ELF/ERX's liberx exports and imports (names, versions, entry counts)
python2/tests/python2.mk     `make -f python2/tests/python2.mk check`
python2/tests/hddfs_test.c, p2io_test.c, usbd_test.c, erx_test.c   (synthetic data only, made by the tests)
shared: runtime/iofs.c/.h (new); iop_kernel_libs.c ioman and iop.c FILEIO/LOADFILE through iofs; pad.c
        pad_get_state; video.c key hook; ee.h/eec.py multi-image dispatch
```

## Stages, sizes [guess] and checks

Builds and tests run on the build PCs, never on the maintainer's own laptop. Stages 1-4 need nothing decrypted.

| stage | content | size | check |
| --- | --- | --- | --- |
| 0 | this plan | | review by the AntStation chat and TD3's chat |
| 1 (now) | runtime/iofs.c with cdrom0: moved onto it; hddfs.c; FILEIO C server through iofs; ioman HLE through iofs (open..lseek as today, plus dopen/dread/getstat/mkdir/remove/rename/mount/umount/devctl) | ~1.1k | hddfs_test on a synthetic tree the test writes (3 partitions, a plain overlay, a save dir): partition list, mount/umount, case-insensitive paths, plain-over-hdd precedence, stat sizes, dopen/dread order, lseek, write allowed in nvram/raw and refused elsewhere (EACCES, source folders untouched by byte compare), copy-on-write then read back, create of `_tmp`; FILEIO RPC round trip through sif.c; **no regression**: tests/iop.mk check (iop_cdvd_test included) and one TXR0/F&F boot route unchanged |
| 2 (now) | p2io.c, acio.c, dallas.c, sci_thrilldrive.c, p2input.c, p2cfg.c | ~1.2k | p2io_test: escape/unescape round trip over all 256 byte values; a command split over two OUT transfers; garbage before AA; every command's reply bytes against the table above, written out by hand; seq echoed; EP3: bit 1 flips on 100 polls, active-low buttons, analog big-endian, centre 0x7FDF; coin edges (held key counts once); Dallas: both orders accepted, one flipped bit rejected, reply order; ACIO: checksum, node count, calibration follow, belt; rumble called with the scaled force (pads stub). A deliberate change to the toggle and to the escape must make checks fail (mutation run) |
| 3 (now) | usbd.c, the callback thread | ~0.5k | usbd_test: a hand-made IRX (as iop_cdvd_test's) acting as an LDD: RegisterLdd, probe/connect seen, descriptor scan finds the 3 endpoints, OpenPipe ids, a GET_VERSION OUT/IN round trip through p2io.c, 100 EP3 polls at 3 ms of IOP time each, callbacks on the layer's thread (not interrupt), missing-import list empty for 4-11/13 |
| 4 (now) | eec.py multi-image + ERX relocation + liberx linking; erx.c; erxinfo.py | ~0.8k | erx_test: an ELF relocatable the test builds in Python (no game code) with each relocation type and an ErXsTuB stub, relocated by eec.py and by erx.c to the same bytes; a two-image toy program translated, cross-image call and indirect call through the range list; insn check unchanged; an existing game's build (TXR0) produces the same dispatch for one image |
| 5 (waits: plain IRX files) | python2.irx + p2io.irx on the core with usbd and the model | small | harness: both start and return 0, no missing imports, LDD registered, connect called, EP3 polled steadily at 3 ms, p2io's RPC server registered (sid logged); then the boot program's p2io calls once stage 6 runs |
| 6 (waits: plain boot program, app.bin, ERX) | TD3's boot chain in td3-native: translated images, boot args, LOADFILE from EE buffers, ERX loader hook, netstub | game side + small | boot log: partitions mounted, ENTRY.TBL read, game IRXs on the core, dongle read and accepted, no security error over 10 minutes of attract (toggle bit), first frames; FILEIO/devctl calls each marked [verified] in this file |
| 7 | inputs tuning, FFB feel, AV 15/31 kHz output, lamp row, test-menu walk | | scripted route: coin, Start, a race start with wheel and pedals; a second controller plugged in late still drives (GAME-GOALS); keyboard alone works |

Tiers: per change, the stage's own unit test (seconds); before a merge or release, all four unit tests plus
tests/iop.mk check and one existing game's boot route (TXR0), since iofs and eec.py are shared.

## Changes to the hand-over (proposed, for the AntStation chat's yes)

1. **Writes**: also `__common/<mcode>/raw/` (the game's save lives there) and `_tmp`, and every write goes to a
   save copy in the share folder, never into the player's unpacked tree (a bad write can't damage their copy).
2. **The boot program is translated, not HLE'd**: its services are 29 named liberx libraries (avscore and Sony's
   EE libraries); eec.py links them at build time. Its own `-a hdd_nocrypt` option [guess] may make plain files
   work with no hook at all.
3. **EP3 report is 12 bytes** (in a 16-byte endpoint), not 16 [verified: fork].
4. **usbd HLE is the plan without a fallback in practice**: python2.irx imports only 9 usbd functions [verified].
5. **Dongle files**: both byte orders accepted, both CRCs checked.
6. Small shared changes outside python2/: runtime/iofs.c, pad_get_state, a video.c key hook, multi-image dispatch.

## Open questions for the Thrill Drive 3 chat

1. Plaintext source (TD3 decision 1); and does `-a hdd_nocrypt` read plain files from the partitions as hoped?
2. Dongle images: the dump's hack skipped the check, so are there real images? If not, Konami's code will need a
   game-side hook (td3-native config, not the toolkit) that accepts an empty slot.
3. nvram: are the XML files encrypted by the EE (avs-nvram) or by kinmdl on the IOP, and in nocrypt mode are they
   read plain? Where is free play set, and what happens on a first boot with no nvram?
4. kinmdl: which device name does it add, and does anything but encrypted reads go through it?
5. Which FILEIO functions and devctl codes the boot program uses (the stub's log gives them).
6. `PP.` vs `PC.` partition names: which does the game mount, and does the boot program create partitions?
7. ERX loader and overlay loader entries; ERX load order and addresses; the MWo3 header fields; does app.bin
   export `app`?
8. Network: which sids does the boot program bind, and does attract or the game wait on link-play search or DNAS?
9. The fork forces an IOP audio flag to analog (not S/PDIF) for Guitar Freaks [verified: fork patches.cpp]: does
   TD3's sound IRX have the same flag, and does our SPU2 output need it?
10. DIP meanings in Konami's code (the hack's readme gives DIP1 = 15 kHz, DIP2 = generic cabinet / skip diagnostic)
    and the AV mode the game wants by default.

## TD3 answers so far (2026-11-30)

- Question 1, the plaintext source: the maintainer chose Konami's own boot program to decrypt (TD3 route b). The decrypting harness is
  p2boot's, an EE interpreter that has moved out of td3-native into its own project, p2boot (its own chat,
  shared by every Python 2 port, never in the toolkit); nothing of it comes into the toolkit.
- Plain files start with \x7fELF, MWo3 or #!RC [TD3 chat, verified in its notes]; hddfs can tell them apart by that word.
- Self-modifying code: the boot program unpacks encrypted blocks in place before jumping into them (e.g. 0x12ad50).
  If app.bin or its IRXs do the same, the runtime needs an EE interpreter fallback for those blocks (a new PS2 piece;
  ps1/runtime/interp.c is the model). Not known yet; the TD3 chat checks once it has plaintext and says before anything
  is built.
- Q6 [TD3 chat, from the boot program's strings]: it names its own partition `PP.KNAC_00001` and the game/system packages
  `PC.KNAC_00001.00672.%s`, while the dump's folders are `PP.KNAC_00001.00672.*`. hddfs's PC.->PP. fallback (above) is
  therefore the default, not a guess, until the drive image is checked.
- Q2: no dongle images in the dump. Free play needs no valid dongle, but a dongle must be reported present: with no image
  configured, p2io.c answers DALLAS with a slot present and an all-zero 32-byte data block under a made-up serial and a
  correct CRC8 (our own bytes, nothing of Konami's).
- Q1: `-a hdd_nocrypt` exists, not yet tried.
- Q1 answered [TD3 chat, read from the boot program's code, commit 5b0c913 there; not yet run]: every file read checks
  the first word (\x7fELF, MWo3, #!RC = plain, at 0x100938) in every boot mode, so plain files never reach the decrypt
  routine. Nocrypt is Konami's development mode (chosen by -k mcode,softid,hwkey with -a hdd -b hdd, or a "develop-mode
  KEY" tag); it also loads the resident module kinmdl, whose device hddfs must offer (name to come). The plain set is
  made once from the player's own drive by p2boot (its own project; Konami's code, reading the player's own nvram); after
  that the port, the toolkit and the nocrypt boot hold and need no key.
- **The maintainer's decision 2026-11-30: the plain set is made once, at install / first launch**, automatically from the player's
  dump (Konami's own boot program from that dump, run by p2boot, its own project), then every launch boots the plain set.
  The runtime therefore needs no EE interpreter for the boot program's self-modifying blocks (only if app.bin or the
  IRXs turn out to have them). Any dump like the maintainer's must work with no player steps.

## Build record (stages 1-4, 2026-11-30)

### Stage 1: iofs, hddfs, FILEIO and ioman through iofs (done)
- **runtime/iofs.c/.h**: device registry (by name before the unit digits) and one fd table (3..63) shared by the ioman
  HLE and the C FILEIO server. cdrom0: is built in (moved from iop_kernel_libs.c, same answers: -2 not found, -19
  unknown device, -9 write to a disc file, a path with no device is the disc); getstat added.
- **ioman** (iop_kernel_libs.c) now exports 4-18, 25-31 and 34 (ps2sdk's ioman 1.4 table [verified: ps2sdk
  iomanx exports.tab, read 2026-11-30]): old io_stat_t (40 bytes) and io_dirent_t (300 bytes) layouts, dread
  answers the name's length [guess]. 20/21 AddDrv/DelDrv (kinmdl's) and 32/33 are not provided (listed missing).
- **FILEIO** (iop.c): ps2sdk's function numbers 0-14 and argument blocks [guess: fileio-common.h; each to be marked
  [verified] from the boot program's log]. Read writes straight into EE memory and zeroes the read_data sizes;
  write reads EE memory with guest_ptr. Any other number answers -1 and logs as the stub did (TXR0's fn 255).
- **python2/runtime/hddfs.c**: as planned, plus what the plan left open:
  - a remove or rename of a file a lower root holds is recorded in `<save>/.hddfs-removed` (lower roots are
    never touched; a later write of that name clears it);
  - a new file's save path follows the folder spelling a lower root already has (no second spelling);
  - mkdir of `__common/<mcode>` itself is allowed (a fresh disk) but not files directly in it;
  - hdd0: partition stat: mode 0x0100 (APA PFS type), size 0x40000 sectors [guess]; raw partition reads answer
    EIO and log; partition remove/format answer EACCES; ioctl2 answers 0 and logs; devctl codes from ps2sdk's
    hdd-ioctl.h / pfs [guess] with a 40 GB disk, half free.
- python2/python2.mk (for a game's Makefile) and python2/tests/python2.mk + check.sh (farm checks).
- **Check** (T7, run folder work/t7/20261130-140656-506, `python2/tests/check.sh`): hddfs test 208 checks, 0
  failed (synthetic tree; FILEIO through a real SIF bind/call in sif.c over mem.c's EE memory; ioman through a
  hand-made IRX on the IOP core; cdrom0: on a fake disc through ioman); tests/iop.mk check: iop test 70/0,
  iop cdvd test 70/0. The plan's "one TXR0/F&F boot route" was not run for this stage (the brief's check is
  the iop.mk run); both games are rebuilt with the whole new runtime in stage 4.
- Still open for stage 6: kinmdl adds a device with AddDrv (TD3's nocrypt answer) — the core needs AddDrv/DelDrv
  calling a guest driver's ops through iofs.

### Stage 2: the P2IO board model (done)
- python2/runtime/p2io.c (descriptors, EP2 OUT parser, EP1 IN replies, EP3 report, coins, DIPs, AV, lamps, Dallas
  slots, SCI ports), acio.c (escape, checksum, node bus), dallas.c (1-wire CRC-8, both file orders, our blank
  dongle), sci_thrilldrive.c (wheel node 1, belt node 2), p2cfg.c (python2.ini). Read for behaviour: the fork's
  usb-python2.cpp/.h, devices/acio.cpp, thrilldrive_handle.cpp, thrilldrive_belt.cpp (gh api, viewed only).
- Found while reading the fork, differing from or sharpening the plan:
  - OUT bytes are unescaped per transfer [verified: fork], so a 0xFF that ends a transfer escapes the first byte
    of the next; we carry it over [guess: the driver never splits there].
  - Replies: one complete command is answered per IN transfer that finds nothing waiting; a reply longer than the
    transfer continues in the next [guess]; nothing pending = one 0 byte [verified: fork].
  - DALLAS sub 2 before any slot was selected echoes the 40 request bytes with flag 0 [verified: fork]. Slot 0 is
    taken as the black (game) dongle [guess]. The blank dongle: family 0x14, "ANTS", slot, 0, CRC; payload all
    zero with its check byte (0x3A).
  - SCI_SETUP: the fork's close test compares the command byte with 0xFF (never true); ours closes on op 0xFF
    [guess].
  - The belt board's 0x0113 third byte is 0xFF until the player fastens the belt in the fork; ours reports
    fastened unless `belt_open` is set [guess: lets play start; stage 7 maps an input to it].
  - Calibration wheel value: 0xFFFF - 0xFFFF * force / 127 in integers, a negative force taken as 0 [guess].
  - Coins count on EP3 polls (edges), as the fork.
- Not done here (stage 7, by the brief): p2input.c (pads.c to cabinet inputs, rumble scaling, auto_coin). The
  model takes a P2Inputs block and calls `p2io_ffb_hook(force)` outside calibration.
- **Check** (T7, run folder work/t7/20261130-141519-979): p2io test 82 checks, 0 failed (every command's reply
  bytes written by hand, split commands, garbage, two commands per transfer, 100 toggles, active-low bits, BE
  analog, coin edges, both dongle orders, flipped bits rejected, ACIO node count / bad checksum / calibration /
  force / belt / identity, closed port, python2.ini); mutation run: heartbeat toggle removed caught (3 checks
  fail), 0xAA escape removed caught (9 fail); hddfs test 208/0, iop test 70/0, iop cdvd test 70/0.

### Stage 3: usbd HLE (done)
- python2/runtime/usbd.c: usbd v1.2 exports 4-11 and 13 (ps2sdk's numbering [verified: ps2sdk usbd exports.tab]
  and LDD ops layout {next, prev, name, probe, connect, disconnect, reserved[5], gp} [guess until python2.irx's
  calls confirm]). The descriptor block (p2io.c's) sits in IOP kernel memory. Pipe ids: 0 control, else the
  endpoint number. Control: GET_DESCRIPTOR answers the device / configuration block, anything else completes with
  0 bytes. Return codes as ps2sdk's USB_RC_* (0 ok, 0x101 bad device, 0x102 bad pipe, 0x121 busy).
- The callback thread: one IOP thread (priority 16 [guess]) whose entry is an HLE stub; each event (probe, connect,
  disconnect, a transfer's done) points the thread at the driver's function with the driver's gp and the stub as
  return address; probe's result decides connect. Nothing due: the thread blocks in W_HLE.
- Shared changes: iopcore.h gets IOP_JOB_USB and `iop_add_installer()` (iop_kernel.c calls each installer after
  every core reset), so a layer's HLE libraries survive resets.
- `usbd_replug()` (disconnect, then probe and connect again) exists for tests; the planned P2IO_USB_REPLUG=vblank
  switch is not wired yet (stage 5, when the harness runs the real driver).
- **Check** (T7, run folder work/t7/20261130-142023-802): usbd test 178 checks, 0 failed (hand-made IRX importing
  usbd 4-11/13 + thbase + intrman, no missing imports; probe/connect on the layer's thread with the driver's gp;
  descriptor scan finds 3 endpoints 0x83/0x81/0x02; pipe ids; GET_VERSION OUT/IN round trip through p2io.c, both
  callbacks at 125 us; control requests; 101 EP3 reports 3 ms of IOP time apart, heartbeat flipping 100 times;
  every callback on the layer's thread, not in interrupt context; replug; unregister). Same run: hddfs 208/0,
  p2io 82/0, mutation run caught both, iop test 70/0, iop cdvd test 70/0.

### Stage 4: multi-image translation, ERX relocation, liberx linking, PATCH_EXCLUDE (done)
- **tools/eec.py**: `--image elf:FILE[,code_end=A] | raw:FILE@ADDR[,code_end=A][,entry=A] | erx:FILE@ADDR[,name=N]`
  (repeatable; the first is the main image); the old `eec.py ELF OUT CONFIG` form is unchanged. Discovery runs over
  every image's code ranges at once; each image's entry and every liberx export entry are hard entries; calls between
  images are direct C calls. dispatch.c keeps guest_table for the main image and writes a table per other image in
  `guest_ranges` (ee.h, weak, so one-image builds define none); kernel.c's guest_fn_slow searches it before the fatal.
  `erx_table.c` records every image (name, ERX or not, address, size, FNV-1a 64 of its final bytes); `images/NAME.bin`
  holds each ERX image's final bytes (gen/ only, never committed).
- **tools/liberx.py** (new, shared by eec.py, erxinfo.py and the tests): ERX placement and relocation as the IOP
  core's IRX loader (R_MIPS_32/26, HI16/LO16 pairs, a lone LO16) [guess: the ERX rules, until the first plain ERX],
  and the liberx tables. **The table layouts were read from TD3's boot program** (byte patterns only, a script, 2026-11-30)
  [verified: layout]: export = "eRxLiB\0A", 8 zero, name address, version (0x0101), 8 zero, entries ended by
  0xFFFFFFFF [guess: the end marker]; import record = "ErXsTuB\0", 8 zero, name address, version, first stub, end of
  stubs; a stub is `break` (0x0000004D) + `addiu zero, zero, index`. Linking writes `j target; nop` [guess: what
  Konami's own linker writes; the translated code only needs the jump].
- **python2/runtime/erx.c/.h**: the same placement and linking at run time into EE memory at the build's address
  (from erx_table.c), the hash checked (a mismatch is fatal, naming the module); `erx_load_file` reads through iofs.
  Exports are looked up in the main images and in ERX images already loaded, so an ERX whose imports point into a
  module loaded later would fail its hash: load order must match the build's linking [guess: TD3's order is fine].
- **PATCH_EXCLUDE** (the coordinator's addition for TD3's DNAS library, 0x12ad50-0x145000 with hooks at 0x12ad50,
  0x12c010, 0x137bf0, 0x140108): ranges cut out of discovery and translation; a PATCH_ENTRY inside one becomes the
  whole function (a hook); a call, jump, branch or fall-through into an excluded range without a hook fails the
  build naming both addresses. README.md's patches.py section documents it.
- **python2/tools/erxinfo.py**: lists an ELF's or ERX's export tables and import records.
- **Checks** (T7):
  - work/t7/20261130-143310-735 (`python2/tests/check.sh`, the final code): erx check 26 checks, 0 failed (a toy
    two-image program from erx_make.py, our own bytes: both stubs linked, the module's dispatch range, direct calls
    across images, the hash in erx_table.c; with PATCH_EXCLUDE + hook: the hook is the whole function and nothing
    in the range is translated; without the hook: the build fails naming 00207fe0 -> 00100040; erxinfo's listing);
    erx test 14/0 twice (gen_plain: main() = 0x10a, gen_excl: 0x100a through the hook): erx.c gives the build's
    bytes (HI16 rounded for a 0x8000 LO16), the main stub links at run time, modB found through guest_ranges, and
    main() runs host(modC(5)) across both images. Same run: hddfs 208/0, p2io 82/0, mutations caught, usbd 178/0,
    iop 70/0, iop cdvd 70/0, every runtime/*.c and python2/runtime/*.c compiled with the game flags, 0 warnings.
  - work/t7/20261130-143033-169 (`python2/tests/regen_compare.sh fce1282 ...`): F&F and TXR0 translated from their
    own folders with eec.py as of fce1282 and with the new one: identical (78 and 18 files); the new output is also
    identical to each game's own gen/ on the NVIDIA build PC; the instruction check's translation (insntest.py build on F&F's
    ELF): identical. The game folders were only read (synced with --also), not written.
- Not done (later stages): no game boot route was run (the tiers' TXR0 route waits for the release check); the
  P2IO_USB_REPLUG switch; p2input.c (stage 7); netstub.c (stage 6).

### What is left before Thrill Drive 3's plain files are needed
Nothing in stages 1-4. Stage 5 (python2.irx + p2io.irx on the core) needs the plain IRX files; stage 6 (the boot
chain) the plain boot program, app.bin and ERX files, plus kinmdl's AddDrv device (TD3's nocrypt answer), the ERX
loader and overlay entries (open question 7) and netstub. Small items that can go first: ioman AddDrv/DelDrv
calling a guest driver through iofs, the P2IO_USB_REPLUG switch, and p2input.c / auto_coin (stage 7).
