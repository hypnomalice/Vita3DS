/* SPDX-License-Identifier: MIT */
#include "v3ds_internal.h"

#include <stdlib.h>
#include <string.h>

typedef struct V3dsY2rState {
    uint32_t in_fmt;
    uint32_t out_fmt;
    uint32_t rotation;
    uint32_t block_align;
    uint32_t line_width;
    uint32_t num_lines;
    uint32_t alpha;
    uint32_t src_y_va, src_y_unit, src_y_gap;
    uint32_t src_u_va, src_u_unit, src_u_gap;
    uint32_t src_v_va, src_v_unit, src_v_gap;
    uint32_t dst_va, dst_size, dst_unit, dst_gap;
    bool     irq_enabled;
} V3dsY2rState;

static V3dsY2rState g_y2r;
static uint8_t     g_clamp8[1024];
static int16_t     g_v_to_r[256];
static int16_t     g_u_to_g[256];
static int16_t     g_v_to_g[256];
static int16_t     g_u_to_b[256];
static bool        g_y2r_logged_first = false;

static const uint8_t kMorton8x8[64] = {
     0,  1,  4,  5, 16, 17, 20, 21,
     2,  3,  6,  7, 18, 19, 22, 23,
     8,  9, 12, 13, 24, 25, 28, 29,
    10, 11, 14, 15, 26, 27, 30, 31,
    32, 33, 36, 37, 48, 49, 52, 53,
    34, 35, 38, 39, 50, 51, 54, 55,
    40, 41, 44, 45, 56, 57, 60, 61,
    42, 43, 46, 47, 58, 59, 62, 63
};

void v3ds_y2r_init(void) {
    memset(&g_y2r, 0, sizeof(g_y2r));
    g_y2r.alpha = 255u;
    g_y2r_logged_first = false;
    for (int i = 0; i < 1024; ++i) {
        int v = i - 256;
        g_clamp8[i] = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
    }
    for (int i = 0; i < 256; ++i) {
        int c = i - 128;
        g_v_to_r[i] = (int16_t)((359 * c) >> 8);
        g_u_to_g[i] = (int16_t)((-88 * c) >> 8);
        g_v_to_g[i] = (int16_t)((-183 * c) >> 8);
        g_u_to_b[i] = (int16_t)((454 * c) >> 8);
    }
}

static inline void write_pixel(uint8_t *o, uint32_t out_fmt, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (out_fmt == 0u /* RGBA8 */) {
        o[0] = a; o[1] = b; o[2] = g; o[3] = r;
    } else if (out_fmt == 1u /* RGB8 */) {
        o[0] = b; o[1] = g; o[2] = r;
    } else if (out_fmt == 2u /* RGB5A1 */) {
        uint16_t p = (uint16_t)(((r >> 3) << 11) | ((g >> 3) << 6) | ((b >> 3) << 1) | (a ? 1u : 0u));
        o[0] = (uint8_t)(p & 0xFFu);
        o[1] = (uint8_t)(p >> 8);
    } else { /* RGB565 */
        uint16_t p = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
        o[0] = (uint8_t)(p & 0xFFu);
        o[1] = (uint8_t)(p >> 8);
    }
}

