/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
#include "v3ds_internal.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef VITA3DS_HOST_ONLY
#include <time.h>
#include <errno.h>
#else
#include <psp2/kernel/processmgr.h>
#endif

V3dsOsState g_v3ds;

/* ---- Platform Primitives ---- */

void v3ds_mutex_init(V3dsMutex *m) {
#ifdef VITA3DS_HOST_ONLY
    pthread_mutex_init(m, NULL);
#else
    sceKernelCreateLwMutex(m, "v3ds_mtx", SCE_KERNEL_MUTEX_ATTR_RECURSIVE, 0, NULL);
#endif
}

void v3ds_mutex_lock(V3dsMutex *m) {
#ifdef VITA3DS_HOST_ONLY
    pthread_mutex_lock(m);
#else
    sceKernelLockLwMutex(m, 1, NULL);
#endif
}

void v3ds_mutex_unlock(V3dsMutex *m) {
#ifdef VITA3DS_HOST_ONLY
    pthread_mutex_unlock(m);
#else
    sceKernelUnlockLwMutex(m, 1);
#endif
}

void v3ds_cond_init(V3dsCond *c, V3dsMutex *m) {
#ifdef VITA3DS_HOST_ONLY
    (void)m;
    pthread_cond_init(c, NULL);
#else
    sceKernelCreateLwCond(c, "v3ds_cnd", 0, m, NULL);
#endif
}

void v3ds_cond_signal(V3dsCond *c) {
#ifdef VITA3DS_HOST_ONLY
    pthread_cond_signal(c);
#else
    sceKernelSignalLwCond(c);
#endif
}

void v3ds_cond_broadcast(V3dsCond *c) {
#ifdef VITA3DS_HOST_ONLY
    pthread_cond_broadcast(c);
#else
    sceKernelSignalLwCondAll(c);
#endif
}

bool v3ds_cond_wait_ns(V3dsCond *c, V3dsMutex *m, int64_t timeout_ns) {
#ifdef VITA3DS_HOST_ONLY
    if (timeout_ns < 0) {
        pthread_cond_wait(c, m);
        return true;
    }
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec  += timeout_ns / 1000000000LL;
    ts.tv_nsec += timeout_ns % 1000000000LL;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    return pthread_cond_timedwait(c, m, &ts) == 0;
#else
    (void)m;
    if (timeout_ns < 0) {
        sceKernelWaitLwCond(c, NULL);
        return true;
    }
    int64_t us64 = timeout_ns / 1000LL;
    if (us64 <= 0) us64 = 1;
    if (us64 > 0x7FFFFFFFLL) us64 = 0x7FFFFFFFLL;
    SceUInt us = (SceUInt)us64;
    return sceKernelWaitLwCond(c, &us) == 0;
#endif
}

uint64_t v3ds_now_ticks_268mhz(void) {
#ifdef VITA3DS_HOST_ONLY
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
    return (ns * 268111856ULL) / 1000000000ULL;
#else
    uint64_t us = sceKernelGetProcessTimeWide();
    return (us * 268111856ULL) / 1000000ULL;
#endif
}

void v3ds_sleep_ns(int64_t ns) {
    if (ns <= 0) return;
#ifdef VITA3DS_HOST_ONLY
    struct timespec ts;
    ts.tv_sec  = ns / 1000000000LL;
    ts.tv_nsec = ns % 1000000000LL;
    nanosleep(&ts, NULL);
#else
    SceUInt us = (SceUInt)(ns / 1000LL);
    if (us == 0u) us = 1u;
    sceKernelDelayThread(us);
#endif
}

void v3ds_logf(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (g_v3ds.cfg.log_fn) {
        g_v3ds.cfg.log_fn(buf);
    } else {
        fputs(buf, stderr);
    }
}

/* ---- Handle Table ---- */

uint32_t v3ds_handle_alloc(V3dsObjType type) {
    v3ds_mutex_lock(&g_v3ds.lock);
    for (uint32_t i = 1u; i < V3DS_MAX_HANDLES; ++i) {
        if (g_v3ds.objs[i].type == V3DS_OBJ_NONE) {
            memset(&g_v3ds.objs[i], 0, sizeof(V3dsObject));
            g_v3ds.objs[i].type = type;
            g_v3ds.objs[i].refcount = 1u;
            v3ds_mutex_unlock(&g_v3ds.lock);
            return 0x00010000u | i;
        }
    }
    v3ds_mutex_unlock(&g_v3ds.lock);
    return 0u;
}

