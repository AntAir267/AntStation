/* GS local memory on the GPU (gs_vk.c): the 4 MB as 1M words in the PS2's own swizzled layout, so
   every format, CLUT load, local copy and render-to-texture works as on hardware. A port of
   gs_mem.c's read/write_pixel; the swizzle tables come from gs_mem.c (gs_swizzle_tables). Pixels
   narrower than 32 bits share words, so they are written with atomicAnd/atomicOr on their own bits
   (two pixels of one word are never the same invocation's, and never overlap). */
#extension GL_ARB_gpu_shader_int64 : require

layout(std430, set = 0, binding = 0) coherent buffer Mem { uint mem[]; };
layout(std430, set = 0, binding = 1) readonly buffer Swz { uint swz[]; };
layout(std430, set = 0, binding = 2) coherent buffer Clut { uint clut[]; };   /* 512 x 16 bits, CLUT_VERS times (gs_vk.c) */

#define OFF32 0u
#define OFFZ32 2048u
#define OFF16 4096u
#define OFF16S 8192u
#define OFFZ16 12288u
#define OFFZ16S 16384u
#define OFF8 20480u
#define OFF4 28672u

#define PSMCT32 0x00u
#define PSMCT24 0x01u
#define PSMCT16 0x02u
#define PSMCT16S 0x0Au
#define PSMT8 0x13u
#define PSMT4 0x14u
#define PSMT8H 0x1Bu
#define PSMT4HL 0x24u
#define PSMT4HH 0x2Cu
#define PSMZ32 0x30u
#define PSMZ24 0x31u
#define PSMZ16 0x32u
#define PSMZ16S 0x3Au

uint page_address(uint bp, uint bw, uint x, uint y, uint pw, uint ph) {
    uint per_row = bw * 64u / pw;
    if (per_row == 0u) per_row = 1u;
    return bp * 256u + ((x / pw) + (y / ph) * per_row) * 8192u;
}
uint wrapa(uint a) { return a & 0x3fffffu; }
/* The snapshot: a triangle that reads only what it hasn't drawn over yet takes its texels from a copy of GS memory made
   just before it (gs_vk.c gsvk_draw_waves). A shader that can draw so defines SNAPSHOT, true when it does; frame and Z
   are read from GS memory itself all the same. */
#ifdef SNAPSHOT
layout(std430, set = 0, binding = 7) readonly buffer Snap { uint snap[]; };
bool in_texel = false;
uint word(uint i) { return SNAPSHOT && in_texel ? snap[i] : mem[i]; }
#else
#define word(i) mem[i]
#endif
uint get32(uint a) { return word(wrapa(a) >> 2); }
uint get16(uint a) { a = wrapa(a); return (word(a >> 2) >> ((a & 2u) * 8u)) & 0xffffu; }
uint get8(uint a) { a = wrapa(a); return (word(a >> 2) >> ((a & 3u) * 8u)) & 0xffu; }
void put_bits(uint a, uint mask, uint v) {       /* a: any byte of the word; mask/v in the word's bits */
    uint w = wrapa(a) >> 2;
    if (mask == 0xffffffffu) { mem[w] = v; return; }
    atomicAnd(mem[w], ~mask);
    atomicOr(mem[w], v & mask);
}

uint addr32(uint bp, uint bw, uint x, uint y, uint tab) { return page_address(bp, bw, x, y, 64u, 32u) + swz[tab + (y & 31u) * 64u + (x & 63u)]; }
uint addr16(uint bp, uint bw, uint x, uint y, uint tab) { return page_address(bp, bw, x, y, 64u, 64u) + swz[tab + (y & 63u) * 64u + (x & 63u)]; }