static void y2r_convert_now(void) {
    uint32_t w = g_y2r.line_width;
    uint32_t h = g_y2r.num_lines;
    if (w == 0u || h == 0u || w > 1024u || h > 1024u || !g_y2r.src_y_va || !g_y2r.dst_va) {
        v3ds_event_signal(g_v3ds.h_y2r_done_event);
        return;
    }

    const uint8_t *yp = (const uint8_t *)v3ds_va_to_host(g_y2r.src_y_va);
    const uint8_t *up = g_y2r.src_u_va ? (const uint8_t *)v3ds_va_to_host(g_y2r.src_u_va) : NULL;
    const uint8_t *vp = g_y2r.src_v_va ? (const uint8_t *)v3ds_va_to_host(g_y2r.src_v_va) : NULL;
    uint8_t *dst      = (uint8_t *)v3ds_va_to_host(g_y2r.dst_va);
    if (!yp || !dst) {
        v3ds_event_signal(g_v3ds.h_y2r_done_event);
        return;
    }

    if (!g_y2r_logged_first) {
        g_y2r_logged_first = true;
        v3ds_logf("[Y2R] first convert: %ux%u in=%u out=%u rot=%u blk=%u dst_u=%u dst_g=%u | Y(u=%u g=%u) U(u=%u g=%u) V(u=%u g=%u)\n",
                  w, h, g_y2r.in_fmt, g_y2r.out_fmt, g_y2r.rotation, g_y2r.block_align,
                  g_y2r.dst_unit, g_y2r.dst_gap,
                  g_y2r.src_y_unit, g_y2r.src_y_gap,
                  g_y2r.src_u_unit, g_y2r.src_u_gap,
                  g_y2r.src_v_unit, g_y2r.src_v_gap);
    }

    uint8_t alpha = (uint8_t)(g_y2r.alpha & 0xFFu);
    uint32_t out_fmt = g_y2r.out_fmt;
    uint32_t rot = g_y2r.rotation;
    uint32_t bpp = (out_fmt == 0u) ? 4u : ((out_fmt == 1u) ? 3u : 2u);

    /* Determine source row strides (planar YUV420 / YUV422) */
    uint32_t y_stride = w;
    if (g_y2r.src_y_unit > 0u && g_y2r.src_y_unit <= w) {
        y_stride = w + g_y2r.src_y_gap;
    }
    uint32_t uv_w = w >> 1;
    uint32_t u_stride = (g_y2r.src_u_unit > 0u && g_y2r.src_u_unit <= uv_w) ? (uv_w + g_y2r.src_u_gap) : uv_w;
    uint32_t v_stride = (g_y2r.src_v_unit > 0u && g_y2r.src_v_unit <= uv_w) ? (uv_w + g_y2r.src_v_gap) : uv_w;
    bool is_422 = (g_y2r.in_fmt == 0u || g_y2r.in_fmt == 2u);

    /* Fast cache-friendly 8x8 tile path for BLOCK_8_BY_8 with 8-aligned dimensions (Mobiclip .moflex!) */
    if (g_y2r.block_align == 1u && (w & 7u) == 0u && (h & 7u) == 0u && up && vp) {
        uint32_t dw = (rot == 1u || rot == 3u) ? h : w;
        uint32_t strip_bytes = (g_y2r.dst_unit > 0u) ? (g_y2r.dst_unit + g_y2r.dst_gap) : (dw * 8u * bpp);
        for (uint32_t by = 0; by < h; by += 8u) {
            for (uint32_t bx = 0; bx < w; bx += 8u) {
                /* Compute destination 8x8 tile base pointer once per 64-pixel tile */
                uint32_t dtx, dty;
                if (rot == 0u)      { dtx = bx >> 3;           dty = by >> 3; }
                else if (rot == 1u) { dtx = (h - 8u - by) >> 3; dty = bx >> 3; }
                else if (rot == 2u) { dtx = (w - 8u - bx) >> 3; dty = (h - 8u - by) >> 3; }
                else                { dtx = by >> 3;           dty = (w - 8u - bx) >> 3; }
                uint8_t *tile = dst + (size_t)dty * strip_bytes + (size_t)dtx * 64u * bpp;

                for (uint32_t ly = 0; ly < 8u; ++ly) {
                    uint32_t sy = by + ly;
                    uint32_t uvy = is_422 ? sy : (sy >> 1);
                    const uint8_t *yrow = yp + sy * y_stride + bx;
                    const uint8_t *urow = up + uvy * u_stride + (bx >> 1);
                    const uint8_t *vrow = vp + uvy * v_stride + (bx >> 1);
                    for (uint32_t lx = 0; lx < 8u; lx += 2u) {
                        uint8_t U = urow[lx >> 1];
                        uint8_t V = vrow[lx >> 1];
                        int rv = g_v_to_r[V] + 256;
                        int gv = g_u_to_g[U] + g_v_to_g[V] + 256;
                        int bv = g_u_to_b[U] + 256;

                        for (uint32_t k = 0; k < 2u; ++k) {
                            uint32_t px = lx + k;
                            int Y = (int)yrow[px];
                            uint8_t r = g_clamp8[Y + rv];
                            uint8_t g = g_clamp8[Y + gv];
                            uint8_t b = g_clamp8[Y + bv];

                            uint32_t dpx, dpy;
                            if (rot == 0u)      { dpx = px;      dpy = ly; }
                            else if (rot == 1u) { dpx = 7u - ly; dpy = px; }
                            else if (rot == 2u) { dpx = 7u - px; dpy = 7u - ly; }
                            else                { dpx = ly;      dpy = 7u - px; }
                            write_pixel(tile + kMorton8x8[(dpy << 3) | dpx] * bpp, out_fmt, r, g, b, alpha);
                        }
                    }
                }
            }
        }
        v3ds_event_signal(g_v3ds.h_y2r_done_event);
        return;
    }

    /* General fallback path */
    if (g_y2r.block_align == 1u /* BLOCK_8_BY_8 */) {
        uint32_t dw = (rot == 1u || rot == 3u) ? h : w;
        uint32_t strip_bytes = (g_y2r.dst_unit > 0u) ? (g_y2r.dst_unit + g_y2r.dst_gap) : (dw * 8u * bpp);
        for (uint32_t y = 0; y < h; ++y) {
            uint32_t uvy = is_422 ? y : (y >> 1);
            for (uint32_t x = 0; x < w; ++x) {
                int Y = (int)yp[y * y_stride + x];
                uint8_t U = up ? up[uvy * u_stride + (x >> 1)] : 128u;
                uint8_t V = vp ? vp[uvy * v_stride + (x >> 1)] : 128u;
                uint8_t r = g_clamp8[Y + g_v_to_r[V] + 256];
                uint8_t g = g_clamp8[Y + g_u_to_g[U] + g_v_to_g[V] + 256];
                uint8_t b = g_clamp8[Y + g_u_to_b[U] + 256];

                uint32_t dx = x, dy = y;
                if (rot == 1u)      { dx = h - 1u - y; dy = x; }
                else if (rot == 2u) { dx = w - 1u - x; dy = h - 1u - y; }
                else if (rot == 3u) { dx = y;          dy = w - 1u - x; }

                uint8_t *strip = dst + (size_t)(dy >> 3) * strip_bytes;
                uint32_t idx = (dx >> 3) * 64u + kMorton8x8[((dy & 7u) << 3) | (dx & 7u)];
                write_pixel(strip + idx * bpp, out_fmt, r, g, b, alpha);
            }
        }
    } else {
        uint32_t row_bytes = (g_y2r.dst_unit > 0u) ? (g_y2r.dst_unit + g_y2r.dst_gap) : (w * bpp);
        uint32_t drb = (rot == 1u || rot == 3u) ? (h * bpp) : row_bytes;
        for (uint32_t y = 0; y < h; ++y) {
            uint32_t uvy = is_422 ? y : (y >> 1);
            for (uint32_t x = 0; x < w; ++x) {
                int Y = (int)yp[y * y_stride + x];
                uint8_t U = up ? up[uvy * u_stride + (x >> 1)] : 128u;
                uint8_t V = vp ? vp[uvy * v_stride + (x >> 1)] : 128u;
                uint8_t r = g_clamp8[Y + g_v_to_r[V] + 256];
                uint8_t g = g_clamp8[Y + g_u_to_g[U] + g_v_to_g[V] + 256];
                uint8_t b = g_clamp8[Y + g_u_to_b[U] + 256];

                uint32_t dx = x, dy = y;
                if (rot == 1u)      { dx = h - 1u - y; dy = x; }
                else if (rot == 2u) { dx = w - 1u - x; dy = h - 1u - y; }
                else if (rot == 3u) { dx = y;          dy = w - 1u - x; }
                write_pixel(dst + (size_t)dy * drb + (size_t)dx * bpp, out_fmt, r, g, b, alpha);
            }
        }
    }
    v3ds_event_signal(g_v3ds.h_y2r_done_event);
}

