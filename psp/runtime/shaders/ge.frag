#version 450
layout(location=0) in vec3 v_uv;
layout(location=1) in vec4 v_col;
layout(location=2) in vec3 v_spc;
layout(location=3) in float v_fog;
layout(location=0) out vec4 o;
struct Light { vec4 pos; vec4 dir; vec4 att; vec4 amb; vec4 dif; vec4 spc; };
layout(std140, set=0, binding=0) uniform U {
    mat4 world, view, proj, texm;
    vec4 vp_scale, vp_center, rt;
    vec4 uvso;
    vec4 tex_inv;
    ivec4 flags;
    ivec4 ls;
    vec4 mat_amb, mat_dif, mat_spc, mat_emi, amb;
    Light l[4];
    vec4 fogc, fog;
    vec4 env;
    vec4 ref;     // x alpha ref, y alpha mask, z alpha func (or -1), w tex alpha used
    vec4 fixa;    // rgb multiplies the source for two-fixed blends; a doubles it
};
layout(set=0, binding=1) uniform sampler2D tex;
layout(constant_id=0) const bool KILL = true;      // off: no discard, so hidden pixels are rejected before they are shaded
const int F_FOG=16, F_TEX=64, F_CLEAR=128;
void main() {
    int fl = flags[0];
    vec4 c = v_col;
    if ((fl & F_CLEAR) != 0) { o = c; return; }
    if ((fl & F_TEX) != 0) {
        vec4 t = textureProj(tex, v_uv);
        int fn = ls.z & 7; bool ta = (ls.z & 8) != 0; bool dbl = (ls.z & 16) != 0;
        vec3 rgb; float a;
        if (fn == 0) { rgb = c.rgb * t.rgb; a = ta ? c.a * t.a : c.a; }
        else if (fn == 1) { rgb = ta ? mix(c.rgb, t.rgb, t.a) : t.rgb; a = c.a; }
        else if (fn == 2) { rgb = mix(c.rgb, env.rgb, t.rgb); a = ta ? c.a * t.a : c.a; }
        else if (fn == 3) { rgb = t.rgb; a = ta ? t.a : c.a; }
        else { rgb = c.rgb + t.rgb; a = ta ? c.a * t.a : c.a; }
        if (dbl) rgb *= 2.0;
        c = vec4(rgb, a);
    }
    c.rgb += v_spc;
    int af = int(ref.z);
    if (KILL && af >= 0) {
        int va = int(c.a * 255.0 + 0.5) & int(ref.y), rf = int(ref.x) & int(ref.y);
        bool pass = af == 0 ? false : af == 1 ? true : af == 2 ? va == rf : af == 3 ? va != rf : af == 4 ? va < rf : af == 5 ? va <= rf : af == 6 ? va > rf : va >= rf;
        if (!pass) discard;
    }
    if ((fl & F_FOG) != 0) c.rgb = mix(fogc.rgb, c.rgb, v_fog);
    c.rgb *= fixa.rgb * fixa.a;
    o = c;
}
