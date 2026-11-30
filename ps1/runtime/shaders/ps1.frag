#version 450
#extension GL_GOOGLE_include_directive : require
// PS1 layer, Vulkan renderer: one pixel of a polygon, rectangle or line, written from psx-spx's rules as gpu_sw.c
// (the reference) does them: texel fetch through the texture window (4/8-bit through the CLUT, 15-bit direct, texel 0
// transparent), modulation (texel * colour >> 4 in 8 bits), dithering (the 4x4 table at the console pixel), the
// 5-bit colour, then semi-transparency by the blend unit with a second source (dual-source blending):
//   out0 = what is added, out1 = the factor on what is there:  opaque F + 0B;  B/2+F/2 as (F >> 1) + B x 15/31 or 16/31;
//   B+F as F + B;  B+F/4 as (F >> 2) + B;  B-F in the reverse-subtract pipeline (opaque pixels of such a primitive are
//   drawn in a pass of their own). Every sum is whole or a non-tie, so the blend's rounding gives the console's
//   truncated value under round-to-nearest. Where the start-up probe finds B/2+F/2 still wrong (NVIDIA), it is done
//   here from the read copy instead (F_DSTREAD; gpu_vk.c brings the area up to date first).
// Alpha is bit 15 (the texel's semi-transparency bit or the set-mask bit); the depth buffer keeps the same bit for the
// mask check (depth bounds 0..0.5 in the pipelines that check it).
#include "ps1_common.glsl"
layout(location = 0) in vec2 v_uv;
layout(location = 1) noperspective in vec3 v_col;
layout(location = 2) flat in uint v_tex;
layout(location = 3) flat in uint v_flags;
layout(location = 4) flat in uint v_twin;
layout(location = 5) flat in uvec3 v_pl[5];
layout(location = 0, index = 0) out vec4 o_col;
layout(location = 0, index = 1) out vec4 o_fac;

// LATE (specialization constant 0): the late layer (ps1_vk_game.h PS1_DRAW_LATE) drawn into the RGBA8 picture: pc.b.xy
// is the display area's VRAM position (console pixels are VRAM positions, for the planes and dithering), the output
// in RGBA order
layout(constant_id = 0) const bool LATE = false;
const int dtab[16] = int[16](-4, 0, -3, 1, 2, -2, 3, -1, -3, 1, -4, 0, 3, -1, 2, -2);
const uint F_TEX = 1u, F_RAW = 2u, F_SEMI = 4u, F_DITHER = 32u, F_MASKSET = 64u, F_PLANE = 512u, F_GOURAUD = 1024u, F_RECT = 2048u, F_FLIPX = 4096u, F_FLIPY = 8192u, F_DSTREAD = 16384u;
// gpu_sw.c's plane value at the console pixel: (start + d/dx * x + d/dy * y) >> 24, in 32-bit wrap-around
uint plane(int k, ivec2 p) { return (v_pl[k].x + v_pl[k].y * uint(p.x) + v_pl[k].z * uint(p.y)) >> 24; }

uint texel(uint u, uint v) {
    u &= 255u; v &= 255u;
    uint mx = v_twin & 31u, my = (v_twin >> 5) & 31u, ox = (v_twin >> 10) & 31u, oy = (v_twin >> 15) & 31u;
    u = (u & ~(mx * 8u)) | ((ox & mx) * 8u);
    v = (v & ~(my * 8u)) | ((oy & my) * 8u);
    int tpx = int((v_tex >> 16) & 15u) * 64, tpy = int((v_tex >> 20) & 1u) * 256;
    uint depth = (v_tex >> 21) & 3u, clut = v_tex & 0xffffu;
    ivec2 cl = ivec2(int(clut & 0x3fu) * 16, int((clut >> 6) & 511u));
    if (depth == 0u) {
        uint w = vram_at(ivec2(tpx + int(u >> 2), tpy + int(v)));
        return vram_at(cl + ivec2(int((w >> ((u & 3u) * 4u)) & 15u), 0));
    }
    if (depth == 1u) {
        uint w = vram_at(ivec2(tpx + int(u >> 1), tpy + int(v)));
        return vram_at(cl + ivec2(int((w >> ((u & 1u) * 8u)) & 255u), 0));
    }
    return vram_at(ivec2(tpx + int(u), tpy + int(v)));
}

