#version 450
#extension GL_GOOGLE_include_directive : require
// PS1 layer, Vulkan renderer: the display area as the picture (RGBA8, the render scale times the display size).
// pc.a = display x, y (VRAM), width, height (native); pc.vram.y: 24-bit. 15-bit pixels are read at the render scale
// (the upscaled picture), 24-bit ones as bytes from the native halfwords (MDEC movies).
#include "ps1_common.glsl"
layout(location = 0) in vec2 v_dummy;
layout(location = 0) out vec4 o_col;
void main() {
    int s = pc.vram.x;
    ivec2 p = ivec2(gl_FragCoord.xy);
    if (pc.vram.y == 0) {
        ivec2 q = ivec2(pc.a.x * s + p.x, pc.a.y * s + p.y);
        q = ivec2(q.x % (1024 * s), q.y % (512 * s));
        vec4 c = texelFetch(vram_img, q, 0);
        uvec3 v = uvec3(round(c.rgb * 31.0));
        vec3 rgb = vec3((v << 3) | (v >> 2)) / 255.0;     // c << 3 | c >> 2, as video.c's picture
        o_col = vec4(rgb.b, rgb.g, rgb.r, 1.0);
    } else {
        ivec2 n = p / s;
        int bo = pc.a.x * 2 + n.x * 3;
        int y = pc.a.y + n.y;
        uint b[3];
        for (int i = 0; i < 3; i++) {
            int o = (bo + i) % 2048;
            uint h = vram_at(ivec2(o >> 1, y));
            b[i] = (o & 1) != 0 ? (h >> 8) : (h & 255u);
        }
        o_col = vec4(vec3(b[0], b[1], b[2]) / 255.0, 1.0);
    }
}
