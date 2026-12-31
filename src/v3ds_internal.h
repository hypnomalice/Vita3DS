/* SPDX-License-Identifier: MIT */
#ifndef V3DS_INTERNAL_H
#define V3DS_INTERNAL_H

#include "vita3ds/v3ds_os.h"

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef VITA3DS_HOST_ONLY
#include <pthread.h>
typedef pthread_mutex_t V3dsMutex;
typedef pthread_cond_t  V3dsCond;
#else
#include <psp2/kernel/threadmgr.h>
typedef SceKernelLwMutexWork V3dsMutex;
typedef SceKernelLwCondWork  V3dsCond;
#endif

void v3ds_mutex_init(V3dsMutex *m);
void v3ds_mutex_lock(V3dsMutex *m);
void v3ds_mutex_unlock(V3dsMutex *m);
void v3ds_cond_init(V3dsCond *c, V3dsMutex *m);
void v3ds_cond_signal(V3dsCond *c);
void v3ds_cond_broadcast(V3dsCond *c);
bool v3ds_cond_wait_ns(V3dsCond *c, V3dsMutex *m, int64_t timeout_ns);
uint64_t v3ds_now_ticks_268mhz(void);
void v3ds_sleep_ns(int64_t ns);

/* Handle table types */
typedef enum V3dsObjType {
    V3DS_OBJ_NONE = 0,
    V3DS_OBJ_THREAD,
    V3DS_OBJ_EVENT,
    V3DS_OBJ_SEMA,
    V3DS_OBJ_MUTEX,
    V3DS_OBJ_ARBITER,
    V3DS_OBJ_SHARED_MEM,
    V3DS_OBJ_SESSION,
    V3DS_OBJ_RESLIMIT,
    V3DS_OBJ_FS_FILE,
    V3DS_OBJ_FS_DIR,
} V3dsObjType;

typedef enum V3dsSvcKind {
    V3DS_SVC_SRV = 1,
    V3DS_SVC_GSP_GPU,
    V3DS_SVC_GSP_LCD,
    V3DS_SVC_HID_USER,
    V3DS_SVC_APT_U,
    V3DS_SVC_CFG_U,
    V3DS_SVC_FS_USER,
    V3DS_SVC_DSP_DSP,
    V3DS_SVC_Y2R_U,
    V3DS_SVC_PTM_U,
    V3DS_SVC_NDM_U,
    V3DS_SVC_STUB,
} V3dsSvcKind;

typedef struct V3dsObject {
    V3dsObjType type;
    uint32_t    refcount;
    bool        signaled;
    bool        sticky;     /* true = manual-reset event */
    int32_t     sema_count;
    int32_t     sema_max;
    uint32_t    mutex_owner;
    uint32_t    mutex_depth;
    uint32_t    tid;
    V3dsSvcKind svc_kind;
    char        svc_name[12];
    uint32_t    shmem_va;
    uint32_t    shmem_size;
    void       *shmem_host;
    void       *extra;      /* fs file/dir handle or thread ptr */
} V3dsObject;

#define V3DS_MAX_HANDLES 1024u
#define V3DS_MAX_WAITERS 32u

typedef struct V3dsWaiter {
    bool     active;
    bool     is_arbiter;
    uint32_t tid;
    uint32_t arb_addr;
    uint32_t handles[32];
    uint32_t count;
    V3dsCond cond;
} V3dsWaiter;

typedef struct V3dsOsState {
    V3dsConfig    cfg;
    VpicaContext *pica;
    V3dsStats     stats;

    V3dsMutex     lock;
    V3dsCond      wait_cond;
    V3dsWaiter    waiters[V3DS_MAX_WAITERS];
    uint32_t      active_waiter_mask;
    V3dsObject    objs[V3DS_MAX_HANDLES];

    /* Special kernel handles */
    uint32_t      h_reslimit;
    uint32_t      h_hid_shmem;
    uint32_t      h_hid_events[5];
    uint32_t      h_gsp_shmem;
    uint32_t      h_gsp_irq_event;
    uint32_t      h_apt_lock;
    uint32_t      h_apt_notif_event;
    uint32_t      h_apt_resume_event;
    uint32_t      h_dsp_sema_event;
    uint32_t      h_dsp_pipe_event;
    uint32_t      h_y2r_done_event;
    uint32_t      h_shared_font_mem;

    uint32_t      prev_buttons;

    uint32_t      gsp_irq_shmem_va;
    uint32_t      gsp_thread_id;
    uint8_t      *hid_shmem_host;
    uint8_t      *gsp_shmem_host;
    uint8_t      *shared_page_host;

    uint32_t      next_tid;
    uint32_t      next_shmem_va;
    bool          initialized;
} V3dsOsState;

extern V3dsOsState g_v3ds;

void     v3ds_logf(const char *fmt, ...);
uint32_t v3ds_handle_alloc(V3dsObjType type);
V3dsObject *v3ds_handle_get(uint32_t h);
void     v3ds_handle_close(uint32_t h);
void     v3ds_event_signal(uint32_t h);
void     v3ds_event_clear(uint32_t h);
void     v3ds_gsp_push_irq(uint8_t ev);

/* Memory subsystem */
bool     v3ds_mem_init(void);
void     v3ds_mem_shutdown(void);
uint32_t v3ds_mem_control(uint32_t *out_addr, uint32_t addr0, uint32_t addr1, uint32_t size, uint32_t op, uint32_t perm);
void    *v3ds_mem_alloc_shared(uint32_t size, uint32_t *out_va);

/* IPC service dispatch */
void     v3ds_ipc_dispatch(V3dsCpu *cpu, uint32_t handle);

/* Filesystem subsystem (.cci / romfs.bin IVFC + save/extdata) */
bool     v3ds_fs_init(const char *cci_or_romfs_path, const char *save_dir, const char *extdata_dir);
void     v3ds_fs_shutdown(void);
void     v3ds_fs_handle_ipc(V3dsCpu *cpu, uint32_t *cmd);
void     v3ds_fs_handle_file_ipc(V3dsCpu *cpu, V3dsObject *obj, uint32_t *cmd);
void     v3ds_fs_handle_dir_ipc(V3dsCpu *cpu, V3dsObject *obj, uint32_t *cmd);

/* DSP audio subsystem */
bool     v3ds_dsp_init(void);
void     v3ds_dsp_shutdown(void);
void     v3ds_dsp_handle_ipc(V3dsCpu *cpu, uint32_t *cmd);
void     v3ds_dsp_tick_frame(void);

/* Y2R YUV->RGB subsystem */
void     v3ds_y2r_init(void);
void     v3ds_y2r_handle_ipc(V3dsCpu *cpu, uint32_t *cmd);

#endif /* V3DS_INTERNAL_H */
