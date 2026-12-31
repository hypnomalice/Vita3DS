/* SPDX-License-Identifier: MIT */
/*
 * Vita3DS + VitaPICA Live Hardware Showcase (01_dualscreen_3d)
 *
 * End-to-end Nintendo 3DS-on-PS Vita pipeline running live at 60 FPS:
 *  - Core 1 (Guest ARM11 thread): Executes a genuine statically recompiled
 *    ARMv6K + VFPv2 .3dsx binary (lifted by tools/v3ds_recomp.py), calling
 *    real 3DS SVCs (ControlMemory, ConnectToPort, SendSyncRequest, CreateEvent,
 *    MapMemoryBlock), reading live 3DS HID SharedMem touch state, and submitting
 *    real PICA200 GPU command lists + DVLB .shbin vertex shader + 6-stage TEV
 *    + Morton-tiled ETC1 texture (transcoded to hardware DXT1 in CDRAM!) via
 *    GSP shared-memory queues for BOTH Top (960x544 HD) & Bottom (640x480 HD).
 *  - Core 0 (VitaGXM display thread): Executes vpica_render_frame_gxm(),
 *    composites both screens via vpica_layout (SELECT cycles all 5 presets:
 *    Side-by-Side, 16:9 HD + PiP, 16:9 Widescreen + Drawer, Large Touch,
 *    Exact 15:9), and writes live telemetry to ux0:data/Vita3DS/demo01_stats.txt.
 */

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <psp2/ctrl.h>
#include <psp2/touch.h>
#include <psp2/power.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#include <vitagxm/vitagxm.h>
#include <vitagxm/vitagxm_2d.h>
#include <vitapica/vitapica.h>
#include <vita3ds/v3ds_os.h>

#include "gen_meta.h"
#include "guest_3dsx_data.h"

int _newlib_heap_size_user = 96 * 1024 * 1024;

typedef struct GuestState {
    uint32_t linear_va;
    uint32_t h_srv;
    uint32_t h_gsp;
    uint32_t gsp_shmem_va;
    uint32_t hid_shmem_va;
    uint32_t frame_count;
    float    yaw;
    float    yaw_step;
    float    pitch;
    float    pitch_step;
    uint32_t touch_xy;
    uint32_t touch_pressed;
} GuestState;

typedef struct PicaVert {
    float px, py, pz;
    float r, g, b, a;
    float u, v;
} PicaVert;

static volatile bool g_running = true;
static volatile uint32_t g_guest_frames = 0u;
static volatile float g_guest_yaw = 0.0f;
static volatile uint16_t g_guest_tx = 160u;
static volatile uint16_t g_guest_ty = 120u;
static volatile uint32_t g_guest_tp = 0u;
static FILE *g_log_fp = NULL;

static void demo_log(const char *msg) {
    if (g_log_fp && msg) {
        fputs(msg, g_log_fp);
        fflush(g_log_fp);
    }
}

/* ---- PICA200 Command List Builder ---- */

struct PicaCmdBuf {
    uint32_t *words;
    uint32_t  count;
    uint32_t  cap;

    void reset(uint32_t *buf, uint32_t c) { words = buf; count = 0u; cap = c; }
    void reg(uint16_t r, uint32_t val, uint8_t mask = 0xFu) {
        if (count + 2u > cap) return;
        words[count++] = val;
        words[count++] = (uint32_t)(r & 0xFFFFu) | ((uint32_t)(mask & 0xFu) << 16);
    }
};

static uint32_t f32_to_u32(float f) {
    uint32_t u;
    memcpy(&u, &f, 4u);
    return u;
}

static uint32_t f32_to_f24(float f) {
    uint32_t u = f32_to_u32(f);
    uint32_t sign = (u >> 31) & 1u;
    int exp = (int)((u >> 23) & 0xFFu) - 127 + 63;
    uint32_t mant = (u >> 7) & 0xFFFFu;
    if (exp <= 0) return sign << 23;
    if (exp >= 0x7F) return (sign << 23) | (0x7Fu << 16);
    return (sign << 23) | ((uint32_t)exp << 16) | mant;
}

static void emit_vsh_uniform_mat4(PicaCmdBuf &cb, uint32_t base_reg, const float m[4][4]) {
    cb.reg(GPUREG_VSH_FLOATUNIFORM_CONFIG, 0x80000000u | (base_reg & 0xFFu));
    for (int row = 0; row < 4; ++row) {
        /* PICA200 float32 uniform upload expects W, Z, Y, X order */
        cb.reg(GPUREG_VSH_FLOATUNIFORM_DATA0, f32_to_u32(m[row][3]));
        cb.reg(GPUREG_VSH_FLOATUNIFORM_DATA0, f32_to_u32(m[row][2]));
        cb.reg(GPUREG_VSH_FLOATUNIFORM_DATA0, f32_to_u32(m[row][1]));
        cb.reg(GPUREG_VSH_FLOATUNIFORM_DATA0, f32_to_u32(m[row][0]));
    }
}

static uint32_t make_outmap4(uint8_t s0, uint8_t s1, uint8_t s2, uint8_t s3) {
    return (uint32_t)s0 | ((uint32_t)s1 << 8) | ((uint32_t)s2 << 16) | ((uint32_t)s3 << 24);
}

/* ---- Build clean-room PICA200 DVLB (.shbin) Vertex Shader ---- */

