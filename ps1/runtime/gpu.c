/* PS1 layer: the GPU's command side (psx-spx "GPU"). Our own code.

   GP0 is parsed to command boundaries (polygons, lines and polylines, rectangles, fills, VRAM copies, CPU<->VRAM
   transfers, environment words) and counted per kind; drawing commands go to the software renderer (gpu_sw.c),
   VRAM writes (CPU->VRAM, fills, VRAM->VRAM copies) are done here, all into gpu_vram. The environment words
   E1-E6 keep the drawing state (gpu_env) and GPUSTAT's copy of it. GP1 keeps the display state (mode: dot clock
   for timer 0, interlace and PAL bits; display start and ranges; DMA direction; the "allow texture disable" bit)
   and GPUSTAT. GPUSTAT reports ready for commands, VRAM reads and DMA at all times (drawing finishes at once),
   and bit 31 alternates each field (interlace odd/even), which libgpu's VSync and DrawSync look at. GP1(0x10)
   answers the version queries (2 = the later GPU's draw area values, as on most consoles). */
#include "gpu.h"
#include "vk_ps1.h"

u16 gpu_vram[1024 * 512];
int gpu_renderer = GPU_SW;
static u16 *xfer_raw;                     /* a CPU->VRAM transfer's halfwords as sent (the Vulkan renderer applies the mask rules) */
GpuEnv gpu_env;

static u32 stat = 0x14802000;             /* after reset: display off, ready bits come from gpu_read */
static u32 fifo[16];
static int fifo_n, fifo_want;
/* polyline in progress: the last vertex and colour, the colour of the next vertex (shaded lines) */
static int poly_line, pl_have, pl_need_color, pl_x, pl_y;
static u32 pl_c, pl_next_c, pl_cmd;
static u32 read_latch, info_reply;
/* CPU->VRAM / VRAM->CPU transfer in progress */
static int xfer_dir;                      /* 0 none, 1 to VRAM, 2 from VRAM */
static u32 xfer_x, xfer_y, xfer_w, xfer_h, xfer_i, xfer_n;
static u32 disp_mode, disp_x, disp_y, dma_dir, field, disp_off = 1;
static u32 hr_x1 = 0x200, hr_x2 = 0x200 + 256 * 10, vr_y1 = 0x10, vr_y2 = 0x100;
static int allow_tex_disable;
static u32 env_e2, env_e3, env_e4, env_e5;

static u64 n_cmd[8], n_words, n_vram_up, n_vram_up_px, n_vram_down, n_fill, n_copy, n_gp1, n_irq;
static u64 n_frames_cmd;
static u64 n_disp_start;                 /* GP1(05) writes: a buffer swap each (the swap count) */                  /* commands this field (for the per-field log) */

static int cmd_words(u32 w) {
    const u32 op = w >> 24;
    switch (op >> 5) {
    case 1: {                                                     /* polygons */
        const int quad = (op >> 3) & 1, tex = (op >> 2) & 1, shade = (op >> 4) & 1, n = quad ? 4 : 3;
        return 1 + n + (tex ? n : 0) + (shade ? n - 1 : 0);
    }
    case 2: {                                                     /* lines */
        const int shade = (op >> 4) & 1;
        return (op & 8) ? -1 : (shade ? 4 : 3);
    }
    case 3: {                                                     /* rectangles */
        const int tex = (op >> 2) & 1, size = (op >> 3) & 3;
        return 2 + tex + (size == 0);
    }
    case 4: return 4;                                             /* VRAM -> VRAM */
    case 5: case 6: return 3;                                     /* CPU <-> VRAM */
    case 0: return op == 0x02 ? 3 : 1;
    default: return 1;                                            /* 0xe1-0xe6 and the unused 0xe0/0xe7+ */
    }
}

static inline void vram_put(u32 x, u32 y, u16 v) {
    const u32 i = (y & 511) * 1024 + (x & 1023);
    if (gpu_env.mask_check && (gpu_vram[i] & 0x8000)) return;    /* mask bit check */
    gpu_vram[i] = v | (gpu_env.mask_set ? 0x8000 : 0);
}