V3dsObject *v3ds_handle_get(uint32_t h) {
    if (h == 0xFFFF8001u || h == 0xFFFF8000u) return NULL;
    uint32_t idx = h & 0xFFFFu;
    if (idx == 0u || idx >= V3DS_MAX_HANDLES) return NULL;
    if (g_v3ds.objs[idx].type == V3DS_OBJ_NONE) return NULL;
    return &g_v3ds.objs[idx];
}

void v3ds_handle_close(uint32_t h) {
    v3ds_mutex_lock(&g_v3ds.lock);
    V3dsObject *o = v3ds_handle_get(h);
    if (o) {
        if (o->refcount > 1u) {
            o->refcount--;
        } else {
            o->type = V3DS_OBJ_NONE;
        }
    }
    v3ds_mutex_unlock(&g_v3ds.lock);
}

/* Targeted per-waiter wakeup (caller holds g_v3ds.lock) — eliminates thundering herd! */
static void wake_handle_locked(uint32_t h) {
    uint32_t mask = g_v3ds.active_waiter_mask;
    while (mask) {
        uint32_t idx = (uint32_t)__builtin_ctz(mask);
        mask &= (mask - 1u);
        V3dsWaiter *w = &g_v3ds.waiters[idx];
        for (uint32_t i = 0; i < w->count; ++i) {
            if (w->handles[i] == h) {
                v3ds_cond_signal(&w->cond);
                break;
            }
        }
    }
}

void v3ds_event_signal(uint32_t h) {
    v3ds_mutex_lock(&g_v3ds.lock);
    V3dsObject *o = v3ds_handle_get(h);
    if (o && o->type == V3DS_OBJ_EVENT) {
        o->signaled = true;
        if (g_v3ds.active_waiter_mask) wake_handle_locked(h);
    }
    v3ds_mutex_unlock(&g_v3ds.lock);
}

void v3ds_event_clear(uint32_t h) {
    v3ds_mutex_lock(&g_v3ds.lock);
    V3dsObject *o = v3ds_handle_get(h);
    if (o && o->type == V3DS_OBJ_EVENT) {
        o->signaled = false;
    }
    v3ds_mutex_unlock(&g_v3ds.lock);
}

/* ---- Guest Thread Spawning ---- */

typedef struct V3dsThreadArgs {
    uint32_t entry_va;
    uint32_t arg;
    uint32_t stack_top;
    uint32_t tid;
    uint32_t handle;
} V3dsThreadArgs;

static void run_guest_thread(V3dsThreadArgs *ta) {
    V3dsCpu cpu;
    memset(&cpu, 0, sizeof(cpu));
    cpu.r[0]    = ta->arg;
    cpu.r[13]   = ta->stack_top;
    cpu.r[14]   = 0xDEADC0DEu;
    cpu.r[15]   = ta->entry_va;
    cpu.tid     = ta->tid;
    cpu.tls_va  = V3DS_VA_TLS_BASE + ta->tid * 0x200u;
    cpu.running = true;
    uint32_t thread_handle = ta->handle;
    free(ta);

    g_v3ds.stats.active_threads++;
    v3ds_call_indirect(&cpu, cpu.r[15]);
    g_v3ds.stats.active_threads--;

    /* Signal thread handle so svcWaitSynchronization1/N (Thread::Join) wakes up */
    v3ds_mutex_lock(&g_v3ds.lock);
    V3dsObject *to = v3ds_handle_get(thread_handle);
    if (to && to->type == V3DS_OBJ_THREAD) {
        to->signaled = true;
        if (g_v3ds.active_waiter_mask) wake_handle_locked(thread_handle);
    }
    v3ds_mutex_unlock(&g_v3ds.lock);
}

#ifdef VITA3DS_HOST_ONLY
static void *host_thread_trampoline(void *p) {
    run_guest_thread((V3dsThreadArgs *)p);
    return NULL;
}
#else
static int vita_thread_trampoline(SceSize args, void *argp) {
    (void)args;
    V3dsThreadArgs *ta = *(V3dsThreadArgs **)argp;
    run_guest_thread(ta);
    return 0;
}
#endif

static uint32_t spawn_guest_thread(uint32_t entry_va, uint32_t arg, uint32_t stack_top) {
    uint32_t h = v3ds_handle_alloc(V3DS_OBJ_THREAD);
    V3dsThreadArgs *ta = (V3dsThreadArgs *)calloc(1, sizeof(V3dsThreadArgs));
    if (!ta) return 0u;
    ta->entry_va  = entry_va;
    ta->arg       = arg;
    ta->stack_top = stack_top;
    ta->tid       = ++g_v3ds.next_tid;
    ta->handle    = h;
    V3dsObject *to = v3ds_handle_get(h);
    if (to) to->tid = ta->tid;

#ifdef VITA3DS_HOST_ONLY
    pthread_t th;
    pthread_create(&th, NULL, host_thread_trampoline, ta);
    pthread_detach(th);
#else
    /* Pin guest workers to Core 1 + Core 2 (0x60000) so Core 0 stays dedicated to VitaGXM + VSync */
    SceUID th = sceKernelCreateThread("v3ds_worker", vita_thread_trampoline, 0x10000100, 0x40000, 0, 0x60000, NULL);
    if (th >= 0) {
        sceKernelStartThread(th, sizeof(ta), &ta);
    }
#endif
    return h;
}

