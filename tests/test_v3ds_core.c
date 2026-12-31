/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "vita3ds/v3ds_os.h"

static void wr_u16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}

static void wr_u32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

int main(void) {
    V3dsConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.language = 1; /* EN */
    cfg.region   = 1; /* USA */
    assert(v3ds_init(&cfg));

    /* 1. Test SVC 0x01 ControlMemory (Commit heap & linear) */
    V3dsCpu cpu;
    memset(&cpu, 0, sizeof(cpu));
    cpu.tls_va = V3DS_VA_TLS_BASE;

    /* Commit 64 KiB regular heap at 0x08000000 */
    cpu.r[0] = 3u; /* MEMOP_COMMIT */
    cpu.r[1] = V3DS_VA_HEAP;
    cpu.r[3] = 0x10000u;
    v3ds_svc_call(&cpu, 0x01);
    assert(cpu.r[0] == 0u);
    assert(cpu.r[1] == V3DS_VA_HEAP);

    /* Branchless inline page-table load/store + LDREX/STREX atomics */
    v3ds_st32(V3DS_VA_HEAP + 0x100u, 0xCAFEBABEu);
    assert(v3ds_ld32(V3DS_VA_HEAP + 0x100u) == 0xCAFEBABEu);
    assert(v3ds_ldrex32(&cpu, V3DS_VA_HEAP + 0x100u) == 0xCAFEBABEu);
    assert(v3ds_strex32(&cpu, V3DS_VA_HEAP + 0x100u, 0xDEADBEEFu) == 0u);
    assert(v3ds_ld32(V3DS_VA_HEAP + 0x100u) == 0xDEADBEEFu);

    /* Commit 64 KiB linear memory & verify VA->PA->host roundtrip */
    cpu.r[0] = 0x10003u; /* MEMOP_COMMIT | MEMOP_LINEAR */
    cpu.r[1] = 0u;
    cpu.r[3] = 0x10000u;
    v3ds_svc_call(&cpu, 0x01);
    assert(cpu.r[0] == 0u);
    uint32_t lin_va = cpu.r[1];
    assert(lin_va == V3DS_VA_LINEAR);
    v3ds_st32(lin_va + 0x20u, 0x12345678u);
    uint32_t pa = v3ds_va_to_pa(lin_va + 0x20u);
    uint32_t *host_p = (uint32_t *)v3ds_phys_to_host(pa, 4u, NULL);
    assert(host_p && *host_p == 0x12345678u);

    /* 2. Test SVC 0x2D ConnectToPort("srv:") + GetServiceHandle("gsp::Gpu") */
    memcpy(v3ds_va_to_host(V3DS_VA_HEAP + 0x200u), "srv:", 5u);
    cpu.r[1] = V3DS_VA_HEAP + 0x200u;
    v3ds_svc_call(&cpu, 0x2D);
    assert(cpu.r[0] == 0u);
    uint32_t h_srv = cpu.r[1];
    assert(h_srv != 0u);

    uint32_t *cmd = (uint32_t *)v3ds_va_to_host(cpu.tls_va + 0x80u);
    cmd[0] = 0x00050100u; /* GetServiceHandle */
    memcpy(&cmd[1], "gsp::Gpu", 8u);
    cmd[3] = 8u;
    cpu.r[0] = h_srv;
    v3ds_svc_call(&cpu, 0x32);
    assert(cpu.r[0] == 0u);
    assert(cmd[1] == 0u);
    uint32_t h_gsp = cmd[3];
    assert(h_gsp != 0u);

    /* 3. Test GSP RegisterInterruptRelayQueue + SubmitGxCommand -> VitaPICA */
    cpu.r[1] = 0u; /* reset_type = one-shot */
    v3ds_svc_call(&cpu, 0x17); /* CreateEvent */
    assert(cpu.r[0] == 0u);
    uint32_t h_irq_ev = cpu.r[1];

    cmd[0] = 0x00130042u; /* RegisterInterruptRelayQueue */
    cmd[1] = 1u;
    cmd[2] = 0u;
    cmd[3] = h_irq_ev;
    cpu.r[0] = h_gsp;
    v3ds_svc_call(&cpu, 0x32);
    assert(cmd[1] == 0u);
    uint32_t h_gsp_mem = cmd[4];
    assert(h_gsp_mem != 0u);

    /* Map GSP shared memory at 0x10010000 */
    cpu.r[0] = h_gsp_mem;
    cpu.r[1] = 0x10010000u;
    cpu.r[2] = 3u;
    cpu.r[3] = 3u;
    v3ds_svc_call(&cpu, 0x1F); /* MapMemoryBlock */
    assert(cpu.r[0] == 0u);

    /* Build a real PICA200 command list in linear RAM: set NUMVERTICES=3, DRAWARRAYS, FINALIZE */
    uint32_t cmdbuf_va = lin_va + 0x1000u;
    uint32_t *pica_cmds = (uint32_t *)v3ds_va_to_host(cmdbuf_va);
    /* Packet format: word0 = value, word1 = reg | (mask << 16) | (extra << 20) */
    pica_cmds[0] = 3u;
    pica_cmds[1] = GPUREG_NUMVERTICES | (0xFu << 16);
    pica_cmds[2] = 1u;
    pica_cmds[3] = GPUREG_DRAWARRAYS | (0xFu << 16);
    pica_cmds[4] = 0x12345678u;
    pica_cmds[5] = GPUREG_FINALIZE | (0xFu << 16);

    /* Enqueue GSP SubmitGxCommand (cmd_id = 0x01) in GSP shared memory */
    uint8_t *gsp_q = (uint8_t *)v3ds_va_to_host(0x10010000u) + 0x800u;
    gsp_q[0] = 0u; /* idx */
    gsp_q[1] = 1u; /* cnt */
    uint32_t *q0 = (uint32_t *)(gsp_q + 0x20u);
    q0[0] = 0x01u; /* SubmitGxCommand */
    q0[1] = cmdbuf_va;
    q0[2] = 6u * 4u;

    /* TriggerCmdReqQueue (0x000C) */
    cmd[0] = 0x000C0000u;
    cpu.r[0] = h_gsp;
    v3ds_svc_call(&cpu, 0x32);
    assert(cmd[1] == 0u);

    VpicaStats pstats;
    vpica_get_stats(v3ds_get_pica(), &pstats);
    assert(pstats.draw_calls == 1u);
    assert(pstats.triangles == 1u);

    V3dsStats ostats;
    v3ds_get_stats(&ostats);
    assert(ostats.gsp_submits == 1u);

    /* 4. Test clean-room .3dsx loader with absolute relocation */
    uint8_t tdsx[256];
    memset(tdsx, 0, sizeof(tdsx));
    memcpy(tdsx, "3DSX", 4u);
    wr_u16(tdsx + 4u, 32u); /* hdr_size */
    wr_u16(tdsx + 6u, 8u);  /* reloc_hdr_size */
    wr_u32(tdsx + 16u, 8u); /* code_sz = 2 words */
    wr_u32(tdsx + 20u, 4u); /* ro_sz = 1 word */
    wr_u32(tdsx + 24u, 4u); /* data_bss_sz = 4 */
    wr_u32(tdsx + 28u, 0u); /* bss_sz = 0 */
    /* Reloc header for code: 1 abs reloc, 0 rel reloc */
    wr_u32(tdsx + 32u, 1u);
    /* Segments start at 32 + 24 = 56 */
    wr_u32(tdsx + 56u, 0xE12FFF1Eu); /* BX lr */
    wr_u32(tdsx + 60u, 0x00001000u); /* Relocated ptr -> start of rodata (code_al = 0x1000) */
    wr_u32(tdsx + 64u, 0x55AA1234u); /* rodata word */
    wr_u32(tdsx + 68u, 0x778899AAu); /* data word */
    /* Code abs reloc entry at 72: skip=1 word, patch=1 word */
    wr_u16(tdsx + 72u, 1u);
    wr_u16(tdsx + 74u, 1u);

    V3ds3dsxInfo xinfo;
    assert(v3ds_load_3dsx_memory(tdsx, 76u, V3DS_VA_CODE, &xinfo));
    assert(xinfo.code_size == 8u && xinfo.rodata_size == 4u && xinfo.data_size == 4u);
    assert(v3ds_ld32(V3DS_VA_CODE + 0u) == 0xE12FFF1Eu);
    assert(v3ds_ld32(V3DS_VA_CODE + 4u) == V3DS_VA_CODE + 0x1000u);
    assert(v3ds_ld32(V3DS_VA_CODE + 0x1000u) == 0x55AA1234u);
    assert(v3ds_ld32(V3DS_VA_CODE + 0x2000u) == 0x778899AAu);

    /* 5. Test ARM ALU flags */
    assert(v3ds_add_flags(&cpu, 0xFFFFFFFFu, 1u, 0u) == 0u);
    assert(cpu.zf == 1 && cpu.cf == 1 && cpu.nf == 0 && cpu.vf == 0);
    assert(v3ds_sub_flags(&cpu, 5u, 5u, 1u) == 0u);
    assert(cpu.zf == 1 && cpu.cf == 1);

    v3ds_shutdown();
    printf("test_v3ds_core OK\n");
    return 0;
}