static void set_e1(u32 w) {
    gpu_env.tp_x = (w & 15) * 64;
    gpu_env.tp_y = ((w >> 4) & 1) * 256;
    gpu_env.abr = (w >> 5) & 3;
    gpu_env.depth = (w >> 7) & 3;
    gpu_env.dither = (w >> 9) & 1;
    gpu_env.flip_x = (w >> 12) & 1;
    gpu_env.flip_y = (w >> 13) & 1;
    stat = (stat & ~0x7ffu) | (w & 0x7ff);
    if (allow_tex_disable) stat = (stat & ~0x8000u) | ((w & 0x800) << 4);
    else stat &= ~0x8000u;                                        /* a write clears it unless allowed [ps1-tests gp0-e1] */
    gpu_env.tex_disable = (stat >> 15) & 1;
}

/* a textured polygon's texpage: bits 0-8 and (when allowed) 11; dither and draw-to-display stay E1's */
void gpu_sw_texpage(u32 tp) {
    stat = (stat & ~0x1ffu) | (tp & 0x1ff);
    if (allow_tex_disable) stat = (stat & ~0x8000u) | ((tp & 0x800) << 4);
    gpu_env.tp_x = (tp & 15) * 64;
    gpu_env.tp_y = ((tp >> 4) & 1) * 256;
    gpu_env.abr = (tp >> 5) & 3;
    gpu_env.depth = (tp >> 7) & 3;
    gpu_env.tex_disable = (stat >> 15) & 1;
}

static void env_reset(void) {
    memset(&gpu_env, 0, sizeof gpu_env);
    set_e1(0);
    env_e2 = env_e3 = env_e4 = env_e5 = 0;
}

static void line(int x0, int y0, u32 c0, int x1, int y1, u32 c1, int g, int semi);

