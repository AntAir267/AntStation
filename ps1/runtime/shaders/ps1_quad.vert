#version 450
// PS1 layer, Vulkan renderer: a rectangle for the write and display passes, in the target's pixels: pc.b = x0, y0, x1, y1;
// pc.vram.zw = the target's size.
layout(push_constant) uniform P { ivec4 vram; ivec4 a; ivec4 b; } pc;
layout(location = 0) out vec2 v_dummy;
void main() {
    vec2 c = vec2(float(gl_VertexIndex & 1), float((gl_VertexIndex >> 1) & 1));
    vec2 p = mix(vec2(pc.b.xy), vec2(pc.b.zw), c);
    gl_Position = vec4(p / vec2(pc.vram.zw) * 2.0 - 1.0, 0.0, 1.0);
    v_dummy = c;
}