/* ---- WaitSynchronization ---- */

static bool handle_is_ready(const V3dsCpu *cpu, const V3dsObject *o) {
    if (!o) return false;
    if (o->type == V3DS_OBJ_THREAD) return o->signaled;
    if (o->type == V3DS_OBJ_EVENT)  return o->signaled;
    if (o->type == V3DS_OBJ_SEMA)   return o->sema_count > 0;
    if (o->type == V3DS_OBJ_MUTEX)  return (o->mutex_depth == 0u || o->mutex_owner == cpu->tid);
    return false;
}

static void handle_acquire(const V3dsCpu *cpu, V3dsObject *o) {
    if (!o) return;
    if (o->type == V3DS_OBJ_EVENT && !o->sticky) {
        o->signaled = false;
    } else if (o->type == V3DS_OBJ_SEMA && o->sema_count > 0) {
        o->sema_count--;
    } else if (o->type == V3DS_OBJ_MUTEX) {
        o->mutex_owner = cpu->tid;
        o->mutex_depth++;
    }
}

static uint32_t wait_handles(V3dsCpu *cpu, const uint32_t *handles, uint32_t count, bool wait_all, int64_t timeout_ns, int32_t *out_idx) {
    v3ds_mutex_lock(&g_v3ds.lock);
    for (;;) {
        if (wait_all && count > 0u) {
            bool all_ok = true;
            for (uint32_t i = 0; i < count; ++i) {
                if (!handle_is_ready(cpu, v3ds_handle_get(handles[i]))) {
                    all_ok = false;
                    break;
                }
            }
            if (all_ok) {
                for (uint32_t i = 0; i < count; ++i) {
                    handle_acquire(cpu, v3ds_handle_get(handles[i]));
                }
                if (out_idx) *out_idx = 0;
                v3ds_mutex_unlock(&g_v3ds.lock);
                return 0u;
            }
        } else {
            for (uint32_t i = 0; i < count; ++i) {
                V3dsObject *o = v3ds_handle_get(handles[i]);
                if (handle_is_ready(cpu, o)) {
                    handle_acquire(cpu, o);
                    if (out_idx) *out_idx = (int32_t)i;
                    v3ds_mutex_unlock(&g_v3ds.lock);
                    return 0u;
                }
            }
        }
        if (timeout_ns == 0) {
            v3ds_mutex_unlock(&g_v3ds.lock);
            return 0x09401BFEu; /* Timeout */
        }
        uint32_t free_mask = ~g_v3ds.active_waiter_mask;
        bool ok;
        if (free_mask) {
            uint32_t widx = (uint32_t)__builtin_ctz(free_mask);
            V3dsWaiter *w = &g_v3ds.waiters[widx];
            w->active     = true;
            w->is_arbiter = false;
            w->tid        = cpu->tid;
            w->count      = (count <= 32u) ? count : 32u;
            memcpy(w->handles, handles, w->count * sizeof(uint32_t));
            g_v3ds.active_waiter_mask |= (1u << widx);
            ok = v3ds_cond_wait_ns(&w->cond, &g_v3ds.lock, timeout_ns);
            w->active = false;
            g_v3ds.active_waiter_mask &= ~(1u << widx);
        } else {
            ok = v3ds_cond_wait_ns(&g_v3ds.wait_cond, &g_v3ds.lock, timeout_ns);
        }
        if (!ok) {
            v3ds_mutex_unlock(&g_v3ds.lock);
            return 0x09401BFEu;
        }
    }
}

/* ---- SVC Dispatcher (all 23 PLvsPW SVCs + standard 3DS SVCs) ---- */

