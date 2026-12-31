/* SPDX-License-Identifier: MIT */
#include "v3ds_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint16_t rd_u16_le(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void wr_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint32_t align_page(uint32_t v) {
    return (v + V3DS_PAGE_SIZE - 1u) & ~(V3DS_PAGE_SIZE - 1u);
}

static uint32_t resolve_3dsx_addr(uint32_t raw_off,
                                  uint32_t code_va, uint32_t code_al,
                                  uint32_t ro_va,   uint32_t ro_al,
                                  uint32_t data_va) {
    if (raw_off < code_al) return code_va + raw_off;
    raw_off -= code_al;
    if (raw_off < ro_al)   return ro_va + raw_off;
    raw_off -= ro_al;
    return data_va + raw_off;
}

bool v3ds_load_3dsx_memory(const void *data, size_t size, uint32_t base_va, V3ds3dsxInfo *out_info) {
    if (!data || size < 32u) return false;
    const uint8_t *b = (const uint8_t *)data;
    if (memcmp(b, "3DSX", 4u) != 0) return false;

    uint16_t hdr_size     = rd_u16_le(b + 4u);
    uint16_t reloc_hdr_sz = rd_u16_le(b + 6u);
    uint32_t code_sz      = rd_u32_le(b + 16u);
    uint32_t ro_sz        = rd_u32_le(b + 20u);
    uint32_t data_bss_sz  = rd_u32_le(b + 24u);
    uint32_t bss_sz       = rd_u32_le(b + 28u);

    if (hdr_size < 32u || reloc_hdr_sz < 8u || bss_sz > data_bss_sz) return false;
    uint32_t data_sz = data_bss_sz - bss_sz;

    size_t reloc_hdr_off = (size_t)hdr_size;
    size_t seg_off       = reloc_hdr_off + 3u * (size_t)reloc_hdr_sz;
    if (seg_off + (size_t)code_sz + (size_t)ro_sz + (size_t)data_sz > size) return false;

    uint32_t reloc_abs[3], reloc_rel[3];
    for (int s = 0; s < 3; ++s) {
        const uint8_t *rh = b + reloc_hdr_off + (size_t)s * (size_t)reloc_hdr_sz;
        reloc_abs[s] = rd_u32_le(rh + 0u);
        reloc_rel[s] = rd_u32_le(rh + 4u);
    }

    uint32_t va = base_va ? base_va : V3DS_VA_CODE;
    uint32_t code_pages = align_page(code_sz) >> V3DS_PAGE_SHIFT;
    uint32_t ro_pages   = align_page(ro_sz)   >> V3DS_PAGE_SHIFT;
    uint32_t data_pages = align_page(data_sz) >> V3DS_PAGE_SHIFT;
    if (code_pages == 0u) code_pages = 1u;

    uint32_t code_al = code_pages << V3DS_PAGE_SHIFT;
    uint32_t ro_al   = ro_pages   << V3DS_PAGE_SHIFT;
    uint32_t data_al = data_pages << V3DS_PAGE_SHIFT;

    uint32_t code_va = va;
    uint32_t ro_va   = code_va + code_al;
    uint32_t data_va = ro_va + ro_al;

    size_t packed_sz = (size_t)code_al + (size_t)ro_al + (size_t)data_al;
    uint8_t *packed = (uint8_t *)calloc(1, packed_sz ? packed_sz : V3DS_PAGE_SIZE);
    if (!packed) return false;

    const uint8_t *src = b + seg_off;
    if (code_sz) memcpy(packed, src, code_sz);
    if (ro_sz)   memcpy(packed + code_al, src + code_sz, ro_sz);
    if (data_sz) memcpy(packed + code_al + ro_al, src + code_sz + ro_sz, data_sz);

    /* Apply 3DSX relocation tables */
    size_t rel_pos = seg_off + (size_t)code_sz + (size_t)ro_sz + (size_t)data_sz;
    uint32_t seg_bases[3] = { code_va, ro_va, data_va };
    uint32_t seg_offs[3]  = { 0u, code_al, code_al + ro_al };
    uint32_t seg_lens[3]  = { code_al, ro_al, data_al };

    for (int s = 0; s < 3; ++s) {
        for (int kind = 0; kind < 2; ++kind) {
            uint32_t count = (kind == 0) ? reloc_abs[s] : reloc_rel[s];
            uint32_t pos_words = 0u;
            for (uint32_t i = 0; i < count; ++i) {
                if (rel_pos + 4u > size) { free(packed); return false; }
                uint16_t skip  = rd_u16_le(b + rel_pos + 0u);
                uint16_t patch = rd_u16_le(b + rel_pos + 2u);
                rel_pos += 4u;
                pos_words += skip;
                for (uint16_t k = 0; k < patch; ++k, ++pos_words) {
                    uint32_t byte_off = pos_words * 4u;
                    if (byte_off + 4u > seg_lens[s]) { free(packed); return false; }
                    uint8_t *cell = packed + seg_offs[s] + byte_off;
                    uint32_t raw  = rd_u32_le(cell);
                    uint32_t sub  = raw >> 28;
                    uint32_t addr = resolve_3dsx_addr(raw & 0x0FFFFFFFu,
                                                      code_va, code_al, ro_va, ro_al, data_va);
                    if (kind == 0) {
                        wr_u32_le(cell, addr);
                    } else {
                        uint32_t cur_va = seg_bases[s] + byte_off;
                        uint32_t diff = addr - cur_va;
                        if (sub == 1u) diff &= 0x7FFFFFFFu;
                        wr_u32_le(cell, diff);
                    }
                }
            }
        }
    }

    bool ok = v3ds_load_code_image(packed, packed_sz,
                                   code_va, code_pages,
                                   ro_va,   ro_pages,
                                   data_va, data_pages,
                                   bss_sz,  0u);
    free(packed);

    if (ok && out_info) {
        out_info->base_va     = code_va;
        out_info->code_size   = code_sz;
        out_info->rodata_size = ro_sz;
        out_info->data_size   = data_sz;
        out_info->bss_size    = bss_sz;
        out_info->total_size  = code_al + ro_al + data_al + align_page(bss_sz);
    }
    return ok;
}

