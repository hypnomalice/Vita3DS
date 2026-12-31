/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include <vita3ds/v3ds_os.h>
#include "gen_meta.h"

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

int main(void) {
    V3dsConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.language = 1;
    cfg.region   = 1;
    assert(v3ds_init(&cfg));

    /* Load the real .3dsx binary into 3DS guest memory & register lifted ARM11 table */
    V3ds3dsxInfo xinfo;
    assert(v3ds_load_3dsx_file(V3DS_TEST_3DSX_PATH, V3DS_GEN_TEXT_ADDR, &xinfo));
    v3ds_gen_register_table();
    assert(V3DS_GEN_FN_COUNT == 2u);

    /* Commit a small heap page for GuestState */
    V3dsCpu cpu;
    memset(&cpu, 0, sizeof(cpu));
    cpu.tls_va  = V3DS_VA_TLS_BASE;
    cpu.r[13]   = V3DS_VA_STACK_TOP - 0x1000u;
    cpu.running = true;

    cpu.r[0] = 3u; /* MEMOP_COMMIT */
    cpu.r[1] = V3DS_VA_HEAP;
    cpu.r[3] = 0x1000u;
    v3ds_svc_call(&cpu, 0x01);
    assert(cpu.r[0] == 0u);

    uint32_t st_va = V3DS_VA_HEAP;
    GuestState *st = (GuestState *)v3ds_va_to_host(st_va);
    memset(st, 0, sizeof(*st));
    st->yaw_step   = 0.05f;
    st->pitch_step = 0.025f;

    /* 1. Execute lifted ARMv6K fn_00100000 (guest_init_3ds_os)! */
    cpu.r[0] = st_va;
    cpu.r[14] = 0u;
    v3ds_call_indirect(&cpu, V3DS_GEN_TEXT_ADDR);

    assert(st->linear_va == V3DS_VA_LINEAR);
    assert(st->h_srv != 0u);
    assert(st->h_gsp != 0u);
    assert(st->gsp_shmem_va == 0x10010000u);
    assert(st->hid_shmem_va == 0x10020000u);

    /* Push live touch input into 3DS HID shared memory */
    V3dsInputState inp;
    memset(&inp, 0, sizeof(inp));
    inp.touch_down = true;
    inp.touch_x    = 160u;
    inp.touch_y    = 120u;
    v3ds_update_input(&inp);

    /* Queue a real PICA200 command list in linear RAM + GSP queue */
    uint32_t cmd_va = st->linear_va + 0x1000u;
    uint32_t *pica = (uint32_t *)v3ds_va_to_host(cmd_va);
    pica[0] = 6u;
    pica[1] = GPUREG_NUMVERTICES | (0xFu << 16);
    pica[2] = 1u;
    pica[3] = GPUREG_DRAWARRAYS | (0xFu << 16);
    pica[4] = 0x12345678u;
    pica[5] = GPUREG_FINALIZE | (0xFu << 16);

    uint8_t *gsp_q = (uint8_t *)v3ds_va_to_host(st->gsp_shmem_va) + 0x800u;
    gsp_q[0] = 0u;
    gsp_q[1] = 1u;
    uint32_t *q0 = (uint32_t *)(gsp_q + 0x20u);
    q0[0] = 0x01u; /* SubmitGxCommand */
    q0[1] = cmd_va;
    q0[2] = 6u * 4u;

    /* Find second lifted function (guest_frame_step) in dispatch table */
    uint32_t step_va = 0u;
    for (uint32_t off = 4u; off < V3DS_GEN_TEXT_SIZE; off += 4u) {
        if (g_v3ds_fn_table[off >> 2] != NULL) {
            step_va = V3DS_GEN_TEXT_ADDR + off;
            break;
        }
    }
    assert(step_va != 0u);

    /* 2. Execute lifted ARMv6K + VFPv2 guest_frame_step() 3 times! */
    for (int f = 0; f < 3; ++f) {
        if (f > 0) {
            gsp_q[0] = 0u;
            gsp_q[1] = 1u;
        }
        cpu.r[0] = st_va;
        cpu.r[14] = 0u;
        v3ds_call_indirect(&cpu, step_va);
    }

    assert(st->frame_count == 3u);
    assert(fabsf(st->yaw - 0.15f) < 1e-5f);
    assert(fabsf(st->pitch - 0.075f) < 1e-5f);
    assert((st->touch_xy & 0xFFFFu) == 160u);
    assert(((st->touch_xy >> 16) & 0xFFFFu) == 120u);
    assert(st->touch_pressed == 1u);

    VpicaStats ps;
    vpica_get_stats(v3ds_get_pica(), &ps);
    assert(ps.draw_calls == 3u);
    assert(ps.triangles == 6u);

    V3dsStats os;
    v3ds_get_stats(&os);
    assert(os.gsp_submits == 3u);
    assert(os.svc_count >= 10u);

    v3ds_shutdown();
    printf("test_v3ds_recomp E2E OK (lifted ARMv6K+VFPv2 .3dsx -> SVCs -> GSP -> VitaPICA: %u draws, %u tris)\n",
           ps.draw_calls, ps.triangles);
    return 0;
}
