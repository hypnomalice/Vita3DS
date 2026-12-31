/* SPDX-License-Identifier: MIT */
#include "v3ds_internal.h"

#include <stdlib.h>
#include <string.h>

uintptr_t g_v3ds_page_off[V3DS_PAGE_COUNT];
V3dsFn   *g_v3ds_fn_table  = NULL;
uint32_t  g_v3ds_text_base = V3DS_VA_CODE;
uint32_t  g_v3ds_text_size = 0u;

/* Backing allocations for 3DS memory regions */
static uint8_t  g_guard_page[V3DS_PAGE_SIZE];
static uint8_t *g_code_buf   = NULL;
static uint32_t g_code_size  = 0u;
static uint8_t *g_heap_buf   = NULL;
#if defined(VITA3DS_HOST_ONLY)
static uint32_t g_heap_cap   = 64u * 1024u * 1024u; /* 64 MiB O3DS app heap (host) */
#else
static uint32_t g_heap_cap   = 20u * 1024u * 1024u; /* 20 MiB Vita app heap (PLvsPW commits 17 MiB) */
#endif
static uint8_t *g_linear_buf = NULL;
static uint32_t g_linear_cap = 48u * 1024u * 1024u; /* 48 MiB linear FCRAM (PLvsPW commits 47 MiB) */
static uint8_t *g_vram_buf   = NULL;                /* 6 MiB VRAM */
static uint8_t *g_stack_buf  = NULL;
static uint32_t g_stack_cap  = 512u * 1024u;        /* 512 KiB main + worker stacks */
static uint8_t *g_tls_buf    = NULL;                /* 64 KiB TLS pool */

static uint32_t g_linear_bump = 0u;

static void fill_guard_table(void) {
    uintptr_t guard_base = (uintptr_t)g_guard_page;
    for (uint32_t p = 0; p < V3DS_PAGE_COUNT; ++p) {
        g_v3ds_page_off[p] = guard_base - ((uintptr_t)p << V3DS_PAGE_SHIFT);
    }
}

bool v3ds_mem_map_pages(uint32_t va, void *host_ptr, uint32_t size_bytes) {
    if (!host_ptr || size_bytes == 0u) return false;
    uint32_t aligned_va = va & ~(V3DS_PAGE_SIZE - 1u);
    uint32_t pages = (size_bytes + V3DS_PAGE_SIZE - 1u) >> V3DS_PAGE_SHIFT;
    uint32_t start_page = aligned_va >> V3DS_PAGE_SHIFT;
    if (start_page + pages > V3DS_PAGE_COUNT) return false;
    uintptr_t base = (uintptr_t)host_ptr;
    for (uint32_t i = 0; i < pages; ++i) {
        uint32_t p = start_page + i;
        g_v3ds_page_off[p] = (base + ((uintptr_t)i << V3DS_PAGE_SHIFT)) - ((uintptr_t)p << V3DS_PAGE_SHIFT);
    }
    return true;
}

void v3ds_mem_unmap_pages(uint32_t va, uint32_t size_bytes) {
    uint32_t aligned_va = va & ~(V3DS_PAGE_SIZE - 1u);
    uint32_t pages = (size_bytes + V3DS_PAGE_SIZE - 1u) >> V3DS_PAGE_SHIFT;
    uint32_t start_page = aligned_va >> V3DS_PAGE_SHIFT;
    if (start_page + pages > V3DS_PAGE_COUNT) return;
    uintptr_t guard_base = (uintptr_t)g_guard_page;
    for (uint32_t i = 0; i < pages; ++i) {
        uint32_t p = start_page + i;
        g_v3ds_page_off[p] = guard_base - ((uintptr_t)p << V3DS_PAGE_SHIFT);
    }
}