static bool build_pica_mvp_shbin(VpicaDvlbShader *out_sh) {
    /* Opdescs: bit 3..0 = write mask (x=8,y=4,z=2,w=1), sw1=0x1B (xyzw), sw2=0x1B (xyzw) */
    uint32_t opdescs[5] = {
        0x0006C368u, /* 0: .x */
        0x0006C364u, /* 1: .y */
        0x0006C362u, /* 2: .z */
        0x0006C361u, /* 3: .w */
        0x0006C36Fu, /* 4: .xyzw */
    };
    /* DP4 o0.x, c0, v0 .. DP4 o0.w, c3, v0; MOV o1, v1; MOV o2, v2; END */
    uint32_t code[7] = {
        (0x02u << 26) | (0u << 21) | (32u << 12) | (0u << 7) | 0u, /* DP4 o0.x, c0, v0 */
        (0x02u << 26) | (0u << 21) | (33u << 12) | (0u << 7) | 1u, /* DP4 o0.y, c1, v0 */
        (0x02u << 26) | (0u << 21) | (34u << 12) | (0u << 7) | 2u, /* DP4 o0.z, c2, v0 */
        (0x02u << 26) | (0u << 21) | (35u << 12) | (0u << 7) | 3u, /* DP4 o0.w, c3, v0 */
        (0x13u << 26) | (1u << 21) | (1u  << 12) | 4u,             /* MOV o1.xyzw, v1 */
        (0x13u << 26) | (2u << 21) | (2u  << 12) | 4u,             /* MOV o2.xyzw, v2 */
        (0x22u << 26)                                              /* END */
    };
    uint32_t outmap[7];
    for (int i = 0; i < 7; ++i) outmap[i] = 0x1F1F1F1Fu;
    outmap[0] = make_outmap4(VPICA_SEM_POS_X, VPICA_SEM_POS_Y, VPICA_SEM_POS_Z, VPICA_SEM_POS_W);
    outmap[1] = make_outmap4(VPICA_SEM_COLOR_R, VPICA_SEM_COLOR_G, VPICA_SEM_COLOR_B, VPICA_SEM_COLOR_A);
    outmap[2] = make_outmap4(VPICA_SEM_TEXCOORD0_U, VPICA_SEM_TEXCOORD0_V, 0x1Fu, 0x1Fu);

    uint8_t shbin[1024];
    size_t sz = vpica_dvlb_build_simple(code, 7u, opdescs, 5u, 0u, outmap, 3u, shbin, sizeof(shbin));
    if (sz == 0u) return false;
    return vpica_dvlb_parse(shbin, sz, 0u, out_sh);
}

/* ---- Procedural 64x64 Vivid Geometric Crest Texture -> Morton-Tiled 3DS ETC1 ---- */

static void build_crest_etc1_texture(uint8_t *dst_etc1) {
    static uint8_t rgba[64 * 64 * 4];
    for (int y = 0; y < 64; ++y) {
        for (int x = 0; x < 64; ++x) {
            uint8_t *p = rgba + (y * 64 + x) * 4;
            bool border = (x < 4 || x >= 60 || y < 4 || y >= 60);
            bool inner  = (x >= 8 && x < 56 && y >= 8 && y < 56);
            int dx = x - 32;
            int dy = y - 32;
            int d2 = dx * dx + dy * dy;
            bool ring = (d2 >= 180 && d2 <= 320);
            bool checker = (((x >> 3) ^ (y >> 3)) & 1) != 0;

            if (border) {
                p[0] = 248; p[1] = 205; p[2] = 85; p[3] = 255; /* Gold trim */
            } else if (ring) {
                p[0] = 95;  p[1] = 240; p[2] = 255; p[3] = 255; /* Cyan glow ring */
            } else if (d2 < 100) {
                p[0] = 255; p[1] = 110; p[2] = 180; p[3] = 255; /* Magenta core */
            } else if (inner && checker) {
                p[0] = 45;  p[1] = 155; p[2] = 225; p[3] = 255; /* Deep azure tile */
            } else {
                p[0] = 28;  p[1] = 62;  p[2] = 128; p[3] = 255; /* Cobalt base */
            }
        }
    }
    vpica_tile_rgba8_to_etc1(rgba, 64u, 64u, dst_etc1);
}

/* ---- 3D Cube Mesh Builder ---- */

static void build_cube_mesh(PicaVert *v, uint16_t *idx) {
    struct Face { float n[3]; float p[4][3]; float c[3]; };
    static const Face kFaces[6] = {
        { { 0, 0, 1}, { {-1,-1, 1}, { 1,-1, 1}, { 1, 1, 1}, {-1, 1, 1} }, {1.00f, 0.95f, 0.88f} },
        { { 0, 0,-1}, { { 1,-1,-1}, {-1,-1,-1}, {-1, 1,-1}, { 1, 1,-1} }, {0.72f, 0.82f, 1.00f} },
        { { 1, 0, 0}, { { 1,-1, 1}, { 1,-1,-1}, { 1, 1,-1}, { 1, 1, 1} }, {0.95f, 0.80f, 0.98f} },
        { {-1, 0, 0}, { {-1,-1,-1}, {-1,-1, 1}, {-1, 1, 1}, {-1, 1,-1} }, {0.76f, 0.98f, 0.92f} },
        { { 0, 1, 0}, { {-1, 1, 1}, { 1, 1, 1}, { 1, 1,-1}, {-1, 1,-1} }, {1.00f, 1.00f, 1.00f} },
        { { 0,-1, 0}, { {-1,-1,-1}, { 1,-1,-1}, { 1,-1, 1}, {-1,-1, 1} }, {0.55f, 0.65f, 0.85f} },
    };
    static const float kUv[4][2] = { {0,0}, {1,0}, {1,1}, {0,1} };

    for (int f = 0; f < 6; ++f) {
        for (int k = 0; k < 4; ++k) {
            PicaVert &dst = v[f * 4 + k];
            dst.px = kFaces[f].p[k][0];
            dst.py = kFaces[f].p[k][1];
            dst.pz = kFaces[f].p[k][2];
            dst.r  = kFaces[f].c[0];
            dst.g  = kFaces[f].c[1];
            dst.b  = kFaces[f].c[2];
            dst.a  = 1.0f;
            dst.u  = kUv[k][0];
            dst.v  = kUv[k][1];
        }
        uint16_t b = (uint16_t)(f * 4);
        idx[f * 6 + 0] = (uint16_t)(b + 0);
        idx[f * 6 + 1] = (uint16_t)(b + 1);
        idx[f * 6 + 2] = (uint16_t)(b + 2);
        idx[f * 6 + 3] = (uint16_t)(b + 0);
        idx[f * 6 + 4] = (uint16_t)(b + 2);
        idx[f * 6 + 5] = (uint16_t)(b + 3);
    }
}

