/* What the GE's draw hooks (game.h game_ge_draw_begin / _texture / game_ge_draw) see of a draw (AntStation Toolkit, PSP layer,
   v0.5.0). A game that adds to the renderer (MCLR: second city draw, sea, soft focus, road detail, traffic fade, city lights,
   car shadow) includes this, and vk_game.h for its own passes. */
#pragma once
#include "vk.h"

/* the per-draw uniform block, laid out as the shaders' (runtime/shaders/ge.vert, ge.frag; std140, packed) */
#pragma pack(push, 1)
typedef struct GeLight { float pos[4], dir[4], att[4], amb[4], dif[4], spc[4]; } GeLight;
typedef struct GeUBO {
    float world[16], view[16], proj[16], texm[16];
    float vp_scale[4], vp_center[4], rt[4];
    float uvso[4];
    float tex_inv[4];
    int flags[4];
    int ls[4];
    float mat_amb[4], mat_dif[4], mat_spc[4], mat_emi[4], amb[4];
    GeLight l[4];
    float fogc[4], fog[4];
    float env[4];
    float ref[4];
    float fixa[4];
    float game[4];          /* zero unless the game sets it, for its own ge shaders (MCLR: x = a traffic car's fade) */
} GeUBO;
#pragma pack(pop)

typedef struct GeDraw {
    /* the draw as the GE has it */
    u32 prim, count, vt;
    int through, clear;
    GeVert *v; int nv;              /* decoded vertices (a hook may change them) */
    u32 vstart, istart;             /* guest addresses of its vertices and indices (istart 0: not indexed) */
    const u32 *reg;                 /* each GE command's last data */
    const float *world, *view, *proj;   /* as the GE holds them: 4x3, 4x3, 4x4 */
    u32 tex0;                       /* texture level 0's address (whether or not texturing is on: reg[0x1e] & 1) */
    u32 clut;                       /* the CLUT's address */
    /* target: game_ge_draw_begin may redirect it */
    u32 fb, stride, fmt; int nw, nh, sx2, sy2;
    /* texture: game_ge_draw_texture / game_ge_draw may swap it (tex_w, tex_h and uvmul with it) */
    int use_tex;
    VkTexRef *tex; int tex_w, tex_h; float uvmul[2];
} GeDraw;