void v3ds_svc_call(V3dsCpu *cpu, uint32_t svc_num) {
    g_v3ds.stats.svc_count++;
#ifdef VITA3DS_HOST_ONLY
    if (getenv("V3DS_TRACE_IPC") && g_v3ds.stats.svc_count <= 200) {
        v3ds_logf("[SVC #%llu] 0x%02X r0=0x%X r1=0x%X r2=0x%X r3=0x%X lr=0x%X\n",
                  (unsigned long long)g_v3ds.stats.svc_count, svc_num,
                  cpu->r[0], cpu->r[1], cpu->r[2], cpu->r[3], cpu->r[14]);
    }
#endif
    switch (svc_num) {
    case 0x01: /* ControlMemory */ {
        uint32_t out_addr = 0u;
        uint32_t res = v3ds_mem_control(&out_addr, cpu->r[1], cpu->r[2], cpu->r[3], cpu->r[0], cpu->r[4]);
        cpu->r[0] = res;
        cpu->r[1] = out_addr;
        break;
    }
    case 0x03: /* ExitProcess */
        v3ds_logf("[SVC] ExitProcess called!\n");
        cpu->running = false;
        break;
    case 0x08: /* CreateThread */ {
        uint32_t h = spawn_guest_thread(cpu->r[1], cpu->r[2], cpu->r[3]);
        cpu->r[0] = h ? 0u : 0xD8600401u;
        cpu->r[1] = h;
        break;
    }
    case 0x09: /* ExitThread */
        cpu->running = false;
        break;
    case 0x0A: /* SleepThread */ {
        int64_t ns = (int64_t)(((uint64_t)cpu->r[1] << 32) | cpu->r[0]);
        if (ns > 0) v3ds_sleep_ns(ns);
        break;
    }
    case 0x0B: /* GetThreadPriority */
        cpu->r[0] = 0u;
        cpu->r[1] = 0x30u;
        break;
    case 0x0C: /* SetThreadPriority */
        cpu->r[0] = 0u;
        break;
    case 0x13: /* CreateMutex */ {
        uint32_t h = v3ds_handle_alloc(V3DS_OBJ_MUTEX);
        V3dsObject *o = v3ds_handle_get(h);
        if (o && cpu->r[1]) {
            o->mutex_owner = cpu->tid;
            o->mutex_depth = 1u;
        }
        cpu->r[0] = 0u;
        cpu->r[1] = h;
        break;
    }
    case 0x14: /* ReleaseMutex */ {
        v3ds_mutex_lock(&g_v3ds.lock);
        V3dsObject *o = v3ds_handle_get(cpu->r[0]);
        if (o && o->type == V3DS_OBJ_MUTEX && o->mutex_depth > 0u) {
            o->mutex_depth--;
            if (o->mutex_depth == 0u) {
                o->mutex_owner = 0u;
                if (g_v3ds.active_waiter_mask) wake_handle_locked(cpu->r[0]);
            }
        }
        v3ds_mutex_unlock(&g_v3ds.lock);
        cpu->r[0] = 0u;
        break;
    }
    case 0x15: /* CreateSemaphore */ {
        uint32_t h = v3ds_handle_alloc(V3DS_OBJ_SEMA);
        V3dsObject *o = v3ds_handle_get(h);
        if (o) { o->sema_count = (int32_t)cpu->r[1]; o->sema_max = (int32_t)cpu->r[2]; }
        cpu->r[0] = 0u;
        cpu->r[1] = h;
        break;
    }
    case 0x16: /* ReleaseSemaphore */ {
        v3ds_mutex_lock(&g_v3ds.lock);
        V3dsObject *o = v3ds_handle_get(cpu->r[1]);
        int32_t prev = 0;
        if (o && o->type == V3DS_OBJ_SEMA) {
            prev = o->sema_count;
            o->sema_count += (int32_t)cpu->r[2];
            if (g_v3ds.active_waiter_mask) wake_handle_locked(cpu->r[1]);
        }
        v3ds_mutex_unlock(&g_v3ds.lock);
        cpu->r[0] = 0u;
        cpu->r[1] = (uint32_t)prev;
        break;
    }
    case 0x17: /* CreateEvent */ {
        uint32_t h = v3ds_handle_alloc(V3DS_OBJ_EVENT);
        V3dsObject *o = v3ds_handle_get(h);
        if (o) o->sticky = (cpu->r[1] == 1u);
        cpu->r[0] = 0u;
        cpu->r[1] = h;
        break;
    }
    case 0x18: /* SignalEvent */
        v3ds_event_signal(cpu->r[0]);
        cpu->r[0] = 0u;
        break;
    case 0x19: /* ClearEvent */
        v3ds_event_clear(cpu->r[0]);
        cpu->r[0] = 0u;
        break;
    case 0x1F: /* MapMemoryBlock */ {
        V3dsObject *o = v3ds_handle_get(cpu->r[0]);
        if (o && o->type == V3DS_OBJ_SHARED_MEM && o->shmem_host) {
            uint32_t va = cpu->r[1] ? cpu->r[1] : o->shmem_va;
            v3ds_mem_map_pages(va, o->shmem_host, o->shmem_size);
        }
        cpu->r[0] = 0u;
        break;
    }
    case 0x20: /* UnmapMemoryBlock */
        cpu->r[0] = 0u;
        break;
    case 0x21: /* CreateAddressArbiter */ {
        uint32_t h = v3ds_handle_alloc(V3DS_OBJ_ARBITER);
        cpu->r[0] = 0u;
        cpu->r[1] = h;
        break;
    }
    case 0x22: /* ArbitrateAddress */ {
        /* r0=arbiter, r1=addr, r2=type, r3=value, r4/r5=timeout_ns */
        uint32_t addr = cpu->r[1];
        uint32_t type = cpu->r[2];
        int32_t  val  = (int32_t)cpu->r[3];
        uint32_t res  = 0u;
        if (type == 0u /* SIGNAL */) {
            v3ds_mutex_lock(&g_v3ds.lock);
            v3ds_cond_broadcast(&g_v3ds.wait_cond);
            v3ds_mutex_unlock(&g_v3ds.lock);
        } else if (type >= 1u && type <= 4u) {
            bool dec = (type == 2u || type == 4u);
            bool has_to = (type == 3u || type == 4u);
            int64_t tns = has_to ? (int64_t)(((uint64_t)cpu->r[5] << 32) | cpu->r[4]) : -1;
            int32_t *ptr = (int32_t *)v3ds_va_to_host(addr);
            v3ds_mutex_lock(&g_v3ds.lock);
            int32_t cur = __atomic_load_n(ptr, __ATOMIC_SEQ_CST);
            if (cur < val) {
                if (dec) __atomic_fetch_sub(ptr, 1, __ATOMIC_SEQ_CST);
                if (!v3ds_cond_wait_ns(&g_v3ds.wait_cond, &g_v3ds.lock, tns)) {
                    res = 0x09401BFEu; /* Timeout */
                }
            }
            v3ds_mutex_unlock(&g_v3ds.lock);
        }
        cpu->r[0] = res;
        break;
    }
    case 0x23: /* CloseHandle */
        v3ds_handle_close(cpu->r[0]);
        cpu->r[0] = 0u;
        break;
    case 0x24: /* WaitSynchronization1 */ {
        uint32_t h = cpu->r[0];
        int64_t tns = (int64_t)(((uint64_t)cpu->r[3] << 32) | cpu->r[2]);
        cpu->r[0] = wait_handles(cpu, &h, 1u, false, tns, NULL);
        break;
    }
    case 0x25: /* WaitSynchronizationN */ {
        uint32_t handles_va = cpu->r[1];
        uint32_t count      = cpu->r[2];
        bool     wait_all   = (cpu->r[3] != 0u);
        int64_t  tns        = (int64_t)(((uint64_t)cpu->r[4] << 32) | cpu->r[0]);
        uint32_t tmp[32];
        if (count > 32u) count = 32u;
        for (uint32_t i = 0; i < count; ++i) tmp[i] = v3ds_ld32(handles_va + i * 4u);
        int32_t idx = -1;
        cpu->r[0] = wait_handles(cpu, tmp, count, wait_all, tns, &idx);
        cpu->r[1] = (uint32_t)idx;
        break;
    }
    case 0x27: /* DuplicateHandle */ {
        v3ds_mutex_lock(&g_v3ds.lock);
        V3dsObject *o = v3ds_handle_get(cpu->r[1]);
        if (o) o->refcount++;
        v3ds_mutex_unlock(&g_v3ds.lock);
        cpu->r[0] = 0u;
        cpu->r[1] = cpu->r[1];
        break;
    }
    case 0x28: /* GetSystemTick */ {
        uint64_t t = v3ds_now_ticks_268mhz();
        cpu->r[0] = (uint32_t)(t & 0xFFFFFFFFu);
        cpu->r[1] = (uint32_t)(t >> 32);
        break;
    }
    case 0x2D: /* ConnectToPort */ {
        const char *name = (const char *)v3ds_va_to_host(cpu->r[1]);
        uint32_t h = v3ds_handle_alloc(V3DS_OBJ_SESSION);
        V3dsObject *o = v3ds_handle_get(h);
        if (o) {
            o->svc_kind = (name && strcmp(name, "srv:") == 0) ? V3DS_SVC_SRV : V3DS_SVC_STUB;
            snprintf(o->svc_name, sizeof(o->svc_name), "%s", name ? name : "");
        }
        cpu->r[0] = 0u;
        cpu->r[1] = h;
        break;
    }
    case 0x32: /* SendSyncRequest */
        v3ds_ipc_dispatch(cpu, cpu->r[0]);
        cpu->r[0] = 0u;
        break;
    case 0x35: /* GetProcessId */
        cpu->r[0] = 0u;
        cpu->r[1] = 1u;
        break;
    case 0x37: /* GetThreadId */ {
        uint32_t th = cpu->r[1];
        uint32_t tid = cpu->tid;
        if (th != 0xFFFF8000u) {
            V3dsObject *to = v3ds_handle_get(th);
            if (to && to->tid) tid = to->tid;
        }
        cpu->r[0] = 0u;
        cpu->r[1] = tid;
        break;
    }
    case 0x38: /* GetResourceLimit */
        cpu->r[0] = 0u;
        cpu->r[1] = g_v3ds.h_reslimit;
        break;
    case 0x39: /* GetResourceLimitLimitValues */
    case 0x3A: /* GetResourceLimitCurrentValues */ {
        uint32_t out_va = cpu->r[0];
        uint32_t cnt    = cpu->r[3];
        for (uint32_t i = 0; i < cnt; ++i) {
            uint64_t v = (svc_num == 0x39) ? (64ULL * 1024ULL * 1024ULL) : (uint64_t)g_v3ds.stats.heap_used_bytes;
            v3ds_st64(out_va + i * 8u, v);
        }
        cpu->r[0] = 0u;
        break;
    }
    case 0x3C: /* Break */
        v3ds_logf("[SVC] Break(reason=%u)!\n", cpu->r[0]);
        cpu->running = false;
        break;
    case 0x3D: /* OutputDebugString */ {
        const char *s = (const char *)v3ds_va_to_host(cpu->r[0]);
        v3ds_logf("[3DS DBG] %.*s\n", (int)cpu->r[1], s);
        cpu->r[0] = 0u;
        break;
    }
    default:
        v3ds_logf("[SVC] Unhandled SVC 0x%02X (r0=0x%X r1=0x%X)\n", svc_num, cpu->r[0], cpu->r[1]);
        cpu->r[0] = 0u;
        break;
    }
}