static void command(void) {
    const u32 w = fifo[0], op = w >> 24;
    n_cmd[op >> 5]++;
    n_frames_cmd++;
    switch (op >> 5) {
    case 0:
        if (op == 0x02) {                                         /* fill rectangle (no mask, no draw area) */
            const u32 c = w & 0xffffff;
            const u16 v = (u16)(((c >> 3) & 0x1f) | (((c >> 11) & 0x1f) << 5) | (((c >> 19) & 0x1f) << 10));
            const u32 x0 = fifo[1] & 0x3f0, y0 = (fifo[1] >> 16) & 0x1ff;
            const u32 ww = ((fifo[2] & 0x3ff) + 15) & ~15u, hh = (fifo[2] >> 16) & 0x1ff;
            for (u32 y = 0; y < hh; y++) for (u32 x = 0; x < ww; x++) gpu_vram[((y0 + y) & 511) * 1024 + ((x0 + x) & 1023)] = v;
            if (gpu_renderer & GPU_VK) gpu_vk_fill(x0, y0, ww, hh, v);
            n_fill++;
        } else if (op == 0x1f) {
            stat |= 0x01000000;
            irq_raise(IRQ_GPU);
            n_irq++;
        }
        break;
    case 1:
        if (gpu_renderer & GPU_SW) gpu_sw_polygon(fifo);
        if (gpu_renderer & GPU_VK) gpu_vk_polygon(fifo);
        break;
    case 2: {
        const int g = (op >> 4) & 1;
        const u32 c1 = g ? fifo[2] & 0xffffff : w & 0xffffff;
        const u32 v1 = g ? fifo[3] : fifo[2];
        line(gpu_sx11(fifo[1]) + gpu_env.off_x, gpu_sx11(fifo[1] >> 16) + gpu_env.off_y, w & 0xffffff,
             gpu_sx11(v1) + gpu_env.off_x, gpu_sx11(v1 >> 16) + gpu_env.off_y, c1, g, (op >> 1) & 1);
        break;
    }
    case 3:
        if (gpu_renderer & GPU_SW) gpu_sw_rect(fifo);
        if (gpu_renderer & GPU_VK) gpu_vk_rect(fifo);
        break;
    case 4: {                                                     /* VRAM -> VRAM */
        const u32 sx = fifo[1] & 0x3ff, sy = (fifo[1] >> 16) & 0x1ff, dx = fifo[2] & 0x3ff, dy = (fifo[2] >> 16) & 0x1ff;
        u32 ww = fifo[3] & 0x3ff, hh = (fifo[3] >> 16) & 0x1ff;
        if (!ww) ww = 0x400;
        if (!hh) hh = 0x200;
        for (u32 y = 0; y < hh; y++) for (u32 x = 0; x < ww; x++)
            vram_put(dx + x, dy + y, gpu_vram[((sy + y) & 511) * 1024 + ((sx + x) & 1023)]);
        if (gpu_renderer & GPU_VK) gpu_vk_copy(sx, sy, dx, dy, ww, hh);
        n_copy++;
        break;
    }
    case 5: case 6:
        xfer_x = fifo[1] & 0x3ff; xfer_y = (fifo[1] >> 16) & 0x1ff;
        xfer_w = ((fifo[2] & 0xffff) - 1) & 0x3ff; xfer_w++;
        xfer_h = (((fifo[2] >> 16) - 1) & 0x1ff) + 1;
        xfer_i = 0;
        xfer_n = xfer_w * xfer_h;
        xfer_dir = (op >> 5) == 5 ? 1 : 2;
        if (xfer_dir == 1) { n_vram_up++; n_vram_up_px += xfer_n; }
        else {
            n_vram_down++; stat |= 0x08000000;
            if (gpu_renderer == GPU_VK) {                     /* the picture lives on the GPU: bring the area back first */
                u16 *t = malloc(xfer_n * 2);
                gpu_vk_read(xfer_x, xfer_y, xfer_w, xfer_h, t);
                for (u32 i = 0; i < xfer_n; i++) gpu_vram[((xfer_y + i / xfer_w) & 511) * 1024 + ((xfer_x + i % xfer_w) & 1023)] = t[i];
                free(t);
            }
        }
        break;
    case 7:
        switch (op) {
        case 0xe1: set_e1(w); break;
        case 0xe2:
            env_e2 = w;
            gpu_env.tw_mask_x = w & 31; gpu_env.tw_mask_y = (w >> 5) & 31;
            gpu_env.tw_off_x = (w >> 10) & 31; gpu_env.tw_off_y = (w >> 15) & 31;
            break;
        case 0xe3: env_e3 = w; gpu_env.clip_x0 = (int)(w & 0x3ff); gpu_env.clip_y0 = (int)((w >> 10) & 0x3ff); break;
        case 0xe4: env_e4 = w; gpu_env.clip_x1 = (int)(w & 0x3ff); gpu_env.clip_y1 = (int)((w >> 10) & 0x3ff); break;
        case 0xe5: env_e5 = w; gpu_env.off_x = gpu_sx11(w); gpu_env.off_y = gpu_sx11(w >> 11); break;
        case 0xe6:
            gpu_env.mask_set = w & 1; gpu_env.mask_check = (w >> 1) & 1;
            stat = (stat & ~0x1800u) | ((w & 3) << 11);
            break;
        }
        break;
    default: break;
    }
}

static void to_vram(u32 w) {
    if ((gpu_renderer & GPU_VK) && !xfer_raw) xfer_raw = malloc(1024 * 512 * 2);
    for (int k = 0; k < 2 && xfer_i < xfer_n; k++, xfer_i++) {
        if (xfer_raw) xfer_raw[xfer_i] = (u16)(w >> (16 * k));
        vram_put(xfer_x + xfer_i % xfer_w, xfer_y + xfer_i / xfer_w, (u16)(w >> (16 * k)));
    }
    if (xfer_i >= xfer_n) {
        xfer_dir = 0;
        if (gpu_renderer & GPU_VK) gpu_vk_upload(xfer_x, xfer_y, xfer_w, xfer_h, xfer_raw);
    }
}

/* a line segment to the renderers */
static void line(int x0, int y0, u32 c0, int x1, int y1, u32 c1, int g, int semi) {
    if (gpu_renderer & GPU_SW) gpu_sw_line(x0, y0, c0, x1, y1, c1, g, semi);
    if (gpu_renderer & GPU_VK) gpu_vk_line(x0, y0, c0, x1, y1, c1, g, semi);
}

