/* SPDX-License-Identifier: MIT */
#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L
#include "v3ds_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

/* IVFC Level-3 RomFS reader supporting BOTH direct .cci and trimmed romfs.bin */
typedef struct V3dsRomfs {
    FILE    *fp;
    uint64_t l3_base_off;
    uint64_t l3_total_size;
    uint64_t data_abs_off;
    uint64_t cur_pos;
    uint8_t *dir_meta;
    uint32_t dir_meta_sz;
    uint8_t *file_meta;
    uint32_t file_meta_sz;
    V3dsMutex io_lock;
} V3dsRomfs;

typedef struct V3dsFsFile {
    bool     is_romfs;
    uint64_t romfs_abs_off;
    uint64_t romfs_size;
    FILE    *host_fp;
} V3dsFsFile;

static V3dsRomfs g_romfs;
static char g_save_dir[256];
static char g_extdata_dir[256];

static uint32_t rd_u32(const uint8_t *p) {
    uint32_t v; memcpy(&v, p, 4u); return v;
}
static uint64_t rd_u64(const uint8_t *p) {
    uint64_t v; memcpy(&v, p, 8u); return v;
}

static bool probe_ivfc_at(FILE *fp, uint64_t ivfc_off) {
    uint8_t hdr[0x100];
    if (fseeko(fp, (off_t)ivfc_off, SEEK_SET) != 0) return false;
    if (fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) return false;
    if (memcmp(hdr, "IVFC", 4) != 0) return false;

    /* Probe standard Level-3 RomFS header offsets (+0x1000 or aligned master hash) */
    uint32_t master_sz = rd_u32(hdr + 0x08);
    uint32_t l3_blk    = rd_u32(hdr + 0x4C);
    uint32_t blk_sz    = (l3_blk < 20u) ? (1u << l3_blk) : 0x1000u;
    uint64_t aligned   = (0x60u + master_sz + blk_sz - 1u) & ~((uint64_t)blk_sz - 1u);
    uint64_t cands[2]  = { 0x1000ULL, aligned };

    fseeko(fp, 0, SEEK_END);
    uint64_t img_end = (uint64_t)ftello(fp);

    for (int i = 0; i < 2; ++i) {
        uint8_t rf[0x28];
        if (fseeko(fp, (off_t)(ivfc_off + cands[i]), SEEK_SET) != 0) continue;
        if (fread(rf, 1, sizeof(rf), fp) != sizeof(rf)) continue;
        if (rd_u32(rf + 0) != 0x28u) continue;

        uint32_t dir_meta_off  = rd_u32(rf + 0x0C);
        uint32_t dir_meta_sz   = rd_u32(rf + 0x10);
        uint32_t file_meta_off = rd_u32(rf + 0x1C);
        uint32_t file_meta_sz  = rd_u32(rf + 0x20);
        uint32_t data_off      = rd_u32(rf + 0x24);

        g_romfs.l3_base_off   = ivfc_off + cands[i];
        g_romfs.l3_total_size = (img_end > g_romfs.l3_base_off) ? (img_end - g_romfs.l3_base_off) : 0ULL;
        g_romfs.data_abs_off  = g_romfs.l3_base_off + data_off;
        g_romfs.dir_meta_sz   = dir_meta_sz;
        g_romfs.file_meta_sz  = file_meta_sz;
        g_romfs.dir_meta      = (uint8_t *)malloc(dir_meta_sz);
        g_romfs.file_meta     = (uint8_t *)malloc(file_meta_sz);
        if (!g_romfs.dir_meta || !g_romfs.file_meta) return false;

        fseeko(fp, (off_t)(g_romfs.l3_base_off + dir_meta_off), SEEK_SET);
        if (fread(g_romfs.dir_meta, 1, dir_meta_sz, fp) != dir_meta_sz) return false;
        fseeko(fp, (off_t)(g_romfs.l3_base_off + file_meta_off), SEEK_SET);
        if (fread(g_romfs.file_meta, 1, file_meta_sz, fp) != file_meta_sz) return false;
        v3ds_logf("[FS] Mounted RomFS L3 @ 0x%llX (size=%llu MiB)\n",
                  (unsigned long long)g_romfs.l3_base_off,
                  (unsigned long long)(g_romfs.l3_total_size / (1024ULL * 1024ULL)));
        return true;
    }
    return false;
}

