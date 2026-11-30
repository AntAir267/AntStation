// PS1 layer, Vulkan renderer (gpu_vk.c): what the shaders share. Our own code.
// VRAM is an A1R5G5B5_UNORM_PACK16 image in the console's layout (1024 x 512 halfwords, times the render scale):
// the image's R channel (bits 14-10) holds the PS1's blue, B (bits 4-0) its red, A bit 15, so a texel's bits are
// the console's halfword. vram_at reads one halfword back at a native position (the top-left sample of its block).
layout(push_constant) uniform P {
    ivec4 vram;     // scale, mode (per pass), target width, height (pixels)
    ivec4 a;        // per pass (write / display): see each shader
    ivec4 b;
} pc;
layout(set = 0, binding = 0) uniform sampler2D vram_img;

uint vram_at(ivec2 p) {
    p = ivec2(p.x & 1023, p.y & 511);
    vec4 c = texelFetch(vram_img, p * pc.vram.x, 0);
    uvec4 q = uvec4(round(c * vec4(31.0, 31.0, 31.0, 1.0)));
    return q.b | (q.g << 5) | (q.r << 10) | (q.a << 15);
}
// a PS1 halfword as the colour to write (channels swapped into the image's order)
vec4 to_img(uint h) {
    return vec4(float((h >> 10) & 31u), float((h >> 5) & 31u), float(h & 31u), 0.0) / 31.0 + vec4(0.0, 0.0, 0.0, float(h >> 15));
}
