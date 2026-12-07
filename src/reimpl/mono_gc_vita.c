/*
 * mono_gc_vita.c — Mono 2.6.5 JIT RWX Arena + Cache Flush + Boehm GC Cooperative STW
 *
 * Uses a single contiguous kubridge RWX MemBlock with a 4 KB-granularity bitmap
 * allocator (top-down large / bottom-up small) and cooperative GC blocking safepoints.
 */
#include "reimpl/mono_gc_vita.h"
#include "reimpl/bionic_io.h"
#include "reimpl/bionic_pthread.h"
#include "reimpl/logger.h"
#include "loader/so_util.h"

#include <errno.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <kubridge.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>

#define PAGE_4K          4096u
#define ARENA_MAX_UNITS  28672u  /* 28672 * 4 KB = 112 MB */
#define ARENA_BMP_WORDS  (ARENA_MAX_UNITS / 64u)
#define ALIGN_UP_SZ(x,a) (((size_t)(x) + ((size_t)(a) - 1u)) & ~((size_t)(a) - 1u))

static SceKernelLwMutexWork g_arena_mtx;
static int                  g_arena_mtx_ready = 0;

static SceUID    g_arena_uid   = -1;
static void     *g_arena_raw   = NULL;
static uintptr_t g_arena_base  = 0;
static uint32_t  g_arena_units = 0;
static uint64_t  g_arena_bmp[ARENA_BMP_WORDS];
static uint32_t  g_arena_used  = 0;
static uint32_t  g_arena_peak  = 0;

/* Fallback blocks if arena fills up */
#define MAX_FB_BLOCKS 32
typedef struct {
    int       used;
    SceUID    uid;
    uintptr_t base;
    size_t    size;
} FbBlock;
static FbBlock g_fb[MAX_FB_BLOCKS];

/* Libmono symbols & Boehm GC internal addresses */
typedef void  (*mono_parse_opts_fn)(const char *);
typedef void *(*mono_jit_init_ver_fn)(const char *, const char *);
typedef void *(*gc_lookup_thread_fn)(pthread_t);

static mono_parse_opts_fn   g_orig_parse_opts  = NULL;
static mono_jit_init_ver_fn g_orig_jit_init    = NULL;
static gc_lookup_thread_fn  g_gc_lookup_thread = NULL;
static void                *g_gc_ack_sem       = NULL;
static uint32_t            *g_gc_stop_count    = NULL;

/* Cooperative thread registry for Boehm GC Stop-The-World (P050) */
#define MAX_GC_THREADS 64
typedef struct {
    volatile int active;
    int          tid;
    pthread_t    pt;
    volatile int blocked;
    volatile int suspend_req;
    volatile int parked;
    volatile uintptr_t init_sp;
    volatile uintptr_t saved_sp;
} GcThreadSlot;

static GcThreadSlot g_gc_threads[MAX_GC_THREADS];
static volatile int g_gc_world_stopped = 0;
static __thread GcThreadSlot *t_gc_slot = NULL;

static void arena_lock(void) {
    if (g_arena_mtx_ready) sceKernelLockLwMutex(&g_arena_mtx, 1, NULL);
}
static void arena_unlock(void) {
    if (g_arena_mtx_ready) sceKernelUnlockLwMutex(&g_arena_mtx, 1);
}

static inline int bmp_test(uint32_t u) {
    return (int)((g_arena_bmp[u >> 6] >> (u & 63u)) & 1ULL);
}
static inline void bmp_set(uint32_t u) {
    g_arena_bmp[u >> 6] |= (1ULL << (u & 63u));
}
static inline void bmp_clear(uint32_t u) {
    g_arena_bmp[u >> 6] &= ~(1ULL << (u & 63u));
}

