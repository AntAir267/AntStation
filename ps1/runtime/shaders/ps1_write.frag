#version 450
#extension GL_GOOGLE_include_directive : require
// PS1 layer, Vulkan renderer: VRAM writes that keep the mask rules (CPU->VRAM uploads, VRAM->VRAM copies). The quad
// covers the destination; each pixel finds its source: an upload's halfword in the upload buffer, or a copy's in the
// VRAM read image. pc.a = dst x, y (native), src x, y (copy) or row length, buffer offset (upload); pc.vram.y: bit 0 copy (else
// upload), bit 1 the set-mask bit. Bit 15 goes to alpha and depth (the mask check: depth bounds, as ps1.frag).
#include "ps1_common.glsl"
layout(set = 0, binding = 1) uniform usamplerBuffer up;
layout(location = 0) in vec2 v_dummy;
layout(location = 0) out vec4 o_col;
void main() {
    ivec2 pix = ivec2(floor(gl_FragCoord.xy / float(pc.vram.x)));
    ivec2 rel = ivec2((pix.x - pc.a.x) & 1023, (pix.y - pc.a.y) & 511);
    uint h;
    if ((pc.vram.y & 1) == 0) h = texelFetch(up, pc.a.w + rel.y * pc.a.z + rel.x).r;
    else h = vram_at(ivec2(pc.a.z, pc.a.w) + rel);
    if ((pc.vram.y & 2) != 0) h |= 0x8000u;
    o_col = to_img(h);
    gl_FragDepth = (h >> 15) != 0u ? 1.0 : 0.0;
}