void v3ds_dispatch_indirect(V3dsCpu *cpu, uint32_t target_va) {
    static uint32_t seen[64];
    static uint32_t seen_cnt = 0u;
    for (uint32_t i = 0; i < seen_cnt; ++i) {
        if (seen[i] == target_va) return;
    }
    if (seen_cnt < 64u) seen[seen_cnt++] = target_va;
    v3ds_logf("[CPU] Unmapped indirect jump/call to 0x%08X (lr=0x%08X sp=0x%08X)\n",
              target_va, cpu->r[14], cpu->r[13]);
    cpu->running = false;
}

/* ---- OS Lifecycle & Main Entry ---- */

void v3ds_gsp_push_irq(uint8_t ev) {
    if (!g_v3ds.h_gsp_irq_event || !g_v3ds.gsp_shmem_host) return;
    v3ds_mutex_lock(&g_v3ds.lock);
    uint8_t *iq = g_v3ds.gsp_shmem_host;
    uint8_t head = iq[0];
    uint8_t cnt  = iq[1];
    if (cnt < 0x34u) {
        iq[0x0C + ((head + cnt) % 0x34u)] = ev;
        iq[1] = (uint8_t)(cnt + 1u);
    }
    v3ds_mutex_unlock(&g_v3ds.lock);
    v3ds_event_signal(g_v3ds.h_gsp_irq_event);
}

