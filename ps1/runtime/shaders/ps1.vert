#version 450
// PS1 layer, Vulkan renderer: polygons, rectangles and line pixels. Positions are VRAM coordinates already shifted by
// half a pixel (gpu_vk.c), so the hardware's sample at a pixel's centre sees the console's integer position.
// w: 1, or the vertex's depth (the precision option's perspective-correct texturing). At render scale 1 without the
// precision option each triangle also carries gpu_sw.c's fixed-point planes, so colours and UVs are its exact sums.
layout(location = 0) in vec2 a_pos;
layout(location = 1) in vec2 a_uv;
layout(location = 2) in vec4 a_col;
layout(location = 3) in uint a_tex;
layout(location = 4) in uint a_flags;
layout(location = 5) in uint a_twin;
layout(location = 6) in float a_w;
layout(location = 7) in uvec3 a_pr;
layout(location = 8) in uvec3 a_pg;
layout(location = 9) in uvec3 a_pb;
layout(location = 10) in uvec3 a_pu;
layout(location = 11) in uvec3 a_pv;
layout(location = 0) out vec2 v_uv;
layout(location = 1) noperspective out vec3 v_col;
layout(location = 2) flat out uint v_tex;
layout(location = 3) flat out uint v_flags;
layout(location = 4) flat out uint v_twin;
layout(location = 5) flat out uvec3 v_pl[5];      // gpu_sw.c's planes (F_PLANE): r, g, b, u, v
void main() {
    vec2 ndc = a_pos / vec2(512.0, 256.0) - 1.0;
    gl_Position = vec4(ndc * a_w, 0.0, a_w);
    v_uv = a_uv;
    v_col = a_col.rgb * 255.0;
    v_tex = a_tex;
    v_flags = a_flags;
    v_twin = a_twin;
    v_pl[0] = a_pr; v_pl[1] = a_pg; v_pl[2] = a_pb; v_pl[3] = a_pu; v_pl[4] = a_pv;
}