bool v3ds_mem_init(void) {
    memset(g_guard_page, 0, sizeof(g_guard_page));
    fill_guard_table();

#if defined(VITA3DS_HOST_ONLY)
    g_heap_cap   = g_v3ds.cfg.heap_cap_bytes   ? g_v3ds.cfg.heap_cap_bytes   : (64u * 1024u * 1024u);
#else
    g_heap_cap   = g_v3ds.cfg.heap_cap_bytes   ? g_v3ds.cfg.heap_cap_bytes   : (20u * 1024u * 1024u);
#endif
    g_linear_cap = g_v3ds.cfg.linear_cap_bytes ? g_v3ds.cfg.linear_cap_bytes : (48u * 1024u * 1024u);

    g_heap_buf   = (uint8_t *)calloc(1, g_heap_cap);
    g_linear_buf = (uint8_t *)calloc(1, g_linear_cap);
    g_vram_buf   = (uint8_t *)calloc(1, V3DS_PA_VRAM_SIZE);
    g_stack_buf  = (uint8_t *)calloc(1, g_stack_cap);
    g_tls_buf    = (uint8_t *)calloc(1, 64u * 1024u);
    g_v3ds.shared_page_host = (uint8_t *)calloc(1, V3DS_PAGE_SIZE * 2u);

    if (!g_heap_buf || !g_linear_buf || !g_vram_buf || !g_stack_buf || !g_tls_buf || !g_v3ds.shared_page_host) {
        v3ds_mem_shutdown();
        return false;
    }

    /* Map VRAM (0x1F000000..0x1F5FFFFF), Stack (0x0FF80000..0x0FFFFFFF), ConfigMem+SharedPage, TLS */
    v3ds_mem_map_pages(V3DS_VA_VRAM, g_vram_buf, V3DS_PA_VRAM_SIZE);
    v3ds_mem_map_pages(V3DS_VA_STACK_TOP - g_stack_cap, g_stack_buf, g_stack_cap);
    v3ds_mem_map_pages(V3DS_VA_SHARED_PAGE, g_v3ds.shared_page_host, V3DS_PAGE_SIZE * 2u);
    v3ds_mem_map_pages(V3DS_VA_TLS_BASE, g_tls_buf, 64u * 1024u);

    /* Page 0 (0x1FF80000): 3DS ConfigMem */
    uint32_t *cfgm = (uint32_t *)g_v3ds.shared_page_host;
    cfgm[0x00 / 4] = 0x02320000u;           /* kernel_ver 2.50.0 */
    cfgm[0x14 / 4] = 2u;                    /* firm_sys_core_ver */
    cfgm[0x30 / 4] = 0u;                    /* appmemtype = O3DS 64MiB */
    cfgm[0x40 / 4] = 64u * 1024u * 1024u;   /* APPMEMALLOC = 64 MiB */
    cfgm[0x44 / 4] = 44u * 1024u * 1024u;   /* SYSMEMALLOC */
    cfgm[0x48 / 4] = 20u * 1024u * 1024u;   /* BASEMEMALLOC */
    cfgm[0x60 / 4] = 0x02320000u;           /* firm_ver */

    /* Page 1 (0x1FF81000): 3DS SharedPage */
    uint32_t *sp = (uint32_t *)(g_v3ds.shared_page_host + V3DS_PAGE_SIZE);
    sp[0x00 / 4] = 1u; /* date_time_counter */
    sp[0x04 / 4] = 1u; /* running_hw = retail */
    sp[0x80 / 4] = 0u; /* 3D slider = 0.0f (2D) */

    g_linear_bump = 0u;
    g_v3ds.next_shmem_va = V3DS_VA_SHARED_MEM + 0x00100000u; /* 0x10100000+ */
    return true;
}

void v3ds_mem_shutdown(void) {
    free(g_code_buf); g_code_buf = NULL; g_code_size = 0;
    free(g_heap_buf); g_heap_buf = NULL;
    free(g_linear_buf); g_linear_buf = NULL;
    free(g_vram_buf); g_vram_buf = NULL;
    free(g_stack_buf); g_stack_buf = NULL;
    free(g_tls_buf); g_tls_buf = NULL;
    free(g_v3ds.shared_page_host); g_v3ds.shared_page_host = NULL;
    fill_guard_table();
}

bool v3ds_load_code_image(const void *code_bytes, size_t code_len,
                          uint32_t text_addr, uint32_t text_pages,
                          uint32_t ro_addr,   uint32_t ro_pages,
                          uint32_t data_addr, uint32_t data_pages,
                          uint32_t bss_size,  uint32_t stack_size) {
    (void)stack_size;
    uint32_t bss_pages = (bss_size + V3DS_PAGE_SIZE - 1u) >> V3DS_PAGE_SHIFT;
    uint32_t end_va = data_addr + ((data_pages + bss_pages) << V3DS_PAGE_SHIFT);
    if (end_va <= text_addr) return false;
    uint32_t total = end_va - text_addr;

    free(g_code_buf);
    g_code_buf = (uint8_t *)calloc(1, total);
    if (!g_code_buf) return false;
    g_code_size = total;

    const uint8_t *src = (const uint8_t *)code_bytes;
    uint32_t text_bytes = text_pages << V3DS_PAGE_SHIFT;
    uint32_t ro_bytes   = ro_pages   << V3DS_PAGE_SHIFT;
    uint32_t data_bytes = data_pages << V3DS_PAGE_SHIFT;

    if (src && code_len >= text_bytes) {
        memcpy(g_code_buf, src, text_bytes);
    }
    if (src && code_len >= text_bytes + ro_bytes && ro_addr >= text_addr) {
        memcpy(g_code_buf + (ro_addr - text_addr), src + text_bytes, ro_bytes);
    }
    if (src && code_len >= text_bytes + ro_bytes + data_bytes && data_addr >= text_addr) {
        memcpy(g_code_buf + (data_addr - text_addr), src + text_bytes + ro_bytes, data_bytes);
    }

    return v3ds_mem_map_pages(text_addr, g_code_buf, total);
}