bool v3ds_fs_init(const char *cci_or_romfs_path, const char *save_dir, const char *extdata_dir) {
    memset(&g_romfs, 0, sizeof(g_romfs));
    v3ds_mutex_init(&g_romfs.io_lock);
    snprintf(g_save_dir, sizeof(g_save_dir), "%s", save_dir ? save_dir : ".");
    snprintf(g_extdata_dir, sizeof(g_extdata_dir), "%s", extdata_dir ? extdata_dir : ".");

    if (!cci_or_romfs_path || !cci_or_romfs_path[0]) return true;
    FILE *fp = fopen(cci_or_romfs_path, "rb");
    if (!fp) {
        v3ds_logf("[FS] Could not open image: %s\n", cci_or_romfs_path);
        return false;
    }
    setvbuf(fp, NULL, _IOFBF, 64 * 1024);
    g_romfs.fp = fp;
    g_romfs.cur_pos = UINT64_MAX;

    /* Detect NCSD (.cci), NCCH (.cxi), or raw IVFC (romfs.bin) */
    uint8_t hdr[0x200];
    if (fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) {
        v3ds_fs_shutdown();
        return false;
    }

    if (memcmp(hdr, "IVFC", 4) == 0) {
        if (probe_ivfc_at(fp, 0ULL)) return true;
    } else if (memcmp(hdr + 0x100, "NCSD", 4) == 0) {
        uint64_t p0_off = (uint64_t)rd_u32(hdr + 0x120) * 0x200ULL;
        uint8_t ncch[0x200];
        fseek(fp, (long)p0_off, SEEK_SET);
        if (fread(ncch, 1, sizeof(ncch), fp) == sizeof(ncch) && memcmp(ncch + 0x100, "NCCH", 4) == 0) {
            uint64_t romfs_off = p0_off + (uint64_t)rd_u32(ncch + 0x1B0) * 0x200ULL;
            if (probe_ivfc_at(fp, romfs_off)) return true;
        }
    } else if (memcmp(hdr + 0x100, "NCCH", 4) == 0) {
        uint64_t romfs_off = (uint64_t)rd_u32(hdr + 0x1B0) * 0x200ULL;
        if (probe_ivfc_at(fp, romfs_off)) return true;
    }

    v3ds_logf("[FS] Unrecognized image format: %s\n", cci_or_romfs_path);
    v3ds_fs_shutdown();
    return false;
}

void v3ds_fs_shutdown(void) {
    if (g_romfs.fp) { fclose(g_romfs.fp); g_romfs.fp = NULL; }
    free(g_romfs.dir_meta); g_romfs.dir_meta = NULL;
    free(g_romfs.file_meta); g_romfs.file_meta = NULL;
}

static bool utf16_equals_ascii(const uint8_t *u16, uint32_t u16_bytes, const char *s, size_t slen) {
    if (u16_bytes != slen * 2u) return false;
    for (size_t i = 0; i < slen; ++i) {
        uint16_t ch = (uint16_t)(u16[i * 2] | (u16[i * 2 + 1] << 8));
        if (tolower(ch & 0xFF) != tolower((unsigned char)s[i])) return false;
    }
    return true;
}