static void on_pica_finalize(void *user) {
    (void)user;
    /* Signal GSP P3D completion interrupt (ID 5 = GSPGPU_EVENT_P3D) */
    v3ds_gsp_push_irq(5u);
}

bool v3ds_init(const V3dsConfig *cfg) {
    if (!cfg) return false;
    memset(&g_v3ds, 0, sizeof(g_v3ds));
    g_v3ds.cfg = *cfg;
    v3ds_mutex_init(&g_v3ds.lock);
    v3ds_cond_init(&g_v3ds.wait_cond, &g_v3ds.lock);
    for (uint32_t i = 0; i < V3DS_MAX_WAITERS; ++i) {
        v3ds_cond_init(&g_v3ds.waiters[i].cond, &g_v3ds.lock);
    }

    if (!v3ds_mem_init()) return false;

    /* Allocate core kernel handles & shared memory regions */
    g_v3ds.h_reslimit         = v3ds_handle_alloc(V3DS_OBJ_RESLIMIT);
    g_v3ds.h_apt_lock         = v3ds_handle_alloc(V3DS_OBJ_MUTEX);
    g_v3ds.h_apt_notif_event  = v3ds_handle_alloc(V3DS_OBJ_EVENT);
    g_v3ds.h_apt_resume_event = v3ds_handle_alloc(V3DS_OBJ_EVENT);
    g_v3ds.h_dsp_sema_event   = v3ds_handle_alloc(V3DS_OBJ_EVENT);
    g_v3ds.h_dsp_pipe_event   = v3ds_handle_alloc(V3DS_OBJ_EVENT);
    g_v3ds.h_y2r_done_event   = v3ds_handle_alloc(V3DS_OBJ_EVENT);
    for (int i = 0; i < 5; ++i) {
        g_v3ds.h_hid_events[i] = v3ds_handle_alloc(V3DS_OBJ_EVENT);
        V3dsObject *he = v3ds_handle_get(g_v3ds.h_hid_events[i]);
        if (he) he->refcount = 1000000u;
    }

    /* HID shared memory (0x2B0 -> 4 KiB) */
    g_v3ds.h_hid_shmem = v3ds_handle_alloc(V3DS_OBJ_SHARED_MEM);
    V3dsObject *ohid = v3ds_handle_get(g_v3ds.h_hid_shmem);
    ohid->shmem_size = 0x1000u;
    ohid->shmem_host = v3ds_mem_alloc_shared(ohid->shmem_size, &ohid->shmem_va);
    g_v3ds.hid_shmem_host = (uint8_t *)ohid->shmem_host;

    /* GSP shared memory (4 KiB) */
    g_v3ds.h_gsp_shmem = v3ds_handle_alloc(V3DS_OBJ_SHARED_MEM);
    V3dsObject *ogsp = v3ds_handle_get(g_v3ds.h_gsp_shmem);
    ogsp->shmem_size = 0x1000u;
    ogsp->shmem_host = v3ds_mem_alloc_shared(ogsp->shmem_size, &ogsp->shmem_va);
    g_v3ds.gsp_shmem_host = (uint8_t *)ogsp->shmem_host;

    /* Shared system font dummy region (for APT::GetSharedFont) */
    g_v3ds.h_shared_font_mem = v3ds_handle_alloc(V3DS_OBJ_SHARED_MEM);
    V3dsObject *ofont = v3ds_handle_get(g_v3ds.h_shared_font_mem);
    ofont->shmem_size = 0x10000u;
    ofont->shmem_host = v3ds_mem_alloc_shared(ofont->shmem_size, &ofont->shmem_va);

    /* Pin persistent kernel handles so guest CloseHandle never frees them */
    uint32_t pinned[] = {
        g_v3ds.h_reslimit, g_v3ds.h_apt_lock, g_v3ds.h_apt_notif_event,
        g_v3ds.h_apt_resume_event, g_v3ds.h_dsp_sema_event, g_v3ds.h_dsp_pipe_event,
        g_v3ds.h_y2r_done_event, g_v3ds.h_hid_shmem, g_v3ds.h_gsp_shmem,
        g_v3ds.h_shared_font_mem
    };
    for (size_t i = 0; i < sizeof(pinned) / sizeof(pinned[0]); ++i) {
        V3dsObject *po = v3ds_handle_get(pinned[i]);
        if (po) po->refcount = 1000000u;
    }

    /* Initialize VitaPICA GPU */
    VpicaConfig pcfg;
    memset(&pcfg, 0, sizeof(pcfg));
    pcfg.phys_to_host     = v3ds_phys_to_host;
    pcfg.on_finalize      = on_pica_finalize;
    pcfg.vgxm_ctx         = cfg->vgxm_ctx;
    pcfg.shader_cache_dir = cfg->shader_cache_dir;
    pcfg.widescreen.enable_hd_top = true;
    pcfg.widescreen.target_top_w = 960;
    pcfg.widescreen.target_top_h = 544;
    pcfg.widescreen.widescreen_x_scale = 907.0f / 960.0f;
    pcfg.widescreen.auto_detect_3d = true;
    g_v3ds.pica = vpica_create(&pcfg);

    v3ds_fs_init(cfg->cci_or_romfs_path, cfg->save_dir, cfg->extdata_dir);
    v3ds_dsp_init();
    v3ds_y2r_init();

    g_v3ds.next_tid = 1u;
    g_v3ds.initialized = true;
    return true;
}

