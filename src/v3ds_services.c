/* SPDX-License-Identifier: MIT */
#include "v3ds_internal.h"

#include <stdlib.h>
#include <string.h>

static V3dsSvcKind classify_service(const char *name) {
    if (strncmp(name, "gsp::Gpu", 8) == 0) return V3DS_SVC_GSP_GPU;
    if (strncmp(name, "gsp::Lcd", 8) == 0) return V3DS_SVC_GSP_LCD;
    if (strncmp(name, "hid:USER", 8) == 0) return V3DS_SVC_HID_USER;
    if (strncmp(name, "APT:U",    5) == 0) return V3DS_SVC_APT_U;
    if (strncmp(name, "cfg:u",    5) == 0) return V3DS_SVC_CFG_U;
    if (strncmp(name, "fs:USER",  7) == 0) return V3DS_SVC_FS_USER;
    if (strncmp(name, "dsp::DSP", 8) == 0) return V3DS_SVC_DSP_DSP;
    if (strncmp(name, "y2r:u",    5) == 0) return V3DS_SVC_Y2R_U;
    if (strncmp(name, "ptm:u",    5) == 0) return V3DS_SVC_PTM_U;
    if (strncmp(name, "ndm:u",    5) == 0) return V3DS_SVC_NDM_U;
    return V3DS_SVC_STUB;
}

static void handle_srv_ipc(uint32_t *cmd) {
    uint16_t id = (uint16_t)(cmd[0] >> 16);
    switch (id) {
    case 0x0001: /* RegisterClient */
        cmd[0] = 0x00010040u;
        cmd[1] = 0u;
        break;
    case 0x0002: /* EnableNotification */ {
        uint32_t h = v3ds_handle_alloc(V3DS_OBJ_EVENT);
        cmd[0] = 0x00020042u;
        cmd[1] = 0u;
        cmd[2] = 0x00u;
        cmd[3] = h;
        break;
    }
    case 0x0005: /* GetServiceHandle */ {
        char sname[12];
        memset(sname, 0, sizeof(sname));
        memcpy(sname, &cmd[1], 8u);
        uint32_t h = v3ds_handle_alloc(V3DS_OBJ_SESSION);
        V3dsObject *o = v3ds_handle_get(h);
        if (o) {
            o->svc_kind = classify_service(sname);
            memcpy(o->svc_name, sname, 9u);
        }
        v3ds_logf("[SRV] GetServiceHandle('%s') -> 0x%X\n", sname, h);
        cmd[0] = 0x00050042u;
        cmd[1] = 0u;
        cmd[2] = 0x10u; /* Move handle */
        cmd[3] = h;
        break;
    }
    default:
        cmd[0] = ((uint32_t)id << 16) | 0x0040u;
        cmd[1] = 0u;
        break;
    }
}

