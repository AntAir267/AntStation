/* IOP core harness, no EE game: loads a game's own IOP modules from its disc image and starts them on the
   IOP core, reports what they import that the HLE doesn't provide and the RPC servers they register, then
   (optionally) replays RPC calls captured from the game against those servers and writes the SPU2's output.

   Usage: iop_harness [--ff] [--iso PATH] [--irx-dir DIR] [--modules A,B,..] [--capture FILE | --eecap FILE --alloc-base HEX]
                      [--wav FILE] [--tail SECONDS] [--log FILE]
   Defaults are Tokyo Xtreme Racer Zero's: its ISO in ~/.local/share/txr0-native, LIBSD,MODMIDI,MODHSYN,GNKSOUND
   (the game's load order), read in place from \IRX\ on the disc.
   --ff is The Fast and the Furious: its ISO in ~/.local/share/fastfurious-native, LIBSD,IOPMAIN from \MODULES\;
   it also fails unless IOPMAIN registers its RPC server 0x12345 [verified: SPEC.md of fastfurious-native]. Its
   start routine waits for the EE to set sreg 31 (its receive ring): the harness sends that SET_SREG when the load
   comes back with the start still running.
   Exit 3: the disc image is not on this PC.

   Capture format (work/iop/txr0cap, a scratch copy of the TXR0 game folder that logs GNKSOUND's calls):
   'GNKD' addr len bytes = IOP memory the EE changed since the last call (bank data in IOP heap blocks);
   'GNKC' sid fn insize outsize recv ms bytes = one call. IOP memory runs below HEAP_FLOOR are left out (in the
   game they are other servers' buffers; here our modules live there).

   EE capture format (--eecap, from a scratch build of the game with the core live, work/iop/txr0core): every
   EE->IOP memory write ('GNKW' t_us dst size bytes: SifSetDma, CD reads into IOP memory) and every packet the
   toolkit routed to the core ('GNKP' t_us 0 size bytes), in order. Replayed as they came, with their timing,
   the modules loaded at the same addresses as in the game (--alloc-base: where the game's first module went). */
#include "iop_stubs.h"

#define HEAP_FLOOR 0x00160380u            /* the first IOP heap block of the capture run [verified: GNKCAP log] */
#define EE_CLIENT 0x00700000u              /* fake EE client struct / packet / receive buffer */
#define EE_PACKET 0x00700100u
#define EE_RECV 0x00710000u

static int failed;

/* answers the modules' own binds/calls to EE servers (IOP clients), delivered from the main loop */
static u8 pending[64][48];
static int n_pending;
static u32 ee_binds[16];
static int n_ee_binds;
static int scan_from;

static int stand_in = 1;
static void scan_out(void) {
    if (!stand_in) return;
    for (; scan_from < stub_out_n; scan_from++) {
        const StubPacket *p = &stub_out[scan_from];
        u32 w[14] = { 0 };
        memcpy(w, p->b, p->size < 56 ? p->size : 56);
        if (w[2] == 0x80000009u || w[2] == 0x8000000Au) {
            /* an IOP client: bind (w[8] = sid) or call (w[8] = fn): the EE "answers" with an end */
            if (w[2] == 0x80000009u) {
                int known = 0;
                for (int i = 0; i < n_ee_binds; i++) known |= ee_binds[i] == w[8];
                if (!known && n_ee_binds < 16) { ee_binds[n_ee_binds++] = w[8]; LOG("harness: IOP module binds to EE server %08x (answered with a stand-in)", w[8]); }
            }
            u32 r[12] = { 48, 0, 0x80000008u, 0, w[4], w[5], w[6], w[7], w[2], w[2] == 0x80000009u ? 0x00ABC000u : 0, 0x00720000u, 0x00730000u };
            if (n_pending < 64) memcpy(pending[n_pending++], r, 48);
        }
    }
}
static void deliver_pending(void) {
    while (n_pending) {
        u8 p[48];
        memcpy(p, pending[0], 48);
        memmove(pending[0], pending[1], (size_t)(n_pending - 1) * 48);
        n_pending--;
        iop_core_cmd(p, 48);
    }
}

/* advance the virtual clock and let the IOP catch up */
static void run_us(u64 us) {
    for (u64 t = 0; t < us; t += 500) {
        stub_now_us += 500;
        iop_core_run();
        scan_out();
        deliver_pending();
    }
}