static bool romfs_find_file(const char *path, uint64_t *out_abs_off, uint64_t *out_size) {
    if (!g_romfs.fp || !g_romfs.dir_meta || !g_romfs.file_meta || !path) return false;
    const char *p = path;
    while (*p == '/' || *p == '\\') p++;

    uint32_t cur_dir = 0u;
    while (*p) {
        const char *slash = p;
        while (*slash && *slash != '/' && *slash != '\\') slash++;
        size_t comp_len = (size_t)(slash - p);
        bool is_last = (*slash == '\0');

        if (!is_last) {
            uint32_t child = rd_u32(g_romfs.dir_meta + cur_dir + 8);
            bool found = false;
            while (child != 0xFFFFFFFFu && child + 24u <= g_romfs.dir_meta_sz) {
                uint32_t nlen = rd_u32(g_romfs.dir_meta + child + 20);
                if (utf16_equals_ascii(g_romfs.dir_meta + child + 24, nlen, p, comp_len)) {
                    cur_dir = child;
                    found = true;
                    break;
                }
                child = rd_u32(g_romfs.dir_meta + child + 4);
            }
            if (!found) return false;
            p = slash + 1;
            while (*p == '/' || *p == '\\') p++;
        } else {
            uint32_t foff = rd_u32(g_romfs.dir_meta + cur_dir + 12);
            while (foff != 0xFFFFFFFFu && foff + 32u <= g_romfs.file_meta_sz) {
                uint32_t nlen = rd_u32(g_romfs.file_meta + foff + 28);
                if (utf16_equals_ascii(g_romfs.file_meta + foff + 32, nlen, p, comp_len)) {
                    uint64_t rel_off = rd_u64(g_romfs.file_meta + foff + 8);
                    uint64_t fsize   = rd_u64(g_romfs.file_meta + foff + 16);
                    *out_abs_off = g_romfs.data_abs_off + rel_off;
                    *out_size    = fsize;
                    return true;
                }
                foff = rd_u32(g_romfs.file_meta + foff + 4);
            }
            return false;
        }
    }
    return false;
}

static void decode_fs_path(uint32_t path_type, uint32_t ptr_va, uint32_t sz, char *out, size_t cap) {
    out[0] = '\0';
    if (!ptr_va || sz == 0u) return;
    const uint8_t *raw = (const uint8_t *)v3ds_va_to_host(ptr_va);
    if (path_type == 3u /* ASCII */) {
        size_t n = (sz < cap - 1u) ? sz : (cap - 1u);
        memcpy(out, raw, n);
        out[n] = '\0';
    } else if (path_type == 4u /* UTF-16 */) {
        size_t j = 0;
        for (uint32_t i = 0; i + 1u < sz && j + 1u < cap; i += 2u) {
            uint16_t ch = (uint16_t)(raw[i] | (raw[i + 1u] << 8));
            if (ch == 0u) break;
            out[j++] = (ch < 128u) ? (char)ch : '?';
        }
        out[j] = '\0';
    }
}

#include <sys/stat.h>
#include <unistd.h>
#ifdef VITA3DS_VITA
#include <psp2/io/dirent.h>
#else
#include <dirent.h>
#endif

static void clear_dir_files(const char *dir) {
    if (!dir || !dir[0]) return;
#ifdef VITA3DS_VITA
    SceUID dfd = sceIoDopen(dir);
    if (dfd < 0) return;
    SceIoDirent ent;
    while (sceIoDread(dfd, &ent) > 0) {
        if (ent.d_name[0] == '.') continue;
        char full[544];
        snprintf(full, sizeof(full), "%s/%s", dir, ent.d_name);
        sceIoRemove(full);
    }
    sceIoDclose(dfd);
#else
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        char full[544];
        snprintf(full, sizeof(full), "%s/%s", dir, ent->d_name);
        remove(full);
    }
    closedir(d);
#endif
}

static void ensure_parent_dirs(const char *fullpath) {
    char tmp[544];
    snprintf(tmp, sizeof(tmp), "%s", fullpath);
    for (char *p = tmp + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
#ifdef VITA3DS_VITA
            sceIoMkdir(tmp, 0777);
#else
            mkdir(tmp, 0755);
#endif
            *p = '/';
        }
    }
}