void mono_gc_vita_init(void) {
    if (!g_arena_mtx_ready) {
        sceKernelCreateLwMutex(&g_arena_mtx, "bs_rwx_arena", SCE_KERNEL_MUTEX_ATTR_RECURSIVE, 0, NULL);
        g_arena_mtx_ready = 1;
    }
    if (g_arena_base) return;

    memset(g_arena_bmp, 0, sizeof(g_arena_bmp));
    memset(g_fb, 0, sizeof(g_fb));
    memset(g_gc_threads, 0, sizeof(g_gc_threads));

    static const size_t kTiers[] = {
        64u * 1024u * 1024u,
        56u * 1024u * 1024u,
        48u * 1024u * 1024u,
        40u * 1024u * 1024u,
    };
    for (size_t i = 0; i < sizeof(kTiers) / sizeof(kTiers[0]); i++) {
        size_t sz = ALIGN_UP_SZ(kTiers[i] + 65536u, 0x100000u);
        SceUID uid = sceKernelAllocMemBlock("bs_mono_rwx", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, (SceSize)sz, NULL);
        if (uid >= 0) {
            void *raw = NULL;
            if (sceKernelGetMemBlockBase(uid, &raw) >= 0 && raw) {
                int prc = kuKernelMemProtect(raw, sz,
                    KU_KERNEL_PROT_READ | KU_KERNEL_PROT_WRITE | KU_KERNEL_PROT_EXEC);
                if (prc < 0) {
                    LOGW("[MONO-VM] kuKernelMemProtect RWX returned 0x%08x", (unsigned)prc);
                }
                g_arena_uid   = uid;
                g_arena_raw   = raw;
                g_arena_base  = ALIGN_UP_SZ((uintptr_t)raw, 65536u);
                g_arena_units = (uint32_t)(kTiers[i] / PAGE_4K);
                LOGI("[MONO-VM] Single-Arena RWX ready: %u MB (%u x 4KB pages) @ 0x%08x",
                     (unsigned)(kTiers[i] / (1024u * 1024u)), g_arena_units, (unsigned)g_arena_base);
                return;
            }
            sceKernelFreeMemBlock(uid);
        }
    }
    LOGE("[MONO-VM] Failed to allocate RWX arena!");
}

void mono_gc_vita_bind_libmono(const so_module *mod_mono) {
    if (!mod_mono || !mod_mono->load_addr) return;
    g_orig_parse_opts  = (mono_parse_opts_fn)so_symbol(mod_mono, "mono_jit_parse_options");
    g_orig_jit_init    = (mono_jit_init_ver_fn)so_symbol(mod_mono, "mono_jit_init_version");
    g_gc_lookup_thread = (gc_lookup_thread_fn)so_symbol(mod_mono, "GC_lookup_thread");

    /* Verified in libmono.so (SHA256 4f4dfc34...):
     * GOT VA = load_addr + 0x003a6678
     * GC_suspend_ack_sem = *(void **)(load_addr + 0x003a6da0) == load_addr + 0x003caf80
     * GC_stop_count      = *(uint32_t **)(load_addr + 0x003a6678 + 0x598) */
    uintptr_t sem_slot = mod_mono->load_addr + 0x003a6da0u;
    g_gc_ack_sem = *(void **)sem_slot;
    uintptr_t sc_slot = mod_mono->load_addr + 0x003a6678u + 0x598u;
    g_gc_stop_count = *(uint32_t **)sc_slot;

    LOGI("[MONO-GC] Bound libmono: jit_init=%p parse_opts=%p lookup=%p ack_sem=%p stop_count=%p",
         (void *)g_orig_jit_init, (void *)g_orig_parse_opts, (void *)g_gc_lookup_thread,
         g_gc_ack_sem, (void *)g_gc_stop_count);
}

void bs_mono_flush_icache(void *code, int size) {
    if (code && size > 0) {
        kuKernelFlushCaches(code, (size_t)size);
    }
}