/* the end of our own call (client EE_CLIENT, rpc id) */
static int find_end(int from, u32 rpc_id, u32 command, u32 *w_out) {
    for (int i = from; i < stub_out_n; i++) {
        u32 w[12] = { 0 };
        memcpy(w, stub_out[i].b, stub_out[i].size < 48 ? stub_out[i].size : 48);
        if (w[2] == 0x80000008u && w[7] == EE_CLIENT && w[6] == rpc_id && w[8] == command) { if (w_out) memcpy(w_out, w, 48); return i; }
    }
    return -1;
}

typedef struct Bound { u32 sid, sd, buf; } Bound;
static Bound bound[8];
static int n_bound;
static u32 next_rpc_id = 1;

static u32 failed_binds[8];
static int n_failed_binds;
static Bound *bind_sid(u32 sid) {
    for (int i = 0; i < n_bound; i++) if (bound[i].sid == sid) return &bound[i];
    for (int i = 0; i < n_failed_binds; i++) if (failed_binds[i] == sid) return NULL;
    const u32 id = next_rpc_id++;
    u32 pkt[9] = { 0x24, 0, 0x80000009u, 0, 0, EE_PACKET, id, EE_CLIENT, sid };
    const int from = stub_out_n;
    iop_core_cmd((const u8 *)pkt, sizeof pkt);
    u32 w[12];
    for (int tries = 0; tries < 200 && find_end(from, id, 0x80000009u, w) < 0; tries++) run_us(500);
    if (find_end(from, id, 0x80000009u, w) < 0) {
        LOG("harness: bind %08x got no answer", sid);
        iop_core_dump_threads();
        int ours = 0;
        for (int i = 0; i < stub_n_sids; i++) ours |= stub_rpc_sids[i] == sid;
        printf("bind to %08x got no answer: %s (its calls are skipped)\n", sid, ours ? "FAILED" : "no loaded module registers it");
        if (n_failed_binds < 8) failed_binds[n_failed_binds++] = sid;
        if (ours) failed++;
        return NULL;
    }
    Bound *b = &bound[n_bound++];
    *b = (Bound){ sid, w[9], w[10] };
    LOG("harness: bound %08x -> server struct %08x, buffer %08x", sid, b->sd, b->buf);
    return b;
}

static int call(Bound *b, u32 fn, const u8 *data, u32 size, u32 recv_size, u32 *answer) {
    if (size) memcpy(iop_ram_ptr(b->buf), data, size);
    const u32 id = next_rpc_id++;
    u32 pkt[14] = { 0x38u | (size << 8), b->buf, 0x8000000Au, 0, 0, EE_PACKET, id, EE_CLIENT, fn, size, EE_RECV, recv_size, 1, b->sd };
    const int from = stub_out_n;
    memset(guest_ptr(EE_RECV), 0, 64);
    iop_core_cmd((const u8 *)pkt, sizeof pkt);
    int tries = 0;
    while (find_end(from, id, 0x8000000Au, NULL) < 0 && tries++ < 4000) run_us(500);   /* up to 2 s */
    if (find_end(from, id, 0x8000000Au, NULL) < 0) return -1;
    if (answer) memcpy(answer, guest_ptr(EE_RECV), 16);
    return tries;
}