void v3ds_fs_handle_ipc(V3dsCpu *cpu, uint32_t *cmd) {
    (void)cpu;
    uint16_t id = (uint16_t)(cmd[0] >> 16);
    switch (id) {
    case 0x0801: /* Initialize */
    case 0x0861: /* InitializeWithSdkVersion */
        cmd[0] = (cmd[0] & 0xFFFF0000u) | 0x0040u;
        cmd[1] = 0u;
        break;
    case 0x080C: /* OpenArchive */ {
        uint32_t arch_id = cmd[1];
        cmd[0] = 0x080C00C0u;
        cmd[1] = 0u;
        cmd[2] = arch_id; /* Return archive_id as 64-bit handle low */
        cmd[3] = 0u;
        break;
    }
    case 0x080E: /* CloseArchive */
        cmd[0] = 0x080E0040u;
        cmd[1] = 0u;
        break;
    case 0x0808: /* CreateFile */ {
        uint32_t arch_id = cmd[2];
        uint32_t ftype   = cmd[4];
        uint32_t fsize   = cmd[5];
        uint64_t file_sz = ((uint64_t)cmd[8] << 32) | cmd[7];
        uint32_t fptr    = cmd[10];
        char path[256];
        decode_fs_path(ftype, fptr, fsize, path, sizeof(path));
        char full[544];
        const char *base = (arch_id == 0x00000006u || arch_id == 0x00000007u) ? g_extdata_dir : g_save_dir;
        snprintf(full, sizeof(full), "%s/%s", base, path[0] == '/' ? path + 1 : path);
        ensure_parent_dirs(full);
        FILE *fp = fopen(full, "wb");
        if (fp) {
            if (file_sz > 0 && file_sz <= (16ULL * 1024ULL * 1024ULL)) {
                uint8_t zero[1024];
                memset(zero, 0, sizeof(zero));
                uint64_t rem = file_sz;
                while (rem > 0) {
                    size_t chunk = (rem > sizeof(zero)) ? sizeof(zero) : (size_t)rem;
                    fwrite(zero, 1, chunk, fp);
                    rem -= chunk;
                }
            }
            fclose(fp);
            v3ds_logf("[FS] CreateFile(arch=0x%X '%s', %llu B)\n", arch_id, full, (unsigned long long)file_sz);
            cmd[0] = 0x08080040u;
            cmd[1] = 0u;
        } else {
            cmd[0] = 0x08080040u;
            cmd[1] = 0xC8804478u;
        }
        break;
    }
    case 0x0809: /* CreateDirectory */ {
        uint32_t arch_id = cmd[2];
        uint32_t ftype   = cmd[4];
        uint32_t fsize   = cmd[5];
        uint32_t fptr    = cmd[8];
        char path[256];
        decode_fs_path(ftype, fptr, fsize, path, sizeof(path));
        char full[544];
        const char *base = (arch_id == 0x00000006u || arch_id == 0x00000007u) ? g_extdata_dir : g_save_dir;
        snprintf(full, sizeof(full), "%s/%s/", base, path[0] == '/' ? path + 1 : path);
        ensure_parent_dirs(full);
        cmd[0] = 0x08090040u;
        cmd[1] = 0u;
        break;
    }
    case 0x0804: /* DeleteFile */ {
        uint32_t arch_id = cmd[2];
        uint32_t ftype   = cmd[4];
        uint32_t fsize   = cmd[5];
        uint32_t fptr    = cmd[7];
        char path[256];
        decode_fs_path(ftype, fptr, fsize, path, sizeof(path));
        char full[544];
        const char *base = (arch_id == 0x00000006u || arch_id == 0x00000007u) ? g_extdata_dir : g_save_dir;
        snprintf(full, sizeof(full), "%s/%s", base, path[0] == '/' ? path + 1 : path);
        remove(full);
        cmd[0] = 0x08040040u;
        cmd[1] = 0u;
        break;
    }
    case 0x080B: /* OpenDirectory */ {
        uint32_t h = v3ds_handle_alloc(V3DS_OBJ_FS_DIR);
        cmd[0] = 0x080B0042u;
        cmd[1] = 0u;
        cmd[2] = 0x10u;
        cmd[3] = h;
        break;
    }
    case 0x0802: /* OpenFile */
    case 0x0803: /* OpenFileDirectly */ {
        bool direct = (id == 0x0803);
        uint32_t arch_id = cmd[2];
        uint32_t ftype = direct ? cmd[5] : cmd[4];
        uint32_t fsize = direct ? cmd[6] : cmd[5];
        uint32_t fptr  = direct ? cmd[12] : cmd[9];
        uint32_t flags = direct ? cmd[7] : cmd[6];
        char path[256];
        decode_fs_path(ftype, fptr, fsize, path, sizeof(path));

        V3dsFsFile *ff = (V3dsFsFile *)calloc(1, sizeof(V3dsFsFile));
        bool ok = false;
        if (arch_id == 0x00000003u || arch_id == 0x2345678Au) { /* RomFS / SelfNCCH */
            if (ftype == 1u || ftype == 2u) {
                /* Raw RomFS Level-3 image mount (nn::fs::MountRom) */
                if (g_romfs.fp && g_romfs.l3_total_size > 0ULL) {
                    ff->is_romfs      = true;
                    ff->romfs_abs_off = g_romfs.l3_base_off;
                    ff->romfs_size    = g_romfs.l3_total_size;
                    ok = true;
                    v3ds_logf("[FS] OpenFile%s(arch=0x%X, raw RomFS L3)\n", direct ? "Directly" : "", arch_id);
                }
            } else if (romfs_find_file(path, &ff->romfs_abs_off, &ff->romfs_size)) {
                ff->is_romfs = true;
                ok = true;
                v3ds_logf("[FS] OpenFile%s(RomFS '%s', %llu B)\n", direct ? "Directly" : "", path, (unsigned long long)ff->romfs_size);
            }
        } else { /* SaveData / ExtData / SharedExtData */
            char full[544];
            const char *base = (arch_id == 0x00000006u || arch_id == 0x00000007u) ? g_extdata_dir : g_save_dir;
            snprintf(full, sizeof(full), "%s/%s", base, path[0] == '/' ? path + 1 : path);
            ff->host_fp = fopen(full, "r+b");
            if (!ff->host_fp && (flags & 4u /* CREATE */)) {
                ensure_parent_dirs(full);
                ff->host_fp = fopen(full, "w+b");
            }
            if (ff->host_fp) {
                ok = true;
                v3ds_logf("[FS] OpenFile%s(Save/Ext '%s')\n", direct ? "Directly" : "", full);
            }
        }

        if (!ok) {
            free(ff);
            cmd[0] = ((uint32_t)id << 16) | 0x0040u;
            cmd[1] = 0xC8804478u; /* File not found */
            return;
        }

        uint32_t h = v3ds_handle_alloc(V3DS_OBJ_FS_FILE);
        V3dsObject *o = v3ds_handle_get(h);
        o->extra = ff;
        cmd[0] = ((uint32_t)id << 16) | 0x0042u;
        cmd[1] = 0u;
        cmd[2] = 0x10u; /* Move handle descriptor (1 handle) */
        cmd[3] = h;
        break;
    }
    case 0x080D: /* ControlArchive (CommitSaveData / archive control) */
    case 0x0862: /* SetPriority */
        cmd[0] = ((uint32_t)id << 16) | 0x0040u;
        cmd[1] = 0u;
        break;
    case 0x0863: /* GetPriority */
        cmd[0] = 0x08630080u;
        cmd[1] = 0u;
        cmd[2] = 0u;
        break;
    case 0x0845: /* GetFormatInfo */
        cmd[0] = 0x08450140u;
        cmd[1] = 0u;
        cmd[2] = 512u * 1024u; /* total_size */
        cmd[3] = 64u;          /* number_of_directories */
        cmd[4] = 64u;          /* number_of_files */
        cmd[5] = 0u;           /* duplicate_data */
        break;
    case 0x084C: /* FormatSaveData */
    case 0x080F: /* FormatThisUserSaveData */
        clear_dir_files(g_save_dir);
        v3ds_logf("[FS] FormatSaveData('%s')\n", g_save_dir);
        cmd[0] = ((uint32_t)id << 16) | 0x0040u;
        cmd[1] = 0u;
        break;
    default:
        v3ds_logf("[FS] Unhandled fs:USER IPC 0x%04X (hdr=0x%08X a1=0x%X a2=0x%X)\n",
                  id, cmd[0], cmd[1], cmd[2]);
        cmd[0] = ((uint32_t)id << 16) | 0x0040u;
        cmd[1] = 0u;
        break;
    }
}