/* polyline words after the command: [colour] vertex, ..., ended by a 0x5xxx5xxx word */
static void polyline_word(u32 w) {
    const int g = (pl_cmd >> 28) & 1;
    /* only the first word of a vertex can end the line (its colour when shaded), and only once two vertices are in */
    if ((w & 0xf000f000u) == 0x50005000u && pl_have >= 2 && pl_need_color == g) { poly_line = 0; n_cmd[2]++; n_frames_cmd++; return; }
    if (g && pl_need_color) { pl_next_c = w & 0xffffff; pl_need_color = 0; return; }
    const int x = gpu_sx11(w) + gpu_env.off_x, y = gpu_sx11(w >> 16) + gpu_env.off_y;
    const u32 c = g ? pl_next_c : pl_cmd & 0xffffff;
    if (pl_have) line(pl_x, pl_y, pl_c, x, y, c, g, (pl_cmd >> 25) & 1);
    pl_x = x; pl_y = y; pl_c = c; if (pl_have < 2) pl_have++;
    pl_need_color = g;
}

void gpu_gp0(u32 w) {
    n_words++;
    if (xfer_dir == 1) { to_vram(w); return; }
    if (poly_line) { polyline_word(w); return; }
    if (!fifo_n) {
        fifo_want = cmd_words(w);
        if (fifo_want < 0) {
            pl_cmd = w; pl_have = 0; pl_need_color = 0; pl_next_c = w & 0xffffff; poly_line = 1;
            return;
        }
    }
    fifo[fifo_n++] = w;
    if (fifo_n >= fifo_want) { fifo_n = 0; command(); }
}

void gpu_gp1(u32 w) {
    n_gp1++;
    const u32 op = (w >> 24) & 0x3f;
    switch (op) {
    case 0x00:
        stat = 0x14802000; fifo_n = 0; poly_line = 0; xfer_dir = 0; disp_mode = 0; disp_off = 1;
        dma_dir = 0; disp_x = disp_y = 0; allow_tex_disable = 0;
        hr_x1 = 0x200; hr_x2 = 0x200 + 256 * 10; vr_y1 = 0x10; vr_y2 = 0x100;
        env_reset();
        break;
    case 0x01: fifo_n = 0; poly_line = 0; xfer_dir = 0; break;
    case 0x02: stat &= ~0x01000000u; break;
    case 0x03: disp_off = w & 1; stat = (stat & ~0x00800000u) | ((w & 1) << 23); break;
    case 0x04: dma_dir = w & 3; stat = (stat & ~0x60000000u) | (dma_dir << 29); break;
    case 0x05: disp_x = w & 0x3fe; disp_y = (w >> 10) & 0x1ff; n_disp_start++; PROF_ADD(ps1_prof_disp_starts, 1); break;
    case 0x06: hr_x1 = w & 0xfff; hr_x2 = (w >> 12) & 0xfff; break;
    case 0x07: vr_y1 = w & 0x3ff; vr_y2 = (w >> 10) & 0x3ff; break;
    case 0x08:
        disp_mode = w & 0xff;
        stat = (stat & ~0x007f4000u) | ((w & 0x3f) << 17) | ((w & 0x40) << 10) | ((w & 0x80) << 7);
        break;
    case 0x09: allow_tex_disable = w & 1; break;
    case 0x10: case 0x11: case 0x12: case 0x13: case 0x14: case 0x15: case 0x16: case 0x17:
    case 0x18: case 0x19: case 0x1a: case 0x1b: case 0x1c: case 0x1d: case 0x1e: case 0x1f:
        switch (w & 7) {
        case 2: info_reply = env_e2 & 0xfffff; break;
        case 3: info_reply = env_e3 & 0xfffff; break;
        case 4: info_reply = env_e4 & 0xfffff; break;
        case 5: info_reply = env_e5 & 0x3fffff; break;
        case 7: info_reply = 2; break;
        default: break;
        }
        read_latch = info_reply;
        break;
    }
}

u32 gpu_dma_read(void) {
    if (xfer_dir != 2) return read_latch;
    u32 v = 0;
    for (int k = 0; k < 2 && xfer_i < xfer_n; k++, xfer_i++)
        v |= (u32)gpu_vram[((xfer_y + xfer_i / xfer_w) & 511) * 1024 + ((xfer_x + xfer_i % xfer_w) & 1023)] << (16 * k);
    if (xfer_i >= xfer_n) { xfer_dir = 0; stat &= ~0x08000000u; }
    return read_latch = v;
}