static void process_gsp_cmd_queue(void) {
    if (!g_v3ds.gsp_shmem_host || !g_v3ds.pica) return;
    /* GSP SharedMem layout: thread 0 cmd queue starts at offset 0x800 (header 32B + 15x32B cmds) */
    uint8_t *q = g_v3ds.gsp_shmem_host + 0x800u;
    uint8_t idx = q[0];
    uint8_t cnt = q[1];
    while (cnt > 0u) {
        uint32_t *c = (uint32_t *)(q + 0x20u + (idx % 15u) * 0x20u);
        uint32_t cid = c[0] & 0xFFu;
        switch (cid) {
        case 0x00: /* RequestDMA */ {
            const void *src = v3ds_va_to_host(c[1]);
            void       *dst = v3ds_va_to_host(c[2]);
            if (src && dst && c[3]) memcpy(dst, src, c[3]);
            v3ds_gsp_push_irq(6u); /* DMA */
            break;
        }
        case 0x01: /* SubmitGxCommand (PICA200 command list!) */ {
            uint32_t va = c[1];
            uint32_t sz = c[2];
            const uint32_t *words = (const uint32_t *)v3ds_va_to_host(va);
            if (words && sz >= 8u) {
                g_v3ds.stats.gsp_submits++;
                vpica_process_cmdlist(g_v3ds.pica, words, sz >> 2);
            } else {
                v3ds_gsp_push_irq(5u); /* P3D */
            }
            break;
        }
        case 0x02: /* MemoryFill */ {
            vpica_memory_fill(g_v3ds.pica, v3ds_va_to_pa(c[1]), v3ds_va_to_pa(c[3]), c[2], c[7] & 0xFFFFu);
            v3ds_gsp_push_irq(0u); /* PSC0 */
            if (c[4] && c[6]) {
                vpica_memory_fill(g_v3ds.pica, v3ds_va_to_pa(c[4]), v3ds_va_to_pa(c[6]), c[5], c[7] >> 16);
                v3ds_gsp_push_irq(1u); /* PSC1 */
            }
            break;
        }
        case 0x03: /* DisplayTransfer */
            vpica_display_transfer(g_v3ds.pica, v3ds_va_to_pa(c[1]), v3ds_va_to_pa(c[2]), c[3], c[4], c[5]);
            v3ds_gsp_push_irq(4u); /* PPF */
            break;
        case 0x04: /* TextureCopy */
            vpica_texture_copy(g_v3ds.pica, v3ds_va_to_pa(c[1]), v3ds_va_to_pa(c[2]), c[3], c[4], c[5], c[6]);
            v3ds_gsp_push_irq(4u); /* PPF */
            break;
        default:
            break;
        }
        idx = (uint8_t)((idx + 1u) % 15u);
        cnt--;
    }
    q[0] = idx;
    q[1] = 0u;
}

static void handle_gsp_gpu_ipc(uint32_t *cmd) {
    uint16_t id = (uint16_t)(cmd[0] >> 16);
    switch (id) {
    case 0x0001: /* WriteHWRegs */
    case 0x0002: /* WriteHWRegsWithMask */
    case 0x0004: /* ReadHWRegs */
    case 0x0008: /* FlushDataCache */
    case 0x0009: /* InvalidateDataCache */
    case 0x0016: /* AcquireRight */
    case 0x0017: /* ReleaseRight */
    case 0x0018: /* ImportDisplayBuf */
    case 0x0011: /* SetLcdForceBlack */
        cmd[0] = ((uint32_t)id << 16) | 0x0040u;
        cmd[1] = 0u;
        break;
    case 0x0005: /* SetBufferSwap */ {
        int screen_id = (int)(cmd[1] & 1u);
        uint32_t fb_left = cmd[3];
        uint32_t fmt     = cmd[6] & 7u;
        uint32_t pa      = v3ds_va_to_pa(fb_left);
        if (g_v3ds.pica && pa) {
            vpica_set_screen_fb_paddr(g_v3ds.pica, screen_id, pa, screen_id ? 320u : 400u, 240u, fmt);
        }
        cmd[0] = 0x00050040u;
        cmd[1] = 0u;
        break;
    }
    case 0x000C: /* TriggerCmdReqQueue */
        process_gsp_cmd_queue();
        cmd[0] = 0x000C0040u;
        cmd[1] = 0u;
        break;
    case 0x0013: /* RegisterInterruptRelayQueue */ {
        g_v3ds.h_gsp_irq_event = cmd[3];
        V3dsObject *ogsp = v3ds_handle_get(g_v3ds.h_gsp_shmem);
        g_v3ds.gsp_irq_shmem_va = ogsp ? ogsp->shmem_va : 0u;
        cmd[0] = 0x00130082u;
        cmd[1] = 0u;
        cmd[2] = 0u; /* thread_id = 0 */
        cmd[3] = 0x00u; /* Copy handle */
        cmd[4] = g_v3ds.h_gsp_shmem;
        break;
    }
    default:
        cmd[0] = ((uint32_t)id << 16) | 0x0040u;
        cmd[1] = 0u;
        break;
    }
}

static void handle_hid_ipc(uint32_t *cmd) {
    uint16_t id = (uint16_t)(cmd[0] >> 16);
    if (id == 0x000A /* GetIPCHandles */) {
        cmd[0] = 0x000A0047u;
        cmd[1] = 0u;
        cmd[2] = 0x14000000u; /* 6 copy handles */
        cmd[3] = g_v3ds.h_hid_shmem;
        for (int i = 0; i < 5; ++i) cmd[4 + i] = g_v3ds.h_hid_events[i];
        return;
    }
    cmd[0] = ((uint32_t)id << 16) | 0x0040u;
    cmd[1] = 0u;
}