void v3ds_fs_handle_file_ipc(V3dsCpu *cpu, V3dsObject *obj, uint32_t *cmd) {
    (void)cpu;
    V3dsFsFile *ff = (V3dsFsFile *)obj->extra;
    uint16_t id = (uint16_t)(cmd[0] >> 16);
    if (!ff) { cmd[1] = 0xD8E007F7u; return; }

    switch (id) {
    case 0x0802: /* File::Read */ {
        uint64_t off = ((uint64_t)cmd[2] << 32) | cmd[1];
        uint32_t len = cmd[3];
        uint32_t dst_va = cmd[5];
        uint8_t *dst = (uint8_t *)v3ds_va_to_host(dst_va);
        uint32_t nread = 0u;
        if (ff->is_romfs) {
            if (off < ff->romfs_size) {
                uint64_t avail = ff->romfs_size - off;
                if (len > avail) len = (uint32_t)avail;
                uint64_t abs_pos = ff->romfs_abs_off + off;
                v3ds_mutex_lock(&g_romfs.io_lock);
                if (g_romfs.cur_pos != abs_pos) {
                    fseeko(g_romfs.fp, (off_t)abs_pos, SEEK_SET);
                }
                nread = (uint32_t)fread(dst, 1, len, g_romfs.fp);
                g_romfs.cur_pos = abs_pos + nread;
                v3ds_mutex_unlock(&g_romfs.io_lock);
            }
        } else if (ff->host_fp) {
            fseeko(ff->host_fp, (off_t)off, SEEK_SET);
            nread = (uint32_t)fread(dst, 1, len, ff->host_fp);
        }
        g_v3ds.stats.fs_reads++;
        cmd[0] = 0x08020082u;
        cmd[1] = 0u;
        cmd[2] = nread;
        break;
    }
    case 0x0803: /* File::Write */ {
        uint64_t off = ((uint64_t)cmd[2] << 32) | cmd[1];
        uint32_t len = cmd[3];
        uint32_t src_va = cmd[6];
        const uint8_t *src = (const uint8_t *)v3ds_va_to_host(src_va);
        uint32_t nw = 0u;
        if (!ff->is_romfs && ff->host_fp) {
            fseek(ff->host_fp, (long)off, SEEK_SET);
            nw = (uint32_t)fwrite(src, 1, len, ff->host_fp);
            fflush(ff->host_fp);
        }
        cmd[0] = 0x08030082u;
        cmd[1] = 0u;
        cmd[2] = nw;
        break;
    }
    case 0x0804: /* File::GetSize */ {
        uint64_t sz = 0u;
        if (ff->is_romfs) {
            sz = ff->romfs_size;
        } else if (ff->host_fp) {
            fseek(ff->host_fp, 0, SEEK_END);
            sz = (uint64_t)ftell(ff->host_fp);
        }
        cmd[0] = 0x080400C0u;
        cmd[1] = 0u;
        cmd[2] = (uint32_t)(sz & 0xFFFFFFFFu);
        cmd[3] = (uint32_t)(sz >> 32);
        break;
    }
    case 0x0805: /* File::SetSize */ {
        uint64_t new_sz = ((uint64_t)cmd[2] << 32) | cmd[1];
        if (!ff->is_romfs && ff->host_fp) {
            fflush(ff->host_fp);
            if (ftruncate(fileno(ff->host_fp), (off_t)new_sz) != 0) {
                v3ds_logf("[FS] ftruncate(%llu) failed\n", (unsigned long long)new_sz);
            }
        }
        cmd[0] = 0x08050040u;
        cmd[1] = 0u;
        break;
    }
    case 0x0808: /* File::Close */
        if (ff->host_fp) { fclose(ff->host_fp); ff->host_fp = NULL; }
        free(ff);
        obj->extra = NULL;
        cmd[0] = 0x08080040u;
        cmd[1] = 0u;
        break;
    case 0x0809: /* File::Flush */
        if (ff->host_fp) fflush(ff->host_fp);
        cmd[0] = 0x08090040u;
        cmd[1] = 0u;
        break;
    case 0x080C: /* File::SetPriority */
        cmd[0] = 0x080C0040u;
        cmd[1] = 0u;
        break;
    case 0x080D: /* File::GetPriority */
        cmd[0] = 0x080D0080u;
        cmd[1] = 0u;
        cmd[2] = 0u;
        break;
    default:
        v3ds_logf("[FS] Unhandled File IPC 0x%04X (hdr=0x%08X a1=0x%X a2=0x%X)\n",
                  id, cmd[0], cmd[1], cmd[2]);
        cmd[0] = ((uint32_t)id << 16) | 0x0040u;
        cmd[1] = 0u;
        break;
    }
}

void v3ds_fs_handle_dir_ipc(V3dsCpu *cpu, V3dsObject *obj, uint32_t *cmd) {
    (void)cpu; (void)obj;
    uint16_t id = (uint16_t)(cmd[0] >> 16);
    cmd[0] = ((uint32_t)id << 16) | 0x0080u;
    cmd[1] = 0u;
    cmd[2] = 0u;
}