void *bs_mono_jit_init_version(const char *file, const char *runtime_version) {
    LOGI("[MONO] mono_jit_init_version(file=%s, ver=%s) (MONO_DEBUG=explicit-null-checks)",
         file ? file : "NULL", runtime_version ? runtime_version : "NULL");
    if (!g_orig_jit_init) {
        LOGE("[MONO] Original mono_jit_init_version not bound!");
        return NULL;
    }
    void *dom = g_orig_jit_init(file, runtime_version);
    LOGI("[MONO] mono_jit_init_version -> domain=%p", dom);
    return dom;
}

static int find_run_bottomup(uint32_t need, uint32_t align_u) {
    uint32_t p = 0;
    while (p + need <= g_arena_units) {
        uint32_t k = 0;
        for (; k < need; k++) {
            if (bmp_test(p + k)) break;
        }
        if (k == need) return (int)p;
        p = ((p + k + 1u) + align_u - 1u) & ~(align_u - 1u);
    }
    return -1;
}

static int find_run_topdown(uint32_t need, uint32_t align_u) {
    if (need > g_arena_units) return -1;
    int32_t p = (int32_t)((g_arena_units - need) & ~(align_u - 1u));
    while (p >= 0) {
        int32_t bad = -1;
        for (int32_t k = (int32_t)need - 1; k >= 0; k--) {
            if (bmp_test((uint32_t)(p + k))) { bad = k; break; }
        }
        if (bad < 0) return (int)p;
        int32_t next_end = p + bad;
        if (next_end < (int32_t)need) break;
        p = (int32_t)(((uint32_t)(next_end - (int32_t)need)) & ~(align_u - 1u));
    }
    return -1;
}

void *bs_rwx_mmap(void *addr, size_t length, int prot, int flags, int fd, long offset) {
    if (length == 0) return (void *)-1;
    /* Boehm GC GC_unmap (PROT_NONE) & GC_remap (PROT_RW) use MAP_FIXED (0x10) on existing arena pages */
    if ((flags & 0x10) && addr != NULL && fd < 0) {
        if (prot != 0) sceClibMemset(addr, 0, length);
        return addr;
    }
    size_t aligned = ALIGN_UP_SZ(length, PAGE_4K);
    uint32_t need = (uint32_t)(aligned / PAGE_4K);
    /* Align >= 64 KB requests to 64 KB boundary for Boehm GC HBLKSIZE efficiency */
    uint32_t align_u = (aligned >= 65536u) ? 16u : 1u;

    arena_lock();
    if (!g_arena_base) mono_gc_vita_init();

    void *res = (void *)-1;
    if (g_arena_base && need <= g_arena_units) {
        int start = (aligned >= 4u * 1024u * 1024u)
                        ? find_run_topdown(need, align_u)
                        : find_run_bottomup(need, align_u);
        if (start >= 0) {
            for (uint32_t i = 0; i < need; i++) bmp_set((uint32_t)start + i);
            g_arena_used += need;
            if (g_arena_used > g_arena_peak) g_arena_peak = g_arena_used;
            res = (void *)(g_arena_base + (uintptr_t)start * PAGE_4K);
        }
    }

    if (res == (void *)-1) {
        /* Fallback memblock */
        size_t fb_sz = ALIGN_UP_SZ(aligned, 65536u);
        SceUID uid = sceKernelAllocMemBlock("bs_mmap_fb", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, (SceSize)fb_sz, NULL);
        if (uid >= 0) {
            void *p = NULL;
            if (sceKernelGetMemBlockBase(uid, &p) >= 0 && p) {
                kuKernelMemProtect(p, fb_sz, KU_KERNEL_PROT_READ | KU_KERNEL_PROT_WRITE | KU_KERNEL_PROT_EXEC);
                for (int i = 0; i < MAX_FB_BLOCKS; i++) {
                    if (!g_fb[i].used) {
                        g_fb[i].used = 1;
                        g_fb[i].uid  = uid;
                        g_fb[i].base = (uintptr_t)p;
                        g_fb[i].size = fb_sz;
                        break;
                    }
                }
                res = p;
            } else {
                sceKernelFreeMemBlock(uid);
            }
        }
    }
    arena_unlock();

    if (res == (void *)-1) {
        LOGE("[MONO-VM] mmap(%u B) FAILED (used=%u MB / %u MB)",
             (unsigned)length, (unsigned)((g_arena_used * 4u) / 1024u),
             (unsigned)((g_arena_units * 4u) / 1024u));
        errno = ENOMEM;
        return (void *)-1;
    }

    sceClibMemset(res, 0, aligned);

    if (fd >= 0) {
        off_t saved = bionic_lseek(fd, 0, SEEK_CUR);
        if (bionic_lseek(fd, (off_t)offset, SEEK_SET) >= 0) {
            size_t got = 0;
            while (got < length) {
                ssize_t r = bionic_read(fd, (uint8_t *)res + got, length - got);
                if (r <= 0) break;
                got += (size_t)r;
            }
        }
        if (saved >= 0) bionic_lseek(fd, saved, SEEK_SET);
    }

    return res;
}