void v3ds_shutdown(void) {
    if (!g_v3ds.initialized) return;
    v3ds_dsp_shutdown();
    v3ds_fs_shutdown();
    if (g_v3ds.pica) { vpica_destroy(g_v3ds.pica); g_v3ds.pica = NULL; }
    v3ds_mem_shutdown();
    g_v3ds.initialized = false;
}

VpicaContext *v3ds_get_pica(void) {
    return g_v3ds.pica;
}

void v3ds_update_input(const V3dsInputState *in) {
    if (!in || !g_v3ds.hid_shmem_host) return;
    /* Populate CTR HID SharedMem Pad (0x000) and Touch (0x0A8) ring buffers */
    uint8_t *m = g_v3ds.hid_shmem_host;

    /* Synthesize Circle Pad digital direction bits (bits 28..31 per 3DS HID spec) */
    uint32_t btns = in->buttons;
    if (in->cpad_x >=  41) btns |= (1u << 28); /* CPad Right */
    if (in->cpad_x <= -41) btns |= (1u << 29); /* CPad Left */
    if (in->cpad_y >=  41) btns |= (1u << 30); /* CPad Up */
    if (in->cpad_y <= -41) btns |= (1u << 31); /* CPad Down */

    uint32_t pressed  =  btns & ~g_v3ds.prev_buttons;
    uint32_t released = ~btns &  g_v3ds.prev_buttons;
    g_v3ds.prev_buttons = btns;

    uint32_t pad_idx = (*(uint32_t *)(m + 0x10) + 1u) & 7u;
    uint64_t tick = v3ds_now_ticks_268mhz();
    uint32_t cpad_xy = (uint32_t)((uint16_t)in->cpad_x) | ((uint32_t)((uint16_t)in->cpad_y) << 16);

    /* Write entry payload BEFORE advancing ring index (acquire/release safe for Core 1 reader) */
    uint32_t *entry = (uint32_t *)(m + 0x28 + pad_idx * 16u);
    entry[0] = btns;
    entry[1] = pressed;
    entry[2] = released;
    entry[3] = cpad_xy;
    *(uint32_t *)(m + 0x1C) = btns;
    *(uint32_t *)(m + 0x20) = cpad_xy;
    if (pad_idx == 0u) {
        memcpy(m + 0x08, m + 0x00, 8u);
        memcpy(m + 0x00, &tick, 8u);
    } else if (*(uint64_t *)(m + 0x00) == 0ULL) {
        memcpy(m + 0x00, &tick, 8u);
    }
    __atomic_store_n((uint32_t *)(m + 0x10), pad_idx, __ATOMIC_RELEASE);

    uint32_t tch_idx = (*(uint32_t *)(m + 0xB8) + 1u) & 7u;
    uint32_t *tentry = (uint32_t *)(m + 0xC8 + tch_idx * 8u);
    uint32_t txy = (uint32_t)in->touch_x | ((uint32_t)in->touch_y << 16);
    uint32_t tdn = in->touch_down ? 1u : 0u;
    tentry[0] = txy;
    tentry[1] = tdn;
    *(uint32_t *)(m + 0xC0) = txy;
    *(uint32_t *)(m + 0xC4) = tdn;
    if (tch_idx == 0u) {
        memcpy(m + 0xB0, m + 0xA8, 8u);
        memcpy(m + 0xA8, &tick, 8u);
    } else if (*(uint64_t *)(m + 0xA8) == 0ULL) {
        memcpy(m + 0xA8, &tick, 8u);
    }
    __atomic_store_n((uint32_t *)(m + 0xB8), tch_idx, __ATOMIC_RELEASE);

    /* Wake any guest threads waiting on HID Pad / Touch events */
    if (g_v3ds.h_hid_events[0]) v3ds_event_signal(g_v3ds.h_hid_events[0]);
    if (g_v3ds.h_hid_events[1]) v3ds_event_signal(g_v3ds.h_hid_events[1]);
}

void v3ds_signal_vblank(void) {
    /* Enqueue PDC0 (Top VBlank = 2) and PDC1 (Bottom VBlank = 3) into GSP interrupt relay queue */
    if (g_v3ds.h_gsp_irq_event) {
        v3ds_gsp_push_irq(2u); /* PDC0 */
        v3ds_gsp_push_irq(3u); /* PDC1 */
    }
    v3ds_dsp_tick_frame();
}

void v3ds_run_main_entry(uint32_t entry_va) {
    V3dsCpu cpu;
    memset(&cpu, 0, sizeof(cpu));
    cpu.r[13]   = V3DS_VA_STACK_TOP - 0x100u;
    cpu.r[14]   = 0xDEADC0DEu;
    cpu.r[15]   = entry_va;
    cpu.tid     = 1u;
    cpu.tls_va  = V3DS_VA_TLS_BASE;
    cpu.running = true;
    v3ds_call_indirect(&cpu, entry_va);
}

void v3ds_get_stats(V3dsStats *out) {
    if (out) *out = g_v3ds.stats;
}