bool v3ds_load_3dsx_file(const char *path, uint32_t base_va, V3ds3dsxInfo *out_info) {
    if (!path) return false;
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return false; }
    long sz = ftell(fp);
    if (sz <= 0 || sz > 32L * 1024L * 1024L) { fclose(fp); return false; }
    if (fseek(fp, 0, SEEK_SET) != 0) { fclose(fp); return false; }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) { fclose(fp); return false; }
    size_t nr = fread(buf, 1, (size_t)sz, fp);
    fclose(fp);
    if (nr != (size_t)sz) { free(buf); return false; }
    bool ok = v3ds_load_3dsx_memory(buf, (size_t)sz, base_va, out_info);
    free(buf);
    return ok;
}

static uint8_t *blz_decompress_buf(const uint8_t *in, size_t in_sz, size_t *out_sz) {
    if (!in || in_sz < 8u) return NULL;
    uint32_t extra_sz = rd_u32_le(in + in_sz - 4u);
    uint32_t hdr_word = rd_u32_le(in + in_sz - 8u);
    uint32_t top_size = hdr_word & 0xFFFFFFu;
    uint32_t hdr_size = (hdr_word >> 24) & 0xFFu;
    if (hdr_size < 8u || top_size > in_sz || hdr_size > top_size) return NULL;

    size_t total = in_sz + (size_t)extra_sz;
    if (total > 32u * 1024u * 1024u) return NULL;
    uint8_t *out = (uint8_t *)malloc(total);
    if (!out) return NULL;

    size_t prefix = in_sz - (size_t)top_size;
    memcpy(out, in, prefix);

    size_t rpos = in_sz - (size_t)hdr_size;
    size_t wpos = total;
    size_t stop = prefix;

    while (rpos > stop && wpos > stop) {
        uint8_t flags = in[--rpos];
        for (int b = 7; b >= 0 && rpos > stop && wpos > stop; --b) {
            if ((flags & (1u << b)) == 0u) {
                out[--wpos] = in[--rpos];
            } else {
                if (rpos < stop + 2u) { free(out); return NULL; }
                uint8_t hi = in[--rpos];
                uint8_t lo = in[--rpos];
                uint32_t len  = ((uint32_t)(hi >> 4) & 0xFu) + 3u;
                uint32_t disp = ((((uint32_t)hi & 0xFu) << 8) | (uint32_t)lo) + 3u;
                for (uint32_t k = 0; k < len && wpos > stop; ++k) {
                    size_t src_idx = wpos + (size_t)disp - 1u;
                    if (src_idx >= total) { free(out); return NULL; }
                    out[--wpos] = out[src_idx];
                }
            }
        }
    }
    *out_sz = total;
    return out;
}