void v3ds_set_fn_table(V3dsFn *table, uint32_t text_base, uint32_t text_size) {
    g_v3ds_fn_table  = table;
    g_v3ds_text_base = text_base;
    g_v3ds_text_size = text_size;
}

void v3ds_register_override(uint32_t va, V3dsFn hook_fn) {
    if (!g_v3ds_fn_table || va < g_v3ds_text_base) return;
    uint32_t off = va - g_v3ds_text_base;
    if (off < g_v3ds_text_size) {
        g_v3ds_fn_table[off >> 2] = hook_fn;
    }
}

void *v3ds_mem_alloc_shared(uint32_t size, uint32_t *out_va) {
    uint32_t aligned = (size + V3DS_PAGE_SIZE - 1u) & ~(V3DS_PAGE_SIZE - 1u);
    void *buf = calloc(1, aligned);
    if (!buf) return NULL;
    uint32_t va = g_v3ds.next_shmem_va;
    g_v3ds.next_shmem_va += aligned;
    v3ds_mem_map_pages(va, buf, aligned);
    if (out_va) *out_va = va;
    return buf;
}

uint32_t v3ds_mem_control(uint32_t *out_addr, uint32_t addr0, uint32_t addr1,
                          uint32_t size, uint32_t op, uint32_t perm) {
    (void)addr1; (void)perm;
    uint32_t base_op = op & 0xFFu;
    bool is_linear = (op & 0x10000u) != 0u; /* MEMOP_LINEAR */
    uint32_t aligned_sz = (size + V3DS_PAGE_SIZE - 1u) & ~(V3DS_PAGE_SIZE - 1u);

    if (base_op == 3u /* MEMOP_COMMIT */) {
        if (is_linear) {
            if (g_linear_bump + aligned_sz > g_linear_cap) {
                return 0xD8600401u; /* Out of memory */
            }
            uint32_t va = V3DS_VA_LINEAR + g_linear_bump;
            v3ds_mem_map_pages(va, g_linear_buf + g_linear_bump, aligned_sz);
            g_linear_bump += aligned_sz;
            g_v3ds.stats.linear_used_bytes = g_linear_bump;
            if (out_addr) *out_addr = va;
            return 0u;
        } else {
            uint32_t va = addr0 ? addr0 : V3DS_VA_HEAP;
            if (va < V3DS_VA_HEAP || (va - V3DS_VA_HEAP) + aligned_sz > g_heap_cap) {
                return 0xD8600401u;
            }
            uint32_t off = va - V3DS_VA_HEAP;
            v3ds_mem_map_pages(va, g_heap_buf + off, aligned_sz);
            if (off + aligned_sz > g_v3ds.stats.heap_used_bytes) {
                g_v3ds.stats.heap_used_bytes = off + aligned_sz;
            }
            if (out_addr) *out_addr = va;
            return 0u;
        }
    } else if (base_op == 1u /* MEMOP_FREE */) {
        if (addr0 >= V3DS_VA_HEAP && addr0 < V3DS_VA_HEAP + g_heap_cap) {
            v3ds_mem_unmap_pages(addr0, aligned_sz);
        }
        if (out_addr) *out_addr = addr0;
        return 0u;
    }

    if (out_addr) *out_addr = addr0;
    return 0u;
}

uint32_t v3ds_va_to_pa(uint32_t va) {
    if (va >= V3DS_VA_LINEAR && va < V3DS_VA_LINEAR + g_linear_cap) {
        return V3DS_PA_LINEAR + (va - V3DS_VA_LINEAR);
    }
    if (va >= V3DS_VA_VRAM && va < V3DS_VA_VRAM + V3DS_PA_VRAM_SIZE) {
        return V3DS_PA_VRAM + (va - V3DS_VA_VRAM);
    }
    return 0u;
}

void *v3ds_phys_to_host(uint32_t paddr, uint32_t size, void *user) {
    (void)user;
    if (paddr >= V3DS_PA_VRAM && paddr < V3DS_PA_VRAM + V3DS_PA_VRAM_SIZE) {
        uint32_t off = paddr - V3DS_PA_VRAM;
        if (off + size <= V3DS_PA_VRAM_SIZE) return g_vram_buf + off;
    }
    if (paddr >= V3DS_PA_LINEAR && paddr < V3DS_PA_LINEAR + g_linear_cap) {
        uint32_t off = paddr - V3DS_PA_LINEAR;
        if (off + size <= g_linear_cap) return g_linear_buf + off;
    }
    /* Some 3DS games also address FCRAM at 0x20000000..0x28000000 */
    if (paddr >= 0x20000000u && paddr < 0x20000000u + g_linear_cap) {
        uint32_t off = paddr - 0x20000000u;
        if (off + size <= g_linear_cap) return g_linear_buf + off;
    }
    return NULL;
}