static void handle_apt_ipc(uint32_t *cmd) {
    uint16_t id = (uint16_t)(cmd[0] >> 16);
    switch (id) {
    case 0x0001: /* GetLockHandle */
        cmd[0] = 0x000100C2u;
        cmd[1] = 0u;
        cmd[2] = 0u; /* attr */
        cmd[3] = 0u; /* power state */
        cmd[4] = 0x00u;
        cmd[5] = g_v3ds.h_apt_lock;
        break;
    case 0x0002: /* Initialize */
        v3ds_event_signal(g_v3ds.h_apt_resume_event);
        cmd[0] = 0x00020043u;
        cmd[1] = 0u;
        cmd[2] = 0x04000000u; /* 2 handles */
        cmd[3] = g_v3ds.h_apt_notif_event;
        cmd[4] = g_v3ds.h_apt_resume_event;
        break;
    case 0x000C: /* InquireNotification */
        cmd[0] = 0x000C0080u;
        cmd[1] = 0u;
        cmd[2] = 0u; /* No pending notification */
        break;
    case 0x000D: /* ReceiveParameter */
    case 0x000E: /* GlanceParameter */
        cmd[0] = ((uint32_t)id << 16) | 0x0104u;
        cmd[1] = 0u;
        cmd[2] = 0x101u; /* Sender = HomeMenu */
        cmd[3] = 1u;     /* Signal = Wakeup */
        cmd[4] = 0u;     /* Param size = 0 */
        cmd[5] = 0u;
        cmd[6] = 0u;
        break;
    case 0x0009: /* IsRegistered */ {
        uint32_t app_id = cmd[1];
        cmd[0] = 0x00090080u;
        cmd[1] = 0u;
        cmd[2] = (app_id == 0x300u) ? 1u : 0u;
        break;
    }
    case 0x0043: /* NotifyToWait */
        v3ds_event_signal(g_v3ds.h_apt_resume_event);
        cmd[0] = 0x00430040u;
        cmd[1] = 0u;
        break;
    case 0x0044: /* GetSharedFont */
        cmd[0] = 0x00440082u;
        cmd[1] = 0u;
        cmd[2] = v3ds_handle_get(g_v3ds.h_shared_font_mem)->shmem_va;
        cmd[3] = 0x00u;
        cmd[4] = g_v3ds.h_shared_font_mem;
        break;
    default:
        cmd[0] = ((uint32_t)id << 16) | 0x0040u;
        cmd[1] = 0u;
        break;
    }
}

static void handle_cfg_ipc(uint32_t *cmd) {
    uint16_t id = (uint16_t)(cmd[0] >> 16);
    switch (id) {
    case 0x0001: /* GetConfigInfoBlk2 */ {
        uint32_t size = cmd[1];
        uint32_t blkid = cmd[2];
        uint32_t dst_va = cmd[4];
        uint8_t *dst = (uint8_t *)v3ds_va_to_host(dst_va);
        if (dst && size > 0u) {
            memset(dst, 0, size);
            if (blkid == 0x000A0002u /* SystemLanguage */) {
                dst[0] = g_v3ds.cfg.language;
            }
        }
        cmd[0] = 0x00010040u;
        cmd[1] = 0u;
        break;
    }
    case 0x0002: /* SecureInfoGetRegion */
        cmd[0] = 0x00020080u;
        cmd[1] = 0u;
        cmd[2] = g_v3ds.cfg.region;
        break;
    case 0x0003: /* GenHashConsoleUnique */
        cmd[0] = 0x000300C0u;
        cmd[1] = 0u;
        cmd[2] = 0x56495441u;
        cmd[3] = 0x33445300u;
        break;
    case 0x0004: /* GetRegionCanadaUSA */
        cmd[0] = 0x00040080u;
        cmd[1] = 0u;
        cmd[2] = 1u;
        break;
    case 0x0005: /* GetSystemModel */
        cmd[0] = 0x00050080u;
        cmd[1] = 0u;
        cmd[2] = 0u; /* O3DS */
        break;
    default:
        cmd[0] = ((uint32_t)id << 16) | 0x0040u;
        cmd[1] = 0u;
        break;
    }
}