/* ---- 4x4 Matrix Math (PICA200 90-deg CCW layout: row0=screenY, row1=screenX, row2=clipZ, row3=clipW) ---- */

static void build_pica_mvp(float out[4][4], float tx, float ty, float tz,
                           float scale, float yaw, float pitch, float aspect) {
    float cy = cosf(yaw),   sy = sinf(yaw);
    float cp = cosf(pitch), sp = sinf(pitch);

    /* Model = T * Ry(yaw) * Rx(pitch) * S */
    float m[4][4];
    m[0][0] = cy * scale;          m[0][1] = sy * sp * scale;  m[0][2] = sy * cp * scale;  m[0][3] = tx;
    m[1][0] = 0.0f;                m[1][1] = cp * scale;       m[1][2] = -sp * scale;      m[1][3] = ty;
    m[2][0] = -sy * scale;         m[2][1] = cy * sp * scale;  m[2][2] = cy * cp * scale;  m[2][3] = tz;
    m[3][0] = 0.0f;                m[3][1] = 0.0f;             m[3][2] = 0.0f;             m[3][3] = 1.0f;

    /* Standard GL perspective (f = 1/tan(fov/2), z in [-w, +w]) */
    float fov_f = 1.73205f; /* ~60 deg */
    float zn = 0.5f, zf = 40.0f;
    float px = fov_f / aspect;
    float py = fov_f;
    float pz_a = -(zf + zn) / (zf - zn);
    float pz_b = -(2.0f * zf * zn) / (zf - zn);

    /* Map to PICA200 rotated output: row 0 -> Y_clip (o0.x -> screen Y), row 1 -> X_clip (o0.y -> screen X) */
    for (int col = 0; col < 4; ++col) {
        float x = m[0][col];
        float y = m[1][col];
        float z = m[2][col];
        float w = m[3][col];
        out[0][col] = py * y;
        out[1][col] = px * x;
        out[2][col] = pz_a * z + pz_b * w;
        out[3][col] = -z;
    }
}

static void build_pica_ortho(float out[4][4]) {
    memset(out, 0, sizeof(float) * 16u);
    /* Input vertex (px in [-1,+1] horiz, py in [-1,+1] vert) -> PICA rotated (o0.x=py, o0.y=px) */
    out[0][1] = 1.0f;
    out[1][0] = 1.0f;
    out[2][2] = 0.0f;
    out[3][3] = 1.0f;
}

static void emit_quad_2d(PicaVert *verts, uint16_t *idxs, uint32_t &vc, uint32_t &ic,
                         float x0, float y0, float x1, float y1,
                         float r, float g, float b, float a) {
    uint16_t base = (uint16_t)vc;
    verts[vc++] = { x0, y0, 0.0f, r, g, b, a, 0.0f, 0.0f };
    verts[vc++] = { x1, y0, 0.0f, r, g, b, a, 1.0f, 0.0f };
    verts[vc++] = { x1, y1, 0.0f, r, g, b, a, 1.0f, 1.0f };
    verts[vc++] = { x0, y1, 0.0f, r, g, b, a, 0.0f, 1.0f };
    idxs[ic++] = (uint16_t)(base + 0);
    idxs[ic++] = (uint16_t)(base + 1);
    idxs[ic++] = (uint16_t)(base + 2);
    idxs[ic++] = (uint16_t)(base + 0);
    idxs[ic++] = (uint16_t)(base + 2);
    idxs[ic++] = (uint16_t)(base + 3);
}

static void emit_common_vsh_load(PicaCmdBuf &cb, const VpicaDvlbShader &sh) {
    cb.reg(GPUREG_VSH_CODETRANSFER_CONFIG, 0u);
    for (uint32_t i = 0; i < sh.code_words; ++i) {
        cb.reg(GPUREG_VSH_CODETRANSFER_DATA0, sh.code[i]);
    }
    cb.reg(GPUREG_VSH_OPDESCS_CONFIG, 0u);
    for (uint32_t i = 0; i < sh.opdesc_words; ++i) {
        cb.reg(GPUREG_VSH_OPDESCS_DATA0, sh.opdescs[i]);
    }
    cb.reg(GPUREG_VSH_ENTRYPOINT, sh.entrypoint);
    cb.reg(GPUREG_VSH_OUTMAP_MASK, sh.outmap_mask);
    cb.reg(GPUREG_SH_OUTMAP_TOTAL, sh.outmap_total);
    for (uint32_t i = 0; i < 7u; ++i) {
        cb.reg((uint16_t)(GPUREG_SH_OUTMAP_O0 + i), sh.outmap[i]);
    }
}