int bs_rwx_munmap(void *addr, size_t length) {
    if (!addr || length == 0) return 0;
    uintptr_t p = (uintptr_t)addr;
    size_t aligned = ALIGN_UP_SZ(length, PAGE_4K);
    uint32_t units = (uint32_t)(aligned / PAGE_4K);

    arena_lock();
    if (g_arena_base && p >= g_arena_base && p < g_arena_base + (uintptr_t)g_arena_units * PAGE_4K) {
        uint32_t start = (uint32_t)((p - g_arena_base) / PAGE_4K);
        uint32_t end = start + units;
        if (end > g_arena_units) end = g_arena_units;
        for (uint32_t i = start; i < end; i++) {
            if (bmp_test(i)) {
                bmp_clear(i);
                if (g_arena_used > 0) g_arena_used--;
            }
        }
        arena_unlock();
        return 0;
    }
    for (int i = 0; i < MAX_FB_BLOCKS; i++) {
        if (g_fb[i].used && p >= g_fb[i].base && p < g_fb[i].base + g_fb[i].size) {
            sceKernelFreeMemBlock(g_fb[i].uid);
            g_fb[i].used = 0;
            arena_unlock();
            return 0;
        }
    }
    arena_unlock();
    return 0;
}

int bs_rwx_mprotect(void *addr, size_t len, int prot) {
    /* Arena is permanently RWX; flush I/D cache whenever PROT_EXEC (4) is requested */
    if (addr && len > 0 && (prot & 4)) {
        kuKernelFlushCaches(addr, len);
    }
    return 0;
}

void *bs_rwx_mremap(void *old_addr, size_t old_size, size_t new_size, int flags, ...) {
    (void)flags;
    void *n = bs_rwx_mmap(NULL, new_size, 7, 0x22, -1, 0);
    if (n == (void *)-1) return n;
    if (old_addr && old_size > 0) {
        size_t copy = old_size < new_size ? old_size : new_size;
        sceClibMemcpy(n, old_addr, copy);
        bs_rwx_munmap(old_addr, old_size);
    }
    return n;
}

int bs_rwx_madvise(void *addr, size_t length, int advice) {
    (void)addr; (void)length; (void)advice;
    return 0;
}

void mono_gc_vita_get_stats(uint32_t *total_mb, uint32_t *used_mb, uint32_t *peak_mb) {
    if (total_mb) *total_mb = (g_arena_units * 4u) / 1024u;
    if (used_mb)  *used_mb  = (g_arena_used * 4u) / 1024u;
    if (peak_mb)  *peak_mb  = (g_arena_peak * 4u) / 1024u;
}

/* --------------------------------------------------------------------------
 * Cooperative Boehm GC Stop-The-World (P050)
 * -------------------------------------------------------------------------- */