static void handle_ptm_ipc(uint32_t *cmd) {
    uint16_t id = (uint16_t)(cmd[0] >> 16);
    switch (id) {
    case 0x0006: /* GetShellState */
        cmd[0] = 0x00060080u; cmd[1] = 0u; cmd[2] = 1u; /* Open */
        break;
    case 0x0007: /* GetBatteryLevel */
        cmd[0] = 0x00070080u; cmd[1] = 0u; cmd[2] = 5u; /* Full */
        break;
    case 0x0008: /* GetBatteryChargeState */
        cmd[0] = 0x00080080u; cmd[1] = 0u; cmd[2] = 0u;
        break;
    case 0x000B: /* GetStepHistory */ {
        uint32_t hours = cmd[1];
        uint32_t dst_va = cmd[5];
        if (dst_va && hours > 0 && hours <= 4096) {
            void *dst = v3ds_va_to_host(dst_va);
            if (dst) memset(dst, 0, hours * 2u);
        }
        cmd[0] = 0x000B0040u; cmd[1] = 0u;
        break;
    }
    case 0x000C: /* GetTotalStepCount */
        cmd[0] = 0x000C0080u; cmd[1] = 0u; cmd[2] = 100u;
        break;
    default:
        cmd[0] = ((uint32_t)id << 16) | 0x0040u; cmd[1] = 0u;
        break;
    }
}

void v3ds_ipc_dispatch(V3dsCpu *cpu, uint32_t handle) {
    g_v3ds.stats.ipc_count++;
    uint32_t *cmd = (uint32_t *)v3ds_va_to_host(cpu->tls_va + 0x80u);
    V3dsObject *o = v3ds_handle_get(handle);
    if (!o) {
        cmd[1] = 0xD8E007F7u;
        return;
    }

#ifdef VITA3DS_HOST_ONLY
    if (getenv("V3DS_TRACE_IPC") && g_v3ds.stats.ipc_count <= 80) {
        v3ds_logf("[IPC #%llu] %s(type=%d) hdr=0x%08X c1=0x%X c2=0x%X c3=0x%X c4=0x%X\n",
                  (unsigned long long)g_v3ds.stats.ipc_count,
                  o->svc_name[0] ? o->svc_name : "obj", (int)o->type,
                  cmd[0], cmd[1], cmd[2], cmd[3], cmd[4]);
    }
#endif

    if (o->type == V3DS_OBJ_FS_FILE) {
        v3ds_fs_handle_file_ipc(cpu, o, cmd);
        return;
    }
    if (o->type == V3DS_OBJ_FS_DIR) {
        v3ds_fs_handle_dir_ipc(cpu, o, cmd);
        return;
    }

    switch (o->svc_kind) {
    case V3DS_SVC_SRV:      handle_srv_ipc(cmd); break;
    case V3DS_SVC_GSP_GPU:  handle_gsp_gpu_ipc(cmd); break;
    case V3DS_SVC_HID_USER: handle_hid_ipc(cmd); break;
    case V3DS_SVC_APT_U:    handle_apt_ipc(cmd); break;
    case V3DS_SVC_CFG_U:    handle_cfg_ipc(cmd); break;
    case V3DS_SVC_FS_USER:  v3ds_fs_handle_ipc(cpu, cmd); break;
    case V3DS_SVC_DSP_DSP:  v3ds_dsp_handle_ipc(cpu, cmd); break;
    case V3DS_SVC_Y2R_U:    v3ds_y2r_handle_ipc(cpu, cmd); break;
    case V3DS_SVC_PTM_U:    handle_ptm_ipc(cmd); break;
    default:
        cmd[0] = (cmd[0] & 0xFFFF0000u) | 0x0040u;
        cmd[1] = 0u;
        break;
    }
}