u32 gpu_read(u32 a) {
    if (a == 0x1f801810) return gpu_dma_read();
    u32 s = stat | 0x14000000u;                                   /* ready for a command and for DMA blocks */
    if (xfer_dir == 2) s |= 0x08000000u;
    /* DMA request bit 25 by direction: 1 = FIFO not full, 2 = ready for blocks, 3 = ready to send VRAM */
    s &= ~0x02000000u;
    if (dma_dir == 1 || dma_dir == 2) s |= 0x02000000u;
    else if (dma_dir == 3 && xfer_dir == 2) s |= 0x02000000u;
    s = (s & ~0x80000000u) | (field ? 0x80000000u : 0);
    return s;
}

void gpu_write(u32 a, u32 v) { if (a == 0x1f801810) gpu_gp0(v); else gpu_gp1(v); }

void gpu_vblank(void) {
    field ^= 1;
    stat = (stat & ~0x2000u) | (field ? 0x2000u : 0);
    if (ps1_verbose > 1) ps1_logf("gpu: field %d: %llu commands\n", ps1_frames, (unsigned long long)n_frames_cmd);
    n_frames_cmd = 0;
}

static int dot_div(void) {
    static const int div[4] = { 10, 8, 5, 4 };
    return (disp_mode & 0x40) ? 7 : div[disp_mode & 3];
}

/* CPU cycles per dot: the dot clock is 53.693175 MHz / {10, 8, 5, 4, 7} for widths 256/320/512/640/368 */
int gpu_pal(void) { return (disp_mode >> 3) & 1; }
double gpu_cycles_per_dot(void) { return PS1_CPU_HZ / ((gpu_pal() ? 53203425.0 : 53693175.0) / dot_div()); }

/* the picture: width from the horizontal range in dots ((x2 - x1) / divider + 2, rounded down to 4 as psx-spx),
   height from the vertical range (doubled in 480-line interlace) */
void gpu_display(GpuDisplay *d) {
    static const int widths[4] = { 256, 320, 512, 640 };
    const int mode_w = (disp_mode & 0x40) ? 368 : widths[disp_mode & 3];
    int w = (((int)hr_x2 - (int)hr_x1) / dot_div() + 2) & ~3;
    if (w <= 16 || w > mode_w) w = mode_w;
    int h = (int)vr_y2 - (int)vr_y1;
    const int pal = (disp_mode >> 3) & 1, lace = (disp_mode & 0x24) == 0x24;
    if (h <= 0 || h > (pal ? 288 : 240)) h = pal ? 256 : 240;
    if (lace) h *= 2;
    d->x = (int)disp_x; d->y = (int)disp_y; d->w = w; d->h = h;
    d->depth24 = (disp_mode >> 4) & 1;
    d->enabled = !disp_off;
    d->interlaced = (disp_mode >> 5) & 1;
    d->pal = pal;
}

/* changes whenever the game draws, fills, uploads or swaps (the hang watch) */
u64 gpu_progress(void) { return n_cmd[1] + n_cmd[2] + n_cmd[3] + n_fill + n_copy + n_vram_up + n_disp_start; }
void gpu_stats(FILE *f) {
    fprintf(f, "gpu: %llu GP0 words; polygons %llu, lines %llu, rectangles %llu, env/misc %llu+%llu; fills %llu, "
               "VRAM->VRAM %llu, CPU->VRAM %llu (%llu pixels), VRAM->CPU %llu; GP1 %llu (display starts %llu), GPU IRQs %llu; %llu pixels drawn; "
               "display %u,%u mode %02x%s\n",
            (unsigned long long)n_words, (unsigned long long)n_cmd[1], (unsigned long long)n_cmd[2], (unsigned long long)n_cmd[3],
            (unsigned long long)n_cmd[7], (unsigned long long)n_cmd[0], (unsigned long long)n_fill, (unsigned long long)n_copy,
            (unsigned long long)n_vram_up, (unsigned long long)n_vram_up_px, (unsigned long long)n_vram_down,
            (unsigned long long)n_gp1, (unsigned long long)n_disp_start, (unsigned long long)n_irq, (unsigned long long)gpu_sw_pixels, disp_x, disp_y, disp_mode,
            disp_off ? " (off)" : "");
}