void bs_gc_register_thread(int tid, pthread_t pt) {
    volatile uint32_t local_sp = 0;
    uintptr_t sp_now = (uintptr_t)&local_sp;
    arena_lock();
    for (int i = 0; i < MAX_GC_THREADS; i++) {
        if (!g_gc_threads[i].active) {
            g_gc_threads[i].tid         = tid;
            g_gc_threads[i].pt          = pt;
            g_gc_threads[i].blocked     = 0;
            g_gc_threads[i].suspend_req = 0;
            g_gc_threads[i].parked      = 0;
            g_gc_threads[i].init_sp     = sp_now;
            g_gc_threads[i].saved_sp    = sp_now;
            __atomic_store_n(&g_gc_threads[i].active, 1, __ATOMIC_RELEASE);
            t_gc_slot = &g_gc_threads[i];
            break;
        }
    }
    arena_unlock();
}

void bs_gc_unregister_thread(int tid) {
    arena_lock();
    for (int i = 0; i < MAX_GC_THREADS; i++) {
        if (g_gc_threads[i].active && g_gc_threads[i].tid == tid) {
            __atomic_store_n(&g_gc_threads[i].active, 0, __ATOMIC_RELEASE);
            if (t_gc_slot == &g_gc_threads[i]) t_gc_slot = NULL;
            break;
        }
    }
    arena_unlock();
}

static GcThreadSlot *ensure_slot(void) {
    if (t_gc_slot && t_gc_slot->active) return t_gc_slot;
    int tid = (int)sceKernelGetThreadId();
    for (int i = 0; i < MAX_GC_THREADS; i++) {
        if (g_gc_threads[i].active && g_gc_threads[i].tid == tid) {
            t_gc_slot = &g_gc_threads[i];
            return t_gc_slot;
        }
    }
    bs_gc_register_thread(tid, pthread_self());
    return t_gc_slot;
}

void *bs_gc_enter_blocking(uintptr_t sp_approx) {
    GcThreadSlot *s = ensure_slot();
    if (!s) return NULL;
    s->saved_sp = sp_approx;
    __atomic_store_n(&s->blocked, 1, __ATOMIC_RELEASE);
    return (void *)s;
}

void bs_gc_leave_blocking(void *token) {
    GcThreadSlot *s = (GcThreadSlot *)token;
    if (!s) return;
    __atomic_store_n(&s->blocked, 0, __ATOMIC_RELEASE);
    /* If GC suspended us while blocked, hold here until SIGXCPU releases world */
    while (__atomic_load_n(&s->suspend_req, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&g_gc_world_stopped, __ATOMIC_ACQUIRE)) {
        sceKernelDelayThread(200);
    }
}

void bs_gc_poll_safepoint(void) {
    GcThreadSlot *s = t_gc_slot;
    if (!s) return;
    if (__builtin_expect(__atomic_load_n(&s->suspend_req, __ATOMIC_ACQUIRE) != 0, 0)) {
        volatile uint32_t sp_local = 0;
        s->saved_sp = (uintptr_t)&sp_local;
        __atomic_store_n(&s->parked, 1, __ATOMIC_RELEASE);
        while (__atomic_load_n(&s->suspend_req, __ATOMIC_ACQUIRE) != 0) {
            sceKernelDelayThread(200);
        }
        __atomic_store_n(&s->parked, 0, __ATOMIC_RELEASE);
    }
}

int bs_gc_is_ack_sem(const void *sem) {
    return (g_gc_ack_sem && sem == g_gc_ack_sem);
}

static GcThreadSlot *find_slot_by_tid(int tid) {
    for (int i = 0; i < MAX_GC_THREADS; i++) {
        if (g_gc_threads[i].active && g_gc_threads[i].tid == tid) return &g_gc_threads[i];
    }
    return NULL;
}