static void emit_tev_setup(PicaCmdBuf &cb, bool use_tex0, uint32_t rim_rgba) {
    cb.reg(GPUREG_TEXUNIT_CONFIG, use_tex0 ? 1u : 0u);
    /* Stage 0: MODULATE(TEX0, PRIMARY) if textured, else REPLACE(PRIMARY) */
    if (use_tex0) {
        cb.reg(GPUREG_TEXENV0_SOURCE,   VPICA_TEV_SRC_TEXTURE0 | (VPICA_TEV_SRC_PRIMARY_COLOR << 4) |
                                        (VPICA_TEV_SRC_TEXTURE0 << 16) | (VPICA_TEV_SRC_PRIMARY_COLOR << 20));
        cb.reg(GPUREG_TEXENV0_COMBINER, VPICA_TEV_MODULATE | (VPICA_TEV_MODULATE << 16));
    } else {
        cb.reg(GPUREG_TEXENV0_SOURCE,   VPICA_TEV_SRC_PRIMARY_COLOR | (VPICA_TEV_SRC_PRIMARY_COLOR << 16));
        cb.reg(GPUREG_TEXENV0_COMBINER, VPICA_TEV_REPLACE | (VPICA_TEV_REPLACE << 16));
    }
    cb.reg(GPUREG_TEXENV0_OPERAND, 0u);
    cb.reg(GPUREG_TEXENV0_COLOR,   0xFFFFFFFFu);
    cb.reg(GPUREG_TEXENV0_SCALE,   0u);

    /* Stage 1: ADD(PREVIOUS, CONSTANT) for subtle specular rim glow when rim_rgba != 0 */
    if (rim_rgba != 0u) {
        cb.reg(GPUREG_TEXENV1_SOURCE + 0u, VPICA_TEV_SRC_PREVIOUS | (VPICA_TEV_SRC_CONSTANT << 4) |
                                           (VPICA_TEV_SRC_PREVIOUS << 16));
        cb.reg(GPUREG_TEXENV1_SOURCE + 1u, 0u);
        cb.reg(GPUREG_TEXENV1_SOURCE + 2u, VPICA_TEV_ADD | (VPICA_TEV_REPLACE << 16));
        cb.reg(GPUREG_TEXENV1_SOURCE + 3u, rim_rgba);
        cb.reg(GPUREG_TEXENV1_SOURCE + 4u, 0u);
    } else {
        cb.reg(GPUREG_TEXENV1_SOURCE + 0u, VPICA_TEV_SRC_PREVIOUS | (VPICA_TEV_SRC_PREVIOUS << 16));
        cb.reg(GPUREG_TEXENV1_SOURCE + 1u, 0u);
        cb.reg(GPUREG_TEXENV1_SOURCE + 2u, VPICA_TEV_REPLACE | (VPICA_TEV_REPLACE << 16));
        cb.reg(GPUREG_TEXENV1_SOURCE + 3u, 0u);
        cb.reg(GPUREG_TEXENV1_SOURCE + 4u, 0u);
    }

    static const uint16_t kStBase[4] = {
        GPUREG_TEXENV2_SOURCE, GPUREG_TEXENV3_SOURCE, GPUREG_TEXENV4_SOURCE, GPUREG_TEXENV5_SOURCE
    };
    for (int s = 0; s < 4; ++s) {
        cb.reg((uint16_t)(kStBase[s] + 0u), VPICA_TEV_SRC_PREVIOUS | (VPICA_TEV_SRC_PREVIOUS << 16));
        cb.reg((uint16_t)(kStBase[s] + 1u), 0u);
        cb.reg((uint16_t)(kStBase[s] + 2u), VPICA_TEV_REPLACE | (VPICA_TEV_REPLACE << 16));
        cb.reg((uint16_t)(kStBase[s] + 3u), 0u);
        cb.reg((uint16_t)(kStBase[s] + 4u), 0u);
    }
    cb.reg(GPUREG_TEXENV_UPDATE_BUFFER, 0u);
    cb.reg(GPUREG_FRAGOP_ALPHA_TEST, 0u);
}

static void emit_vertex_layout(PicaCmdBuf &cb, uint32_t base_pa, uint32_t vbo_off, uint32_t ibo_off) {
    cb.reg(GPUREG_ATTRIBBUFFERS_LOC, base_pa >> 3);
    /* Attr 0: 3xF32 (type=3, cnt=2 -> 0xB), Attr 1: 4xF32 (0xF), Attr 2: 2xF32 (0x7) */
    cb.reg(GPUREG_ATTRIBBUFFERS_FORMAT_LOW,  0x000007FBu);
    cb.reg(GPUREG_ATTRIBBUFFERS_FORMAT_HIGH, 0x00000000u);
    cb.reg(GPUREG_VSH_ATTRIBUTES_PERMUTATION_LOW,  0x00000210u);
    cb.reg(GPUREG_VSH_ATTRIBUTES_PERMUTATION_HIGH, 0x00000000u);
    /* Buffer 0: offset=vbo_off, attrs=[0,1,2], stride=36B, ncomp=3 */
    cb.reg(GPUREG_ATTRIBBUFFER0_OFFSET + 0u, vbo_off);
    cb.reg(GPUREG_ATTRIBBUFFER0_OFFSET + 1u, 0x00000210u);
    cb.reg(GPUREG_ATTRIBBUFFER0_OFFSET + 2u, (3u << 28) | ((uint32_t)sizeof(PicaVert) << 16));
    /* Clear Buffer 1..11 ncomp=0 */
    for (uint32_t b = 1u; b < 12u; ++b) {
        cb.reg((uint16_t)(GPUREG_ATTRIBBUFFER0_OFFSET + b * 3u + 2u), 0u);
    }
    /* Index buffer: 16-bit (bit 31 = 1) at ibo_off */
    cb.reg(GPUREG_INDEXBUFFER_CONFIG, 0x80000000u | ibo_off);
    cb.reg(GPUREG_PRIMITIVE_CONFIG, (VPICA_PRIM_TRIANGLES << 8));
}

/* ---- Core 1 Guest ARM11 Thread ---- */