uint8_t *v3ds_extract_cci_code(const char *cci_path, size_t *out_size) {
    if (!cci_path || !out_size) return NULL;
    FILE *fp = fopen(cci_path, "rb");
    if (!fp) return NULL;

    uint8_t hdr[0x200];
    if (fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) { fclose(fp); return NULL; }

    uint64_t ncch_off = 0ULL;
    if (memcmp(hdr + 0x100, "NCSD", 4u) == 0) {
        ncch_off = (uint64_t)rd_u32_le(hdr + 0x120) * 0x200ULL;
        if (fseek(fp, (long)ncch_off, SEEK_SET) != 0 || fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) {
            fclose(fp);
            return NULL;
        }
    }
    if (memcmp(hdr + 0x100, "NCCH", 4u) != 0) { fclose(fp); return NULL; }

    uint64_t exefs_off = ncch_off + (uint64_t)rd_u32_le(hdr + 0x1A0) * 0x200ULL;
    uint32_t exefs_sz  = rd_u32_le(hdr + 0x1A4) * 0x200u;
    if (exefs_sz < 0x200u) { fclose(fp); return NULL; }

    uint8_t exhdr[0x20];
    bool is_blz = false;
    if (fseek(fp, (long)(ncch_off + 0x200ULL), SEEK_SET) == 0 &&
        fread(exhdr, 1, sizeof(exhdr), fp) == sizeof(exhdr)) {
        is_blz = (exhdr[0x0D] & 1u) != 0u;
    }

    uint8_t dir[0x200];
    if (fseek(fp, (long)exefs_off, SEEK_SET) != 0 || fread(dir, 1, sizeof(dir), fp) != sizeof(dir)) {
        fclose(fp);
        return NULL;
    }

    uint32_t code_off = 0u, code_sz = 0u;
    for (int i = 0; i < 10; ++i) {
        const uint8_t *e = dir + i * 16;
        if (memcmp(e, ".code", 5u) == 0) {
            code_off = rd_u32_le(e + 8u);
            code_sz  = rd_u32_le(e + 12u);
            break;
        }
    }
    if (code_sz == 0u || code_sz > 16u * 1024u * 1024u) { fclose(fp); return NULL; }

    uint8_t *raw = (uint8_t *)malloc(code_sz);
    if (!raw) { fclose(fp); return NULL; }
    if (fseek(fp, (long)(exefs_off + 0x200ULL + (uint64_t)code_off), SEEK_SET) != 0 ||
        fread(raw, 1, code_sz, fp) != code_sz) {
        free(raw);
        fclose(fp);
        return NULL;
    }
    fclose(fp);

    if (is_blz) {
        uint8_t *dec = blz_decompress_buf(raw, code_sz, out_size);
        free(raw);
        return dec;
    }
    *out_size = code_sz;
    return raw;
}