int bs_gc_handle_tkill(int tid, int sig) {
    /* SIGPWR = 30 (Boehm GC suspend), SIGXCPU = 24 (Boehm GC resume) */
    static uint32_t tkill_logs = 0;
    if (tkill_logs < 4u) {
        tkill_logs++;
        LOGI("[GC] tkill(tid=0x%x, sig=%d)", (unsigned)tid, sig);
    }
    GcThreadSlot *s = find_slot_by_tid(tid);
    if (!s) {
        LOGW("[GC] tkill: unknown tid=0x%x sig=%d -> ESRCH", (unsigned)tid, sig);
        errno = ESRCH;
        return -1;
    }
    if (sig == 30) {
        __atomic_store_n(&g_gc_world_stopped, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&s->suspend_req, 1, __ATOMIC_RELEASE);

        /* Wait briefly if the target thread is not already blocked or parked */
        for (int tries = 0; tries < 100; tries++) {
            if (__atomic_load_n(&s->blocked, __ATOMIC_ACQUIRE) ||
                __atomic_load_n(&s->parked, __ATOMIC_ACQUIRE)) {
                break;
            }
            sceKernelDelayThread(500);
        }

        /* Populate GC_thread->stop_info fields just like GC_suspend_handler_inner:
         *   +16 = last_stop_count, +20 = stack_ptr */
        if (g_gc_lookup_thread) {
            uint8_t *gt = (uint8_t *)g_gc_lookup_thread(s->pt);
            if (gt) {
                int is_stopped = (__atomic_load_n(&s->blocked, __ATOMIC_ACQUIRE) ||
                                  __atomic_load_n(&s->parked, __ATOMIC_ACQUIRE));
                uintptr_t sp = s->saved_sp ? s->saved_sp : s->init_sp;
                SceKernelThreadInfo ti;
                memset(&ti, 0, sizeof(ti));
                ti.size = sizeof(ti);
                if (sceKernelGetThreadInfo((SceUID)tid, &ti) >= 0 && ti.stack && ti.stackSize > 1024u) {
                    uintptr_t lo = (uintptr_t)ti.stack + 256u;
                    uintptr_t hi = (uintptr_t)ti.stack + (uintptr_t)ti.stackSize;
                    if (!sp || sp < lo || sp > hi) {
                        sp = lo;
                    } else {
                        /* Scan conservatively below saved_sp so actively executing threads
                         * never have live C# objects/StreamWriters finalized mid-frame! */
                        uintptr_t margin = is_stopped ? (16u * 1024u) : (256u * 1024u);
                        sp = (sp > lo + margin) ? (sp - margin) : lo;
                    }
                } else if (!sp) {
                    volatile uint32_t fb_sp = 0;
                    sp = (uintptr_t)&fb_sp;
                }
                *(uintptr_t *)(gt + 20) = sp;
                if (g_gc_stop_count) {
                    *(uint32_t *)(gt + 16) = *g_gc_stop_count;
                }
                *(uint32_t *)(gt + 12) = 0;
            }
        }
        if (g_gc_ack_sem) {
            bionic_sem_post((bionic_sem_t *)g_gc_ack_sem);
        }
        return 0;
    }
    if (sig == 24) {
        if (g_gc_lookup_thread) {
            uint8_t *gt = (uint8_t *)g_gc_lookup_thread(s->pt);
            if (gt) *(uint32_t *)(gt + 12) = 24u;
        }
        __atomic_store_n(&s->suspend_req, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&g_gc_world_stopped, 0, __ATOMIC_RELEASE);
        if (g_gc_ack_sem) {
            bionic_sem_post((bionic_sem_t *)g_gc_ack_sem);
        }
        return 0;
    }
    return 0;
}

int bs_gc_handle_pthread_kill(pthread_t pt, int sig) {
    if (sig == 0) return 0;
    for (int i = 0; i < MAX_GC_THREADS; i++) {
        if (g_gc_threads[i].active && pthread_equal(g_gc_threads[i].pt, pt)) {
            if (sig == 30 || sig == 24) {
                return bs_gc_handle_tkill(g_gc_threads[i].tid, sig);
            }
            return 0;
        }
    }
    return 0;
}
