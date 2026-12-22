#version 450
// PSP GE transform and lighting. One draw's state lives in the uniform block.
layout(location=0) in vec3 a_pos;
layout(location=1) in vec2 a_uv;
layout(location=2) in vec4 a_col;
layout(location=3) in vec3 a_nrm;
struct Light { vec4 pos; vec4 dir; vec4 att; vec4 amb; vec4 dif; vec4 spc; };
layout(std140, set=0, binding=0) uniform U {
    mat4 world, view, proj, texm;
    vec4 vp_scale, vp_center, rt;      // rt: w h offsx offsy
    vec4 uvso;                         // scale u v, offset u v
    vec4 tex_inv;                      // 1/w 1/h uvmul u v
    ivec4 flags;                       // [0] bits, [1] texmap mode, [2] proj source, [3] material update bits
    ivec4 ls;                          // shade light U, light mode, tex func, shade light V
    vec4 mat_amb, mat_dif, mat_spc, mat_emi, amb;
    Light l[4];
    vec4 fogc, fog;
    vec4 env;
    vec4 ref;                          // alpha ref, alpha mask, color test ref bits...
    vec4 fixa;
};
layout(location=0) out vec3 v_uv;
layout(location=1) out vec4 v_col;
layout(location=2) out vec3 v_spc;
layout(location=3) out float v_fog;
const int F_THROUGH=1, F_HASCOL=2, F_LIGHT=4, F_HASNRM=8, F_FOG=16, F_REVN=32;
const int L0=256;
void main() {
    int fl = flags[0];
    if ((fl & F_THROUGH) != 0) {
        vec2 p = (a_pos.xy) / rt.xy * 2.0 - 1.0;
        gl_Position = vec4(p, a_pos.z / 65535.0, 1.0);
        gl_ClipDistance[0] = 1.0;
        v_uv = vec3(a_uv * tex_inv.xy * tex_inv.zw, 1.0);
        v_col = (fl & F_HASCOL) != 0 ? a_col : mat_amb;
        v_spc = vec3(0.0);
        v_fog = 1.0;
        return;
    }
    vec4 wp = world * vec4(a_pos, 1.0);
    vec4 vp = view * wp;
    vec4 clip = proj * vp;
    vec2 scr = clip.xy / clip.w * vp_scale.xy + vp_center.xy - rt.zw;
    gl_Position.xy = (scr / rt.xy * 2.0 - 1.0) * clip.w;
    gl_Position.z = vp.z * vp_scale.w + vp.w * vp_center.w;     // see ge.c: the cancelling terms worked out in double
    gl_Position.w = clip.w;
    // the GE cuts triangles at the near plane, z = -w (depth clamp is on, so Vulkan's own cut is off; the behaviour is
    // PPSSPP's 8b84fd5). A hair of slack keeps flat art drawn exactly on the plane
    gl_ClipDistance[0] = clip.z + clip.w + 1e-5 * abs(clip.w);
    vec3 n = (fl & F_HASNRM) != 0 ? a_nrm : vec3(0.0, 0.0, 1.0);
    if ((fl & F_REVN) != 0) n = -n;
    vec3 wn = normalize(mat3(world) * n);
    vec3 en = normalize(mat3(view) * wn);
    // colour
    vec4 vc = (fl & F_HASCOL) != 0 ? a_col : mat_amb;
    vec4 col = vc;
    vec3 spec = vec3(0.0);
    if ((fl & F_LIGHT) != 0) {
        int mu = flags[3];
        vec4 ca = (mu & 1) != 0 ? vc : mat_amb;
        vec4 cd = (mu & 2) != 0 ? vc : mat_dif;
        vec3 cs = (mu & 4) != 0 ? vc.rgb : mat_spc.rgb;
        vec3 sum = mat_emi.rgb + ca.rgb * amb.rgb;
        vec3 s2 = vec3(0.0);
        for (int i = 0; i < 4; i++) {
            if ((fl & (L0 << i)) == 0) continue;
            int kind = int(l[i].pos.w);       // 0 directional, 1 point, 2 spot; +4: ambient+diffuse only etc in dir.w
            vec3 toL = kind == 0 ? l[i].pos.xyz : l[i].pos.xyz - wp.xyz;
            float dist = length(toL);
            vec3 L = dist > 0.0 ? toL / dist : vec3(0.0, 0.0, 1.0);
            L = normalize(mat3(view) * L);
            float att = 1.0;
            if (kind != 0) att = clamp(1.0 / max(l[i].att.x + l[i].att.y * dist + l[i].att.z * dist * dist, 0.0001), 0.0, 1.0);
            if (kind == 2) {
                vec3 sd = normalize(mat3(view) * l[i].dir.xyz);
                float sa = dot(-L, sd);
                att *= sa >= l[i].att.w ? pow(max(sa, 0.0), l[i].dir.w) : 0.0;
            }
            float nl = max(dot(en, L), 0.0);
            sum += (l[i].amb.rgb * ca.rgb + l[i].dif.rgb * cd.rgb * nl) * att;
            if (l[i].spc.w > 0.5 && nl > 0.0) {
                vec3 h = normalize(L + vec3(0.0, 0.0, 1.0));
                s2 += l[i].spc.rgb * cs * pow(max(dot(en, h), 0.0), mat_spc.a) * att;
            }
        }
        float a = clamp(ca.a * amb.a + cd.a, 0.0, 1.0);
        if (ls.y != 0) { col = vec4(clamp(sum, 0.0, 1.0), a); spec = clamp(s2, 0.0, 1.0); }
        else col = vec4(clamp(sum + s2, 0.0, 1.0), a);
    }
    v_col = col; v_spc = spec;
    // texture coordinates
    int mode = flags[1];
    vec3 tc;
    if (mode == 0) tc = vec3(a_uv * uvso.xy + uvso.zw, 1.0);
    else if (mode == 1) {
        int src = flags[2];
        vec4 s = src == 0 ? vec4(a_pos, 1.0) : src == 1 ? vec4(a_uv, 0.0, 1.0) : src == 2 ? vec4(normalize(n), 1.0) : vec4(n, 1.0);
        vec4 t = texm * s;
        tc = vec3(t.xy, t.z);
    } else {
        vec3 l0 = normalize(mat3(view) * (int(l[ls.x].pos.w) == 0 ? l[ls.x].pos.xyz : l[ls.x].pos.xyz - wp.xyz));
        vec3 l1 = normalize(mat3(view) * (int(l[ls.w].pos.w) == 0 ? l[ls.w].pos.xyz : l[ls.w].pos.xyz - wp.xyz));
        tc = vec3((dot(en, l0) + 1.0) * 0.5, (dot(en, l1) + 1.0) * 0.5, 1.0);
    }
    v_uv = vec3(tc.xy * tex_inv.zw, tc.z);
    // fog
    v_fog = (fl & F_FOG) != 0 ? clamp((vp.z + fog.x) * fog.y, 0.0, 1.0) : 1.0;
}