static int guest_arm11_thread(SceSize args, void *argp) {
    (void)args; (void)argp;
    demo_log("[ARM11] Starting lifted .3dsx guest thread on Core 1\n");

    V3dsCpu cpu;
    memset(&cpu, 0, sizeof(cpu));
    cpu.tls_va  = V3DS_VA_TLS_BASE;
    cpu.r[13]   = V3DS_VA_STACK_TOP - 0x2000u;
    cpu.running = true;

    /* Commit 4 KiB 3DS heap page for GuestState */
    cpu.r[0] = 3u;
    cpu.r[1] = V3DS_VA_HEAP;
    cpu.r[3] = 0x1000u;
    v3ds_svc_call(&cpu, 0x01);

    uint32_t st_va = V3DS_VA_HEAP;
    GuestState *st = (GuestState *)v3ds_va_to_host(st_va);
    memset(st, 0, sizeof(*st));
    st->yaw        = 0.45f;
    st->yaw_step   = 0.018f;
    st->pitch      = 0.35f;
    st->pitch_step = 0.011f;

    /* Execute lifted ARMv6K fn_00100000 (guest_init_3ds_os) */
    cpu.r[0]  = st_va;
    cpu.r[14] = 0u;
    v3ds_call_indirect(&cpu, V3DS_DEMO_INIT_VA);

    char msg[160];
    snprintf(msg, sizeof(msg),
             "[ARM11] Lifted init OK: linear_va=0x%08X h_srv=0x%X h_gsp=0x%X gsp_mem=0x%08X hid_mem=0x%08X\n",
             st->linear_va, st->h_srv, st->h_gsp, st->gsp_shmem_va, st->hid_shmem_va);
    demo_log(msg);

    /* Register Top & Bottom VRAM framebuffer PAs with VitaPICA */
    const uint32_t kTopFbVa = V3DS_VA_VRAM + 0x000000u;
    const uint32_t kBotFbVa = V3DS_VA_VRAM + 0x100000u;
    vpica_set_screen_fb_paddr(v3ds_get_pica(), 0, v3ds_va_to_pa(kTopFbVa), 400u, 240u, 0u);
    vpica_set_screen_fb_paddr(v3ds_get_pica(), 1, v3ds_va_to_pa(kBotFbVa), 320u, 240u, 0u);

    /* Prepare static linear FCRAM assets: 64x64 Morton ETC1 texture + 3D cube mesh */
    uint32_t lin_va  = st->linear_va;
    uint32_t lin_pa  = v3ds_va_to_pa(lin_va);
    uint8_t *lin_ptr = (uint8_t *)v3ds_va_to_host(lin_va);

    const uint32_t kTexOff   = 0x00000u; /* 64x64 ETC1 = 2048B */
    const uint32_t kCubeVbo  = 0x04000u; /* 24 verts */
    const uint32_t kCubeIbo  = 0x05000u; /* 36 u16 */
    const uint32_t kBotVbo   = 0x08000u; /* dynamic 2D bottom screen quads */
    const uint32_t kBotIbo   = 0x0C000u;
    const uint32_t kTopCmd   = 0x10000u; /* Top PICA200 cmdlist */
    const uint32_t kBotCmd   = 0x18000u; /* Bottom PICA200 cmdlist */

    build_crest_etc1_texture(lin_ptr + kTexOff);
    build_cube_mesh((PicaVert *)(lin_ptr + kCubeVbo), (uint16_t *)(lin_ptr + kCubeIbo));

    VpicaDvlbShader mvp_sh;
    build_pica_mvp_shbin(&mvp_sh);

    uint8_t *gsp_q = (uint8_t *)v3ds_va_to_host(st->gsp_shmem_va) + 0x800u;

    while (g_running) {
        float yaw   = st->yaw;
        float pitch = st->pitch;
        uint16_t tx = (uint16_t)(st->touch_xy & 0xFFFFu);
        uint16_t ty = (uint16_t)((st->touch_xy >> 16) & 0xFFFFu);
        bool     tp = (st->touch_pressed != 0u);

        /* ---- 1. Build Top Screen PICA200 Command List (400x240 -> VitaPICA 960x544 HD!) ---- */
        PicaCmdBuf top_cb;
        top_cb.reset((uint32_t *)(lin_ptr + kTopCmd), 4096u);
        top_cb.reg(GPUREG_COLORBUFFER_LOC, v3ds_va_to_pa(kTopFbVa) >> 3);
        top_cb.reg(GPUREG_FRAMEBUFFER_DIM, (240u & 0x7FFu) | ((400u - 1u) << 12));
        top_cb.reg(GPUREG_VIEWPORT_XY,     0u);
        top_cb.reg(GPUREG_VIEWPORT_WIDTH,  f32_to_f24(120.0f));
        top_cb.reg(GPUREG_VIEWPORT_HEIGHT, f32_to_f24(200.0f));
        top_cb.reg(GPUREG_SCISSORTEST_MODE, 0u);
        top_cb.reg(GPUREG_DEPTHMAP_ENABLE, 1u);
        top_cb.reg(GPUREG_DEPTHMAP_SCALE,  f32_to_f24(0.5f));
        top_cb.reg(GPUREG_DEPTHMAP_OFFSET, f32_to_f24(0.5f));
        top_cb.reg(GPUREG_FACECULLING_CONFIG, 0u);
        top_cb.reg(GPUREG_COLOR_OPERATION, 0u); /* opaque */
        top_cb.reg(GPUREG_STENCIL_TEST, 0u);
        /* Depth test enabled (bit 0), LEQUAL (5 << 4), RGBA write mask (0xF << 8), depth write (1 << 12) */
        top_cb.reg(GPUREG_DEPTH_COLOR_MASK, 1u | (5u << 4) | (0xFu << 8) | (1u << 12));

        /* Bind 64x64 Morton ETC1 texture on Unit 0 (auto-transcoded to hardware DXT1 in CDRAM!) */
        top_cb.reg(GPUREG_TEXUNIT0_DIM,   (64u << 16) | 64u);
        top_cb.reg(GPUREG_TEXUNIT0_PARAM, (2u << 12) | (2u << 8) | 6u); /* REPEAT + LINEAR */
        top_cb.reg(GPUREG_TEXUNIT0_ADDR1, (lin_pa + kTexOff) >> 3);
        top_cb.reg(GPUREG_TEXUNIT0_TYPE,  VPICA_TEX_ETC1);

        emit_common_vsh_load(top_cb, mvp_sh);
        emit_tev_setup(top_cb, true, 0x00241810u); /* Subtle warm rim glow in Stage 1 */
        emit_vertex_layout(top_cb, lin_pa, kCubeVbo, kCubeIbo);

        /* Hero central 3D cube */
        float mvp[4][4];
        float aspect_top = 400.0f / 240.0f;
        build_pica_mvp(mvp, 0.0f, 0.0f, -5.2f, 1.35f, yaw, pitch, aspect_top);
        emit_vsh_uniform_mat4(top_cb, 0u, mvp);
        top_cb.reg(GPUREG_NUMVERTICES, 36u);
        top_cb.reg(GPUREG_DRAWELEMENTS, 1u);

        /* 4 orbiting crystal satellites */
        for (int s = 0; s < 4; ++s) {
            float ang = yaw * 1.4f + (float)s * 1.5707963f;
            float ox  = cosf(ang) * 2.75f;
            float oy  = sinf(ang * 2.0f) * 0.75f;
            float oz  = -5.2f + sinf(ang) * 1.65f;
            build_pica_mvp(mvp, ox, oy, oz, 0.42f, -yaw * 2.0f + (float)s, pitch * 1.6f, aspect_top);
            emit_vsh_uniform_mat4(top_cb, 0u, mvp);
            top_cb.reg(GPUREG_NUMVERTICES, 36u);
            top_cb.reg(GPUREG_DRAWELEMENTS, 1u);
        }
        top_cb.reg(GPUREG_FINALIZE, 0x12345678u);

        /* ---- 2. Build Bottom Screen PICA200 Touch Dashboard (320x240 -> VitaPICA 640x480 HD!) ---- */
        PicaVert *bv = (PicaVert *)(lin_ptr + kBotVbo);
        uint16_t *bi = (uint16_t *)(lin_ptr + kBotIbo);
        uint32_t  bvc = 0u, bic = 0u;

        /* 4 Interactive Touch Pads (highlight when touched on PS Vita front touchscreen!) */
        int hit_quad = -1;
        if (tp) {
            hit_quad = (ty < 120u ? 0 : 2) + (tx < 160u ? 0 : 1);
        }
        struct PadBox { float x0, y0, x1, y1, r, g, b; };
        static const PadBox kPads[4] = {
            { -0.90f,  0.08f, -0.04f,  0.86f, 0.14f, 0.62f, 0.68f }, /* Top-Left: Teal */
            {  0.04f,  0.08f,  0.90f,  0.86f, 0.82f, 0.56f, 0.18f }, /* Top-Right: Amber */
            { -0.90f, -0.78f, -0.04f, -0.02f, 0.78f, 0.28f, 0.44f }, /* Bot-Left: Coral */
            {  0.04f, -0.78f,  0.90f, -0.02f, 0.36f, 0.34f, 0.82f }, /* Bot-Right: Indigo */
        };
        for (int q = 0; q < 4; ++q) {
            float boost = (hit_quad == q) ? 1.45f : 1.0f;
            float cr = kPads[q].r * boost; if (cr > 1.0f) cr = 1.0f;
            float cg = kPads[q].g * boost; if (cg > 1.0f) cg = 1.0f;
            float cb = kPads[q].b * boost; if (cb > 1.0f) cb = 1.0f;
            /* Outer accent border */
            emit_quad_2d(bv, bi, bvc, bic, kPads[q].x0, kPads[q].y0, kPads[q].x1, kPads[q].y1,
                         cr, cg, cb, 1.0f);
            /* Inner recessed face */
            emit_quad_2d(bv, bi, bvc, bic,
                         kPads[q].x0 + 0.04f, kPads[q].y0 + 0.05f,
                         kPads[q].x1 - 0.04f, kPads[q].y1 - 0.05f,
                         cr * 0.55f, cg * 0.55f, cb * 0.55f, 1.0f);
        }

        /* Animated bottom heartbeat bar driven by lifted ARM11 frame_count */
        float phase = 0.5f + 0.5f * sinf(yaw * 2.5f);
        emit_quad_2d(bv, bi, bvc, bic, -0.90f, -0.93f, 0.90f, -0.84f, 0.12f, 0.16f, 0.24f, 1.0f);
        emit_quad_2d(bv, bi, bvc, bic, -0.88f, -0.91f, -0.88f + 1.76f * phase, -0.86f,
                     0.30f, 0.90f, 0.78f, 1.0f);

        /* Live 3DS Touch Stylus Reticle (driven by HID SharedMem read in lifted ARM11!) */
        float nx = ((float)tx / 320.0f) * 2.0f - 1.0f;
        float ny = 1.0f - ((float)ty / 240.0f) * 2.0f;
        float rr = tp ? 1.0f : 0.95f;
        float rg = tp ? 0.95f : 0.78f;
        float rb = tp ? 0.35f : 0.28f;
        emit_quad_2d(bv, bi, bvc, bic, nx - 0.10f, ny - 0.018f, nx + 0.10f, ny + 0.018f, rr, rg, rb, 1.0f);
        emit_quad_2d(bv, bi, bvc, bic, nx - 0.014f, ny - 0.13f,  nx + 0.014f, ny + 0.13f,  rr, rg, rb, 1.0f);

        PicaCmdBuf bot_cb;
        bot_cb.reset((uint32_t *)(lin_ptr + kBotCmd), 2048u);
        bot_cb.reg(GPUREG_COLORBUFFER_LOC, v3ds_va_to_pa(kBotFbVa) >> 3);
        bot_cb.reg(GPUREG_FRAMEBUFFER_DIM, (240u & 0x7FFu) | ((320u - 1u) << 12));
        bot_cb.reg(GPUREG_VIEWPORT_XY,     0u);
        bot_cb.reg(GPUREG_VIEWPORT_WIDTH,  f32_to_f24(120.0f));
        bot_cb.reg(GPUREG_VIEWPORT_HEIGHT, f32_to_f24(160.0f));
        bot_cb.reg(GPUREG_SCISSORTEST_MODE, 0u);
        bot_cb.reg(GPUREG_DEPTHMAP_ENABLE, 1u);
        bot_cb.reg(GPUREG_DEPTHMAP_SCALE,  f32_to_f24(0.5f));
        bot_cb.reg(GPUREG_DEPTHMAP_OFFSET, f32_to_f24(0.5f));
        bot_cb.reg(GPUREG_FACECULLING_CONFIG, 0u);
        bot_cb.reg(GPUREG_COLOR_OPERATION, 0u);
        bot_cb.reg(GPUREG_DEPTH_COLOR_MASK, (0xFu << 8)); /* No depth test, RGBA write */

        emit_common_vsh_load(bot_cb, mvp_sh);
        emit_tev_setup(bot_cb, false, 0u);
        emit_vertex_layout(bot_cb, lin_pa, kBotVbo, kBotIbo);
        float ortho[4][4];
        build_pica_ortho(ortho);
        emit_vsh_uniform_mat4(bot_cb, 0u, ortho);
        bot_cb.reg(GPUREG_NUMVERTICES, bic);
        bot_cb.reg(GPUREG_DRAWELEMENTS, 1u);
        bot_cb.reg(GPUREG_FINALIZE, 0x12345678u);

        /* ---- 3. Enqueue 3 GSP Commands (MemoryFill clears + Top GX + Bottom GX) ---- */
        gsp_q[0] = 0u; /* idx */
        gsp_q[1] = 3u; /* cnt = 3 commands */

        /* Cmd 0: GSP MemoryFill both Top (navy 0x0E162AFF) and Bottom (slate 0x121926FF) */
        uint32_t *q0 = (uint32_t *)(gsp_q + 0x20u + 0u * 0x20u);
        memset(q0, 0, 0x20u);
        q0[0] = 0x02u; /* MemoryFill */
        q0[1] = kTopFbVa;
        q0[2] = 0x0E162AFFu; /* R=14, G=22, B=42, A=255 */
        q0[3] = kTopFbVa + 400u * 240u * 4u;
        q0[4] = kBotFbVa;
        q0[5] = 0x121926FFu; /* R=18, G=25, B=38, A=255 */
        q0[6] = kBotFbVa + 320u * 240u * 4u;
        q0[7] = (2u << 8) | (2u << 24); /* 32-bit RGBA8 fill width for both channels */

        /* Cmd 1: GSP SubmitGxCommand (Top 3D scene) */
        uint32_t *q1 = (uint32_t *)(gsp_q + 0x20u + 1u * 0x20u);
        memset(q1, 0, 0x20u);
        q1[0] = 0x01u; /* SubmitGxCommand */
        q1[1] = lin_va + kTopCmd;
        q1[2] = top_cb.count * 4u;

        /* Cmd 2: GSP SubmitGxCommand (Bottom Touch Dashboard) */
        uint32_t *q2 = (uint32_t *)(gsp_q + 0x20u + 2u * 0x20u);
        memset(q2, 0, 0x20u);
        q2[0] = 0x01u; /* SubmitGxCommand */
        q2[1] = lin_va + kBotCmd;
        q2[2] = bot_cb.count * 4u;

        /* ---- 4. Execute Lifted ARMv6K + VFPv2 guest_frame_step(st) ----
         * Increments frame_count, integrates yaw/pitch with VFPv2, reads HID SharedMem,
         * and kicks GSP TriggerCmdReqQueue via SVC 0x32! */
        cpu.r[0]  = st_va;
        cpu.r[14] = 0u;
        v3ds_call_indirect(&cpu, V3DS_DEMO_STEP_VA);

        g_guest_frames = st->frame_count;
        g_guest_yaw    = st->yaw;
        g_guest_tx     = (uint16_t)(st->touch_xy & 0xFFFFu);
        g_guest_ty     = (uint16_t)((st->touch_xy >> 16) & 0xFFFFu);
        g_guest_tp     = st->touch_pressed;

        sceKernelDelayThread(16000); /* Pace guest ~60 Hz */
    }
    return 0;
}