void main() {
    ivec2 pix = ivec2(floor(gl_FragCoord.xy / float(pc.vram.x)));
    if (LATE) pix += pc.b.xy;
    uint fl = v_flags;
    int k = (fl & F_DITHER) != 0u ? dtab[(pix.y & 3) * 4 + (pix.x & 3)] : 0;
    bool exact = (fl & F_PLANE) != 0u;
    // triangles round their planes (+1/2, as gpu_sw.c starts them); rectangles step whole texels from the corner, so
    // above scale 1 the sub-samples inside a console pixel stay on its texel
    float bias = (fl & F_RECT) != 0u ? 0.5 / float(pc.vram.x) : 0.5;
    ivec3 c = ivec3(floor(v_col + 0.5));
    if (exact && (fl & F_GOURAUD) != 0u) c = ivec3(int(plane(0, pix)), int(plane(1, pix)), int(plane(2, pix)));
    ivec3 o;
    bool stp = false;
    bool tex = (fl & F_TEX) != 0u;
    if (tex) {
        // a flipped rectangle's texels run backwards: ceil from just below each texel's start
        vec2 f = vec2((fl & F_FLIPX) != 0u ? ceil(v_uv.x - bias) : floor(v_uv.x + bias),
                      (fl & F_FLIPY) != 0u ? ceil(v_uv.y - bias) : floor(v_uv.y + bias));
        uvec2 uv = exact ? uvec2(plane(3, pix), plane(4, pix)) : uvec2(ivec2(f));
        uint t = texel(uv.x, uv.y);
        if (t == 0u) discard;
        stp = (t >> 15) != 0u;
        ivec3 t5 = ivec3(int(t & 31u), int((t >> 5) & 31u), int((t >> 10) & 31u));
        if ((fl & F_RAW) != 0u) o = t5;
        else o = clamp(((t5 * c) >> 4) + k, 0, 255) >> 3;
    } else {
        o = clamp(c + k, 0, 255) >> 3;
    }
    bool semi = (fl & F_SEMI) != 0u && (!tex || stp);
    uint pass = (fl >> 7) & 3u;
    if ((pass == 1u && semi) || (pass == 2u && !semi)) discard;
    vec3 F = vec3(o.bgr) / 31.0;            // in the image's channel order
    vec3 src = F;
    float d = 0.0;
    vec3 fac = vec3(-1.0);
    if (semi) {
        uint abr = (fl >> 3) & 3u;
        if (abr == 0u && (fl & F_DSTREAD) != 0u) {
            // the blend in the shader (GPUs whose blend unit rounds otherwise): B from the read copy, at this sample
            vec4 bc = texelFetch(vram_img, ivec2(gl_FragCoord.xy), 0);
            ivec3 b5 = ivec3(round(bc.rgb * 31.0));
            src = vec3((o.bgr + b5) >> 1) / 31.0;
            fac = vec3(0.0);
        }
        else if (abr == 0u) {
            // (B + F) >> 1 as (F >> 1) + B * 15/31 (F even) or 16/31 (F odd): the factor carries F's lost half, every
            // sum is at least 1/62 from a tie, and the factors are exact even where the blend unit keeps 5 bits
            ivec3 f = o.bgr;
            src = vec3(f >> 1) / 31.0;
            fac = mix(vec3(15.0 / 31.0), vec3(16.0 / 31.0), vec3(f & 1));
        }
        else if (abr == 3u) { src = vec3(o.bgr >> 2) / 31.0; d = 1.0; }   // F/4 truncated first: B + it is exact
        else d = 1.0;
    }
    bool bit15 = stp || (fl & F_MASKSET) != 0u;
    o_col = vec4(src, bit15 ? 1.0 : 0.0);
    o_fac = fac.x >= 0.0 ? vec4(fac, 0.0) : vec4(d, d, d, 0.0);
    if (LATE) { o_col.rgb = o_col.bgr; o_fac.rgb = o_fac.bgr; }
    gl_FragDepth = bit15 ? 1.0 : 0.0;
}