int main(int argc, char **argv) {
    const char *home = getenv("HOME");
    char iso[1024];
    snprintf(iso, sizeof iso, "%s/.local/share/txr0-native/Tokyo Xtreme Racer - Zero (USA).iso", home);
    const char *eecap = NULL;
    const char *mods = "LIBSD,MODMIDI,MODHSYN,GNKSOUND", *capture = NULL, *wavp = NULL, *logp = NULL;
    const char *irx_dir = "IRX";
    u32 expect_sid = 0;
    int ee_sreg_idx = -1;                  /* --ff: the EE sets IOP sreg 31 = 0x5fd8c0, its receive ring [verified: */
    u32 ee_sreg_val = 0;                   /* fastfurious-native work/iopmain/SPEC.md, gen/f_001.c 0x1165a0] */
    double tail = 5.0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--ff")) {
            snprintf(iso, sizeof iso, "%s/.local/share/fastfurious-native/Fast and the Furious, The (USA).iso", home);
            mods = "LIBSD,IOPMAIN"; irx_dir = "MODULES"; expect_sid = 0x12345u;
            ee_sreg_idx = 31; ee_sreg_val = 0x005FD8C0u;
        }
        else if (!strcmp(argv[i], "--irx-dir") && i + 1 < argc) irx_dir = argv[++i];
        else if (!strcmp(argv[i], "--iso") && i + 1 < argc) snprintf(iso, sizeof iso, "%s", argv[++i]);
        else if (!strcmp(argv[i], "--modules") && i + 1 < argc) mods = argv[++i];
        else if (!strcmp(argv[i], "--capture") && i + 1 < argc) capture = argv[++i];
        else if (!strcmp(argv[i], "--wav") && i + 1 < argc) wavp = argv[++i];
        else if (!strcmp(argv[i], "--tail") && i + 1 < argc) tail = atof(argv[++i]);
        else if (!strcmp(argv[i], "--log") && i + 1 < argc) logp = argv[++i];
        else if (!strcmp(argv[i], "--eecap") && i + 1 < argc) eecap = argv[++i];
        else if (!strcmp(argv[i], "--alloc-base") && i + 1 < argc) stub_alloc_ptr = (u32)strtoul(argv[++i], NULL, 16);
    }
    if (logp) stub_log = fopen(logp, "w");
    if (wavp) setenv("PS2_SPU2_WAV", wavp, 1);
    if (eecap) stand_in = 0;
    if (cd_open(iso) != 0) { printf("the disc image is not on this PC: %s\n", iso); return 3; }

    /* 1. the modules, in the game's order */
    char list[256];
    snprintf(list, sizeof list, "%s", mods);
    printf("== modules\n");
    for (char *name = strtok(list, ","); name; name = strtok(NULL, ",")) {
        char path[128], disc_path[128];
        snprintf(disc_path, sizeof disc_path, "\\%s\\%s.IRX;1", irx_dir, name);
        snprintf(path, sizeof path, "cdrom0:%s", disc_path);
        u32 lsn, size;
        if (cd_find(disc_path, &lsn, &size) != 0) { printf("%s: not on the disc\n", name); failed++; continue; }
        u8 *irx = malloc((size + 2047) & ~2047u);
        cd_read(lsn, (size + 2047) / 2048, irx);
        const int id = iop_core_load(path, irx, size, "", 0);
        free(irx);
        const IopModule *m = id > 0 ? iop_module_at(id - 1) : NULL;
        printf("%-10s id %d, %u bytes at %08x, start %s, result %d\n", name, id, m ? m->size : 0, m ? m->base : 0,
               m && m->started ? "returned" : "did not return", m ? m->result : 0);
        if (m && !m->started && ee_sreg_idx >= 0) {
            /* the EE's SET_SREG after the load (IOPMAIN waits for it in its start routine) */
            u32 pkt[6] = { 24, 0, 0x80000001u, 0, (u32)ee_sreg_idx, ee_sreg_val };
            iop_core_cmd((const u8 *)pkt, sizeof pkt);
            run_us(100000);
            printf("%-10s after the EE's SET_SREG %d = %08x: start %s, result %d\n", name, ee_sreg_idx, ee_sreg_val,
                   m->started ? "returned" : "did not return", m->result);
        }
        if (!m || !m->started || (m->result & 3) == 1) { failed++; if (m && !m->started) iop_core_dump_threads(); }
    }
    run_us(100000);
    printf("== imports not provided (module, library, export, calls)\n");
    for (int i = 0; i < iop_missing_count(); i++) {
        const IopMissing *m = iop_missing_at(i);
        printf("%s %s #%u, called %u times\n", m->module, m->lib, m->index, m->calls);
    }
    if (!iop_missing_count()) printf("(none)\n");
    printf("== RPC servers registered\n");
    for (int i = 0; i < stub_n_sids; i++) printf("%08x\n", stub_rpc_sids[i]);
    if (expect_sid) {
        int got = 0;
        for (int i = 0; i < stub_n_sids; i++) got |= stub_rpc_sids[i] == expect_sid;
        if (!got) { printf("RPC server %08x not registered: FAILED\n", expect_sid); failed++; }
    }
    printf("== SIF command handlers added\n");
    for (int i = 0; i < stub_n_cids; i++) printf("%08x\n", stub_cmd_cids[i]);
    printf("IOP memory used up to %08x\n", iop_alloc(0));

    /* 2. replay */
    if (capture) {
        FILE *f = fopen(capture, "rb");
        if (!f) { printf("can't open %s\n", capture); return 2; }
        if (iop_alloc(0) > HEAP_FLOOR) { printf("modules reach past %08x: the captured heap blocks would overwrite them\n", HEAP_FLOOR); return 2; }
        u32 ncalls = 0, nfail = 0, nskipped = 0, ndiff = 0, maxtries = 0;
        u64 t0_us = stub_now_us, first_ms = (u64)-1;
        static u8 buf[0x200000];
        u32 h[7];
        while (fread(h, 4, 1, f) == 1) {
            if (h[0] == 0x444b4e47u) {                     /* GNKD */
                if (fread(h + 1, 4, 2, f) != 2 || h[2] > sizeof buf || fread(buf, 1, h[2], f) != h[2]) break;
                for (u32 i = 0; i < h[2]; i++) if (h[1] + i >= HEAP_FLOOR && h[1] + i < 0x200000) g_iop_ram[h[1] + i] = buf[i];
                ndiff++;
                continue;
            }
            if (h[0] != 0x434b4e47u || fread(h + 1, 4, 6, f) != 6 || h[3] > sizeof buf || fread(buf, 1, h[3], f) != h[3]) break;
            const u32 sid = h[1], fn = h[2], insize = h[3], outsize = h[4], ms = h[6];
            if (first_ms == (u64)-1) first_ms = ms;
            /* keep the game's timing between calls */
            const u64 due = t0_us + (ms - first_ms) * 1000ull;
            if (stub_now_us < due) run_us(due - stub_now_us);
            Bound *b = bind_sid(sid);
            if (!b) { nskipped++; continue; }
            u32 ans[4] = { 0 };
            const int tries = call(b, fn, buf, insize, outsize, ans);
            ncalls++;
            if (tries < 0) { nfail++; if (nfail < 10) LOG("harness: call %08x fn %u got no answer", sid, fn); }
            else if ((u32)tries > maxtries) maxtries = (u32)tries;
            if (fn != 10 && fn != 11) LOG("harness: %08x fn %u -> %08x %08x %08x %08x", sid, fn, ans[0], ans[1], ans[2], ans[3]);
        }
        fclose(f);
        run_us((u64)(tail * 1e6));
        printf("== replay: %u calls (%u unanswered, %u skipped, slowest answer %.1f ms), %u memory updates, %.1f s of IOP time\n",
               ncalls, nfail, nskipped, maxtries * 0.5, ndiff, (stub_now_us - t0_us) / 1e6);
        for (int i = 0; i < n_ee_binds; i++) printf("module bound to EE server %08x (stand-in answers)\n", ee_binds[i]);
        if (nfail) failed++;
    }

    /* 2b. replay of everything the EE gave the core in the game */
    if (eecap) {
        FILE *f = fopen(eecap, "rb");
        if (!f) { printf("can't open %s\n", eecap); return 2; }
        static u8 data[0x200000];
        u32 h[4], nw = 0, np = 0;
        u64 bytes = 0, t0 = 0, base = stub_now_us;
        int first = 1;
        while (fread(h, 4, 4, f) == 4 && h[3] <= sizeof data && fread(data, 1, h[3], f) == h[3]) {
            if (first) { t0 = h[1]; first = 0; }
            const u64 due = base + (h[1] - t0);
            if (stub_now_us < due) run_us(due - stub_now_us);
            if (h[0] == 0x574b4e47u) {                           /* GNKW */
                const u32 dst = h[2] & 0x1FFFFFu;
                const u32 n = dst + h[3] <= 0x200000 ? h[3] : 0x200000 - dst;
                memcpy(g_iop_ram + dst, data, n);
                nw++; bytes += n;
            } else if (h[0] == 0x504b4e47u) {                    /* GNKP */
                iop_core_cmd(data, h[3]);
                np++;
            }
        }
        fclose(f);
        run_us((u64)(tail * 1e6));
        printf("== EE replay: %u packets, %u memory writes (%llu bytes), %.1f s of IOP time\n", np, nw, (unsigned long long)bytes, (stub_now_us - base) / 1e6);
    }

    /* 3. the sound */
    const Spu2Stats *s = spu2_stats();
    const double rms = s->frames ? sqrt(s->sum_squares / (2.0 * (double)s->frames)) : 0;
    printf("== SPU2: %.2f s made, %llu key ons, %llu key offs, %llu bytes uploaded, peak %u (%.1f dBFS), RMS %.1f (%.1f dBFS)\n",
           s->frames / 48000.0, (unsigned long long)s->key_ons, (unsigned long long)s->key_offs, (unsigned long long)s->upload_bytes,
           s->peak, s->peak ? 20 * log10(s->peak / 32768.0) : -999.0, rms, rms > 0 ? 20 * log10(rms / 32768.0) : -999.0);
    spu2_close();
    printf("%s\n", failed ? "harness: FAILED" : "harness: ok");
    return failed ? 1 : 0;
}
