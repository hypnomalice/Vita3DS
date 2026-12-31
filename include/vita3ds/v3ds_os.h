/* SPDX-License-Identifier: MIT */
#ifndef VITA3DS_V3DS_OS_H
#define VITA3DS_V3DS_OS_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "v3ds_cpu.h"
#include <vitapica/vitapica.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 3DS HID button bitmask (matches CTR hidSharedMem) */
enum {
    V3DS_KEY_A      = (1u << 0),
    V3DS_KEY_B      = (1u << 1),
    V3DS_KEY_SELECT = (1u << 2),
    V3DS_KEY_START  = (1u << 3),
    V3DS_KEY_DRIGHT = (1u << 4),
    V3DS_KEY_DLEFT  = (1u << 5),
    V3DS_KEY_DUP    = (1u << 6),
    V3DS_KEY_DDOWN  = (1u << 7),
    V3DS_KEY_R      = (1u << 8),
    V3DS_KEY_L      = (1u << 9),
    V3DS_KEY_X      = (1u << 10),
    V3DS_KEY_Y      = (1u << 11),
};

typedef struct V3dsInputState {
    uint32_t buttons;
    int16_t  cpad_x;     /* -156..+156 */
    int16_t  cpad_y;     /* -156..+156 */
    uint16_t touch_x;    /* 0..319 */
    uint16_t touch_y;    /* 0..239 */
    bool     touch_down;
} V3dsInputState;

typedef struct V3dsConfig {
    const char *cci_or_romfs_path; /* Path to decrypted .cci OR trimmed romfs.bin */
    const char *save_dir;          /* e.g. ux0:data/PLvsPW/save */
    const char *extdata_dir;       /* e.g. ux0:data/PLvsPW/extdata */
    const char *shader_cache_dir;  /* e.g. ux0:data/PLvsPW/shaders */
    uint8_t     language;          /* 0=JP, 1=EN, 2=FR, 3=DE, 4=IT, 5=ES */
    uint8_t     region;            /* 0=JPN, 1=USA, 2=EUR */
    void       *vgxm_ctx;          /* Non-NULL on Vita once VitaGXM is initialized */
    void      (*log_fn)(const char *msg);
    uint32_t    heap_cap_bytes;    /* Optional override (0 = default: 20 MiB Vita / 64 MiB host) */
    uint32_t    linear_cap_bytes;  /* Optional override (0 = default: 48 MiB) */
} V3dsConfig;

/* Lifecycle */
bool v3ds_init(const V3dsConfig *cfg);
void v3ds_shutdown(void);

/* Load game code/rodata/data/bss into 3DS guest memory */
bool v3ds_load_code_image(const void *code_bytes, size_t code_len,
                          uint32_t text_addr, uint32_t text_pages,
                          uint32_t ro_addr,   uint32_t ro_pages,
                          uint32_t data_addr, uint32_t data_pages,
                          uint32_t bss_size,  uint32_t stack_size);

/* Parsed 3DSX homebrew image metadata */
typedef struct V3ds3dsxInfo {
    uint32_t base_va;
    uint32_t code_size;
    uint32_t rodata_size;
    uint32_t data_size;
    uint32_t bss_size;
    uint32_t total_size;
} V3ds3dsxInfo;

/* Clean-room Nintendo 3DS .3dsx homebrew loader (maps code/rodata/data/bss & applies relocations) */
bool v3ds_load_3dsx_memory(const void *data, size_t size, uint32_t base_va, V3ds3dsxInfo *out_info);
bool v3ds_load_3dsx_file(const char *path, uint32_t base_va, V3ds3dsxInfo *out_info);

/* Clean-room NCCH/NCSD ExeFS BLZ .code extractor from decrypted .cci/.cxi */
uint8_t *v3ds_extract_cci_code(const char *cci_path, size_t *out_size);

/* Register lifted function dispatch table & individual C++ override hooks */
void v3ds_set_fn_table(V3dsFn *table, uint32_t text_base, uint32_t text_size);
void v3ds_register_override(uint32_t va, V3dsFn hook_fn);

/* Memory mapping helpers */
bool  v3ds_mem_map_pages(uint32_t va, void *host_ptr, uint32_t size_bytes);
void  v3ds_mem_unmap_pages(uint32_t va, uint32_t size_bytes);
void *v3ds_phys_to_host(uint32_t paddr, uint32_t size, void *user);
uint32_t v3ds_va_to_pa(uint32_t va);

/* Access underlying VitaPICA GPU instance */
VpicaContext *v3ds_get_pica(void);

/* Push host Vita input + trigger 60Hz VBlank IRQ to wake guest GSP/HID waiters */
void v3ds_update_input(const V3dsInputState *in);
void v3ds_signal_vblank(void);

/* Start main guest entry point (0x00100000) on current or dedicated thread */
void v3ds_run_main_entry(uint32_t entry_va);

/* Optional per-frame telemetry */
typedef struct V3dsStats {
    uint64_t svc_count;
    uint64_t ipc_count;
    uint32_t active_threads;
    uint32_t heap_used_bytes;
    uint32_t linear_used_bytes;
    uint32_t fs_reads;
    uint32_t gsp_submits;
    uint32_t dsp_frames;
} V3dsStats;

void v3ds_get_stats(V3dsStats *out);

#ifdef __cplusplus
}
#endif

#endif /* VITA3DS_V3DS_OS_H */