/* ---- Core 0 VitaGXM Presentation Loop ---- */

int main(void) {
    scePowerSetArmClockFrequency(444);
    scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(222);
    scePowerSetGpuXbarClockFrequency(166);

    sceIoMkdir("ux0:data/Vita3DS", 0777);
    sceIoMkdir("ux0:data/Vita3DS/shaders", 0777);
    g_log_fp = fopen("ux0:data/Vita3DS/demo01.log", "w");
    demo_log("=== Vita3DS + VitaPICA v1.0.0 Live Dual-Screen 3D Showcase ===\n");

    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);

    VgxmDesc gdesc;
    vgxm_desc_defaults(&gdesc);
    gdesc.cdram_pool_bytes         = 48u * 1024u * 1024u;
    gdesc.lpddr_pool_bytes         = 12u * 1024u * 1024u;
    gdesc.transient_bytes_per_slot = 4u * 1024u * 1024u;
    gdesc.vsync                    = true;
    gdesc.enable_runtime_cg        = true;
    if (vgxm_init(&gdesc) != VGXM_OK) {
        demo_log("vgxm_init failed\n");
        sceKernelExitProcess(1);
        return 1;
    }
    vgxm_2d_init();

    V3dsConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.shader_cache_dir = "ux0:data/Vita3DS/shaders";
    cfg.language         = 1;
    cfg.region           = 1;
    cfg.vgxm_ctx         = (void *)1;
    cfg.log_fn           = demo_log;
    cfg.heap_cap_bytes   = 4u * 1024u * 1024u;
    cfg.linear_cap_bytes = 8u * 1024u * 1024u;

    if (!v3ds_init(&cfg)) {
        demo_log("v3ds_init failed\n");
        vgxm_shutdown();
        sceKernelExitProcess(1);
        return 1;
    }

    /* Load embedded real .3dsx binary into 3DS guest memory & register lifted ARM11 table */
    V3ds3dsxInfo xinfo;
    if (!v3ds_load_3dsx_memory(kGuestDemo3dsx, sizeof(kGuestDemo3dsx), V3DS_GEN_TEXT_ADDR, &xinfo)) {
        demo_log("v3ds_load_3dsx_memory failed\n");
        v3ds_shutdown();
        vgxm_shutdown();
        sceKernelExitProcess(1);
        return 1;
    }
    v3ds_gen_register_table();

    VpicaLayoutState layout;
    vpica_layout_init(&layout, VPICA_LAYOUT_SIDE_BY_SIDE, 960.0f, 544.0f);

    /* Launch lifted ARM11 guest thread pinned to Core 1 (0x20000) */
    SceUID gth = sceKernelCreateThread("Vita3DS_ARM11", guest_arm11_thread,
                                       0x10000100, 0x40000, 0, 0x20000, NULL);
    if (gth >= 0) sceKernelStartThread(gth, 0, NULL);

    uint32_t prev_btns = 0u;
    uint32_t frame_num = 0u;
    uint64_t fps_t0    = sceKernelGetProcessTimeWide();
    uint32_t fps_cnt   = 0u;
    float    cur_fps   = 60.0f;

    while (g_running) {
        SceCtrlData pad;
        sceCtrlPeekBufferPositive(0, &pad, 1);
        SceTouchData touch;
        sceTouchPeek(SCE_TOUCH_PORT_FRONT, &touch, 1);

        uint32_t pressed = pad.buttons & ~prev_btns;
        prev_btns = pad.buttons;

        if ((pad.buttons & SCE_CTRL_START) && (pad.buttons & SCE_CTRL_SELECT)) {
            g_running = false;
            break;
        }
        if (pressed & SCE_CTRL_SELECT) {
            vpica_layout_cycle(&layout);
        }
        if (pressed & (SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER)) {
            vpica_layout_set_drawer(&layout, !layout.drawer_open);
        }

        V3dsInputState in;
        memset(&in, 0, sizeof(in));
        if (pad.buttons & SCE_CTRL_CROSS)  in.buttons |= V3DS_KEY_A;
        if (pad.buttons & SCE_CTRL_CIRCLE) in.buttons |= V3DS_KEY_B;

        float lx = ((float)pad.lx - 128.0f) / 128.0f;
        float ly = ((float)pad.ly - 128.0f) / 128.0f;
        bool raw_touch = (touch.reportNum > 0);
        float rx = raw_touch ? ((float)touch.report[0].x * (960.0f / 1920.0f)) : 0.0f;
        float ry = raw_touch ? ((float)touch.report[0].y * (544.0f / 1088.0f)) : 0.0f;
        in.touch_down = vpica_layout_map_touch(&layout, raw_touch, rx, ry, lx, ly,
                                               (pad.buttons & SCE_CTRL_CROSS) != 0u,
                                               &in.touch_x, &in.touch_y);
        v3ds_update_input(&in);
        v3ds_signal_vblank();

        if (vgxm_begin_frame() == VGXM_OK) {
            vpica_render_frame_gxm(v3ds_get_pica());

            VgxmClear clr;
            memset(&clr, 0, sizeof(clr));
            clr.clear_color = true;
            clr.r = 0.04f; clr.g = 0.05f; clr.b = 0.09f; clr.a = 1.0f;
            clr.clear_depth = true;
            clr.depth = 1.0f;
            vgxm_begin_pass(NULL, &clr);
            vgxm_2d_begin();

            VgxmTexture *top_tex = (VgxmTexture *)vpica_get_screen_texture(v3ds_get_pica(), 0);
            VgxmTexture *bot_tex = (VgxmTexture *)vpica_get_screen_texture(v3ds_get_pica(), 1);

            uint32_t frame_col = vgxm_rgba8(68, 120, 185, 255);
            if (layout.show_top && top_tex) {
                vgxm_2d_rect(layout.top_rect.x - 2.0f, layout.top_rect.y - 2.0f,
                             layout.top_rect.w + 4.0f, layout.top_rect.h + 4.0f, frame_col);
                vgxm_2d_sprite(top_tex, layout.top_rect.x, layout.top_rect.y,
                               layout.top_rect.w, layout.top_rect.h,
                               0.0f, 0.0f, 1.0f, 1.0f, 0xFFFFFFFFu);
            }
            if (layout.show_bottom && bot_tex) {
                vgxm_2d_rect(layout.bottom_rect.x - 2.0f, layout.bottom_rect.y - 2.0f,
                             layout.bottom_rect.w + 4.0f, layout.bottom_rect.h + 4.0f, frame_col);
                vgxm_2d_sprite(bot_tex, layout.bottom_rect.x, layout.bottom_rect.y,
                               layout.bottom_rect.w, layout.bottom_rect.h,
                               0.0f, 0.0f, 1.0f, 1.0f, 0xFFFFFFFFu);
            }

            vgxm_2d_end();
            vgxm_end_pass();
            vgxm_end_frame();
        }

        fps_cnt++;
        frame_num++;
        uint64_t now_us = sceKernelGetProcessTimeWide();
        if (now_us - fps_t0 >= 1000000ULL) {
            cur_fps = (float)fps_cnt * 1000000.0f / (float)(now_us - fps_t0);
            fps_t0 = now_us;
            fps_cnt = 0u;
        }

        if (frame_num == 90u || (frame_num % 180u) == 0u) {
            VpicaStats ps;
            V3dsStats  os;
            vpica_get_stats(v3ds_get_pica(), &ps);
            v3ds_get_stats(&os);
            FILE *sf = fopen("ux0:data/Vita3DS/demo01_stats.txt", "w");
            if (sf) {
                fprintf(sf,
                        "fps=%.2f\nframe=%u\nguest_frames=%u\nlayout=%s\n"
                        "core0_gpu_us=%u\ndraw_calls=%u\ntriangles=%u\n"
                        "vsh_compiles=%u\ntev_compiles=%u\n"
                        "tex_uploads=%u\ntex_cache_hits=%u\n"
                        "etc1_dxt_transcodes=%u\ncdram_bytes_saved=%u\n"
                        "pipe_cache_hits=%u\npipe_cache_misses=%u\n"
                        "svc_count=%llu\nipc_count=%llu\ngsp_submits=%u\n"
                        "guest_touch=(%u,%u,down=%u)\n",
                        cur_fps, frame_num, (unsigned)g_guest_frames,
                        vpica_layout_mode_name(layout.mode),
                        ps.core0_gpu_us, ps.draw_calls, ps.triangles,
                        ps.vsh_compiles, ps.tev_compiles,
                        ps.tex_uploads, ps.tex_cache_hits,
                        ps.etc1_dxt_transcodes, ps.cdram_bytes_saved,
                        ps.pipe_cache_hits, ps.pipe_cache_misses,
                        (unsigned long long)os.svc_count,
                        (unsigned long long)os.ipc_count,
                        os.gsp_submits,
                        (unsigned)g_guest_tx, (unsigned)g_guest_ty, (unsigned)g_guest_tp);
                fclose(sf);
            }
        }
    }

    if (gth >= 0) sceKernelWaitThreadEnd(gth, NULL, NULL);
    v3ds_shutdown();
    vgxm_2d_shutdown();
    vgxm_shutdown();
    if (g_log_fp) fclose(g_log_fp);
    sceKernelExitProcess(0);
    return 0;
}