void v3ds_y2r_handle_ipc(V3dsCpu *cpu, uint32_t *cmd) {
    (void)cpu;
    uint16_t id = (uint16_t)(cmd[0] >> 16);
    switch (id) {
    case 0x0001: g_y2r.in_fmt      = cmd[1] & 0xFFu; break;
    case 0x0002: cmd[0] = 0x00020080u; cmd[1] = 0u; cmd[2] = g_y2r.in_fmt; return;
    case 0x0003: g_y2r.out_fmt     = cmd[1] & 0xFFu; break;
    case 0x0004: cmd[0] = 0x00040080u; cmd[1] = 0u; cmd[2] = g_y2r.out_fmt; return;
    case 0x0005: g_y2r.rotation    = cmd[1] & 0xFFu; break;
    case 0x0006: cmd[0] = 0x00060080u; cmd[1] = 0u; cmd[2] = g_y2r.rotation; return;
    case 0x0007: g_y2r.block_align = cmd[1] & 0xFFu; break;
    case 0x0008: cmd[0] = 0x00080080u; cmd[1] = 0u; cmd[2] = g_y2r.block_align; return;
    case 0x000D: g_y2r.irq_enabled = ((cmd[1] & 0xFFu) != 0u); break;
    case 0x000F: /* GetTransferEndEvent */
        cmd[0] = 0x000F0042u;
        cmd[1] = 0u;
        cmd[2] = 0x00u; /* Copy handle */
        cmd[3] = g_v3ds.h_y2r_done_event;
        return;
    case 0x0010: /* SetSendingY */
        g_y2r.src_y_va = cmd[1]; g_y2r.src_y_unit = cmd[3] & 0xFFFFu; g_y2r.src_y_gap = cmd[4] & 0xFFFFu;
        break;
    case 0x0011: /* SetSendingU */
        g_y2r.src_u_va = cmd[1]; g_y2r.src_u_unit = cmd[3] & 0xFFFFu; g_y2r.src_u_gap = cmd[4] & 0xFFFFu;
        break;
    case 0x0012: /* SetSendingV */
        g_y2r.src_v_va = cmd[1]; g_y2r.src_v_unit = cmd[3] & 0xFFFFu; g_y2r.src_v_gap = cmd[4] & 0xFFFFu;
        break;
    case 0x0013: /* SetSendingYUYV */
        g_y2r.src_y_va = cmd[1]; g_y2r.src_y_unit = cmd[3] & 0xFFFFu; g_y2r.src_y_gap = cmd[4] & 0xFFFFu;
        break;
    case 0x0014: case 0x0015: case 0x0016: case 0x0017: /* IsFinishedSending* */
        cmd[0] = ((uint32_t)id << 16) | 0x0080u; cmd[1] = 0u; cmd[2] = 1u; return;
    case 0x0018: /* SetReceiving */
        g_y2r.dst_va = cmd[1]; g_y2r.dst_size = cmd[2]; g_y2r.dst_unit = cmd[3] & 0xFFFFu; g_y2r.dst_gap = cmd[4] & 0xFFFFu;
        break;
    case 0x0019: /* IsFinishedReceiving */
        cmd[0] = 0x00190080u; cmd[1] = 0u; cmd[2] = 1u; return;
    case 0x001A: g_y2r.line_width = cmd[1] & 0xFFFFu; break;
    case 0x001B: cmd[0] = 0x001B0080u; cmd[1] = 0u; cmd[2] = g_y2r.line_width; return;
    case 0x001C: g_y2r.num_lines  = cmd[1] & 0xFFFFu; break;
    case 0x001D: cmd[0] = 0x001D0080u; cmd[1] = 0u; cmd[2] = g_y2r.num_lines; return;
    case 0x0022: g_y2r.alpha      = cmd[1] & 0xFFFFu; break;
    case 0x0026: /* StartConversion */
        y2r_convert_now();
        break;
    case 0x0027: /* StopConversion */
        break;
    case 0x0028: /* IsBusyConversion */
        cmd[0] = 0x00280080u;
        cmd[1] = 0u;
        cmd[2] = 0u; /* Not busy */
        return;
    case 0x0029: /* SetPackageParameter */
        g_y2r.in_fmt      =  cmd[1]        & 0xFFu;
        g_y2r.out_fmt     = (cmd[1] >> 8)  & 0xFFu;
        g_y2r.rotation    = (cmd[1] >> 16) & 0xFFu;
        g_y2r.block_align = (cmd[1] >> 24) & 0xFFu;
        g_y2r.line_width  =  cmd[2]        & 0xFFFFu;
        g_y2r.num_lines   = (cmd[2] >> 16) & 0xFFFFu;
        g_y2r.alpha       = (cmd[3] >> 16) & 0xFFFFu;
        break;
    case 0x002A: /* PingProcess */
        cmd[0] = 0x002A0080u; cmd[1] = 0u; cmd[2] = 1u; return;
    case 0x002B: /* DriverInitialize */
    case 0x002C: /* DriverFinalize */
        break;
    default:
        break;
    }
    cmd[0] = ((uint32_t)id << 16) | 0x0040u;
    cmd[1] = 0u;
}