uint read_pixel(uint psm, uint bp, uint bw, uint x, uint y) {
    switch (psm) {
    case PSMCT32: return get32(addr32(bp, bw, x, y, OFF32));
    case PSMCT24: return get32(addr32(bp, bw, x, y, OFF32)) & 0xffffffu;
    case PSMZ32: return get32(addr32(bp, bw, x, y, OFFZ32));
    case PSMZ24: return get32(addr32(bp, bw, x, y, OFFZ32)) & 0xffffffu;
    case PSMCT16: return get16(addr16(bp, bw, x, y, OFF16));
    case PSMCT16S: return get16(addr16(bp, bw, x, y, OFF16S));
    case PSMZ16: return get16(addr16(bp, bw, x, y, OFFZ16));
    case PSMZ16S: return get16(addr16(bp, bw, x, y, OFFZ16S));
    case PSMT8: return get8(page_address(bp, bw, x, y, 128u, 64u) + swz[OFF8 + (y & 63u) * 128u + (x & 127u)]);
    case PSMT4: {
        uint n = swz[OFF4 + (y & 127u) * 128u + (x & 127u)];
        uint b = get8(page_address(bp, bw, x, y, 128u, 128u) + n / 2u);
        return (n & 1u) != 0u ? b >> 4 : b & 15u;
    }
    case PSMT8H: return get32(addr32(bp, bw, x, y, OFF32)) >> 24;
    case PSMT4HL: return (get32(addr32(bp, bw, x, y, OFF32)) >> 24) & 15u;
    case PSMT4HH: return get32(addr32(bp, bw, x, y, OFF32)) >> 28;
    default: return get32(addr32(bp, bw, x, y, OFF32));
    }
}
#ifdef SNAPSHOT
uint read_texel(uint psm, uint bp, uint bw, uint x, uint y) {
    in_texel = true;
    uint v = read_pixel(psm, bp, bw, x, y);
    in_texel = false;
    return v;
}
#else
#define read_texel read_pixel
#endif

void put16a(uint a, uint v) { a = wrapa(a); uint sh = (a & 2u) * 8u; put_bits(a, 0xffffu << sh, (v & 0xffffu) << sh); }
void put8a(uint a, uint v) { a = wrapa(a); uint sh = (a & 3u) * 8u; put_bits(a, 0xffu << sh, (v & 0xffu) << sh); }

void write_pixel(uint psm, uint bp, uint bw, uint x, uint y, uint v) {
    switch (psm) {
    case PSMCT32: put_bits(addr32(bp, bw, x, y, OFF32), 0xffffffffu, v); break;
    case PSMZ32: put_bits(addr32(bp, bw, x, y, OFFZ32), 0xffffffffu, v); break;
    case PSMCT24: put_bits(addr32(bp, bw, x, y, OFF32), 0xffffffu, v); break;
    case PSMZ24: put_bits(addr32(bp, bw, x, y, OFFZ32), 0xffffffu, v); break;
    case PSMCT16: put16a(addr16(bp, bw, x, y, OFF16), v); break;
    case PSMCT16S: put16a(addr16(bp, bw, x, y, OFF16S), v); break;
    case PSMZ16: put16a(addr16(bp, bw, x, y, OFFZ16), v); break;
    case PSMZ16S: put16a(addr16(bp, bw, x, y, OFFZ16S), v); break;
    case PSMT8: put8a(page_address(bp, bw, x, y, 128u, 64u) + swz[OFF8 + (y & 63u) * 128u + (x & 127u)], v); break;
    case PSMT4: {
        uint n = swz[OFF4 + (y & 127u) * 128u + (x & 127u)];
        uint a = wrapa(page_address(bp, bw, x, y, 128u, 128u) + n / 2u);
        uint sh = (a & 3u) * 8u + ((n & 1u) != 0u ? 4u : 0u);
        put_bits(a, 0xfu << sh, (v & 15u) << sh);
        break;
    }
    case PSMT8H: put_bits(addr32(bp, bw, x, y, OFF32), 0xff000000u, v << 24); break;
    case PSMT4HL: put_bits(addr32(bp, bw, x, y, OFF32), 0x0f000000u, (v & 15u) << 24); break;
    case PSMT4HH: put_bits(addr32(bp, bw, x, y, OFF32), 0xf0000000u, (v & 15u) << 28); break;
    default: put_bits(addr32(bp, bw, x, y, OFF32), 0xffffffffu, v); break;
    }
}

uint clut_color(uint ver, uint cpsm, uint index) {        /* gs_mem.c gs_clut_color: 512 x 16 bits; ver: which CLUT of the ring */
    uint at = ver * 256u;
    if (cpsm == PSMCT32 || cpsm == PSMCT24) {
        uint i = index & 255u;
        uint lo = (clut[at + (i >> 1)] >> ((i & 1u) * 16u)) & 0xffffu;
        uint j = 256u + i;
        uint hi = (clut[at + (j >> 1)] >> ((j & 1u) * 16u)) & 0xffffu;
        return lo | (hi << 16);
    }
    uint k = index & 511u;
    return (clut[at + (k >> 1)] >> ((k & 1u) * 16u)) & 0xffffu;
}
