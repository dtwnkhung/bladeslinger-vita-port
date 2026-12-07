#include "reimpl/bionic_pthread.h"
#include "reimpl/bionic_sys.h"
#include "reimpl/mono_gc_vita.h"
#include "reimpl/logger.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <psp2/kernel/cpu.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#define BIONIC_MUTEX_INIT_RECURSIVE 0x4000u
#define BIONIC_MUTEX_TYPE_RECURSIVE 1
#define BIONIC_DETACHED_FLAG        0x00000001u

static SceKernelLwMutexWork g_init_mtx;
static volatile int g_init_mtx_ready = 0;

static void lock_init_mtx(void) {
    int expected = 0;
    if (__atomic_compare_exchange_n(&g_init_mtx_ready, &expected, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        sceKernelCreateLwMutex(&g_init_mtx, "bs_pthr_init", 0, 0, NULL);
        __atomic_store_n(&g_init_mtx_ready, 2, __ATOMIC_RELEASE);
    } else {
        while (__atomic_load_n(&g_init_mtx_ready, __ATOMIC_ACQUIRE) != 2) sceKernelDelayThread(100);
    }
    sceKernelLockLwMutex(&g_init_mtx, 1, NULL);
}

static void unlock_init_mtx(void) {
    sceKernelUnlockLwMutex(&g_init_mtx, 1);
}

static inline int is_heap_ptr(uint32_t v) {
    return (v >= 0x80000000u && (v & 3u) == 0);
}

static uint64_t abstime_diff_us(const struct timespec *abstime) {
    uint64_t tgt_us = (uint64_t)abstime->tv_sec * 1000000ULL + (uint64_t)abstime->tv_nsec / 1000ULL;
    uint64_t now_us;
    if (abstime->tv_sec < 1000000000L) {
        now_us = sceKernelGetProcessTimeWide();
    } else {
        /* MUST match bionic_gettimeofday() / bionic_clock_gettime(CLOCK_REALTIME) exactly! */
        now_us = bionic_get_unix_us();
    }
    return (tgt_us > now_us) ? (tgt_us - now_us) : 0ULL;
}

static SceKernelLwMutexWork *alloc_lw_mutex(int recursive) {
    SceKernelLwMutexWork *m = (SceKernelLwMutexWork *)calloc(1, sizeof(SceKernelLwMutexWork));
    if (!m) return NULL;
    unsigned int attr = recursive ? SCE_KERNEL_MUTEX_ATTR_RECURSIVE : 0;
    if (sceKernelCreateLwMutex(m, "bs_mtx", attr, 0, NULL) < 0) {
        free(m);
        return NULL;
    }
    return m;
}

static inline SceKernelLwMutexWork *ensure_mutex(bionic_mutex_t *m) {
    if (!m) return NULL;
    uint32_t v = __atomic_load_n(&m->value, __ATOMIC_ACQUIRE);
    if (is_heap_ptr(v)) return (SceKernelLwMutexWork *)(uintptr_t)v;
    lock_init_mtx();
    v = m->value;
    if (!is_heap_ptr(v)) {
        int rec = (v == BIONIC_MUTEX_INIT_RECURSIVE) ? 1 : 0;
        SceKernelLwMutexWork *real = alloc_lw_mutex(rec);
        __atomic_store_n(&m->value, (uint32_t)(uintptr_t)real, __ATOMIC_RELEASE);
        v = m->value;
    }
    unlock_init_mtx();
    return (SceKernelLwMutexWork *)(uintptr_t)v;
}

typedef struct {
    SceKernelLwCondWork cond;
    SceKernelLwMutexWork *mtx;
    volatile int created;
} vita_cond_impl;

static vita_cond_impl *ensure_cond(bionic_cond_t *c, SceKernelLwMutexWork *mtx) {
    if (!c) return NULL;
    uint32_t v = __atomic_load_n(&c->value, __ATOMIC_ACQUIRE);
    vita_cond_impl *impl = is_heap_ptr(v) ? (vita_cond_impl *)(uintptr_t)v : NULL;
    if (!impl) {
        lock_init_mtx();
        v = c->value;
        if (!is_heap_ptr(v)) {
            impl = (vita_cond_impl *)calloc(1, sizeof(vita_cond_impl));
            __atomic_store_n(&c->value, (uint32_t)(uintptr_t)impl, __ATOMIC_RELEASE);
        } else {
            impl = (vita_cond_impl *)(uintptr_t)v;
        }
        unlock_init_mtx();
    }
    if (impl && mtx && (!__atomic_load_n(&impl->created, __ATOMIC_ACQUIRE) || impl->mtx != mtx)) {
        lock_init_mtx();
        if (!impl->created || impl->mtx != mtx) {
            if (impl->created) {
                sceKernelDeleteLwCond(&impl->cond);
                impl->created = 0;
            }
            if (sceKernelCreateLwCond(&impl->cond, "bs_cond", 0, mtx, NULL) >= 0) {
                impl->mtx = mtx;
                __atomic_store_n(&impl->created, 1, __ATOMIC_RELEASE);
            }
        }
        unlock_init_mtx();
    }
    return impl;
}

typedef struct {
    SceUID sema;
    volatile int count;
} vita_sem_impl;

static inline vita_sem_impl *ensure_sem(bionic_sem_t *s) {
    if (!s || !is_heap_ptr(s->value)) return NULL;
    return (vita_sem_impl *)(uintptr_t)s->value;
}

typedef struct {
    void *(*start)(void *);
    void *arg;
} bs_thread_arg;

static void *bs_pthread_entry(void *opaque) {
    bs_thread_arg data = *(bs_thread_arg *)opaque;
    free(opaque);
    SceUID tid = sceKernelGetThreadId();
    /* Keep worker/Mono threads off Core 0 (dedicated to main/GL) */
    sceKernelChangeThreadCpuAffinityMask(tid, SCE_KERNEL_CPU_MASK_USER_1 | SCE_KERNEL_CPU_MASK_USER_2);
    bs_gc_register_thread((int)tid, pthread_self());
    void *res = data.start(data.arg);
    bs_gc_unregister_thread((int)tid);
    return res;
}

int bionic_pthread_create(pthread_t *thread, const bionic_pthread_attr_t *attr, void *(*start)(void *), void *arg) {
    pthread_attr_t a;
    pthread_attr_init(&a);
    size_t stksz = (attr && attr->stack_size > 0) ? attr->stack_size : (512u * 1024u);
    if (stksz < 256u * 1024u) stksz = 256u * 1024u;
    if (stksz > 2u * 1024u * 1024u) stksz = 2u * 1024u * 1024u;
    pthread_attr_setstacksize(&a, stksz);
    if (attr && (attr->flags & BIONIC_DETACHED_FLAG)) {
        pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    }
    bs_thread_arg *wrap = (bs_thread_arg *)malloc(sizeof(*wrap));
    if (!wrap) { pthread_attr_destroy(&a); return ENOMEM; }
    wrap->start = start;
    wrap->arg   = arg;
    int rc = pthread_create(thread, &a, bs_pthread_entry, wrap);
    if (rc) free(wrap);
    pthread_attr_destroy(&a);
    return rc;
}

int bionic_pthread_join(pthread_t thread, void **retval) {
    volatile uint32_t sp_mark = 0;
    void *tok = bs_gc_enter_blocking((uintptr_t)&sp_mark);
    int rc = pthread_join(thread, retval);
    bs_gc_leave_blocking(tok);
    return rc;
}

int bionic_pthread_detach(pthread_t thread) { return pthread_detach(thread); }
int bionic_pthread_equal(pthread_t t1, pthread_t t2) { return pthread_equal(t1, t2); }
pthread_t bionic_pthread_self(void) { return pthread_self(); }

void bionic_pthread_exit(void *retval) {
    bs_gc_unregister_thread((int)sceKernelGetThreadId());
    pthread_exit(retval);
}

int bionic_pthread_once(bionic_once_t *once_control, void (*init_routine)(void)) {
    if (!once_control || !init_routine) return EINVAL;
    if (__atomic_load_n(once_control, __ATOMIC_ACQUIRE) == 2) return 0;
    int expected = 0;
    if (__atomic_compare_exchange_n(once_control, &expected, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        init_routine();
        __atomic_store_n(once_control, 2, __ATOMIC_RELEASE);
    } else {
        while (__atomic_load_n(once_control, __ATOMIC_ACQUIRE) != 2) sceKernelDelayThread(100);
    }
    return 0;
}

int bionic_pthread_kill(pthread_t thread, int sig) {
    return bs_gc_handle_pthread_kill(thread, sig);
}

int bionic_pthread_sigmask(int how, const void *set, void *oldset) {
    (void)how; (void)set;
    if (oldset) memset(oldset, 0, 4);
    return 0;
}

int bionic_pthread_attr_init(bionic_pthread_attr_t *attr) {
    if (!attr) return EINVAL;
    memset(attr, 0, sizeof(*attr));
    attr->stack_size = 512u * 1024u;
    return 0;
}
int bionic_pthread_attr_destroy(bionic_pthread_attr_t *attr) { (void)attr; return 0; }
int bionic_pthread_attr_setdetachstate(bionic_pthread_attr_t *attr, int state) {
    if (!attr) return EINVAL;
    if (state) attr->flags |= BIONIC_DETACHED_FLAG;
    else attr->flags &= ~BIONIC_DETACHED_FLAG;
    return 0;
}
int bionic_pthread_attr_getdetachstate(const bionic_pthread_attr_t *attr, int *state) {
    if (!attr || !state) return EINVAL;
    *state = (attr->flags & BIONIC_DETACHED_FLAG) ? 1 : 0;
    return 0;
}
int bionic_pthread_attr_setstacksize(bionic_pthread_attr_t *attr, size_t stacksize) {
    if (!attr) return EINVAL;
    attr->stack_size = stacksize;
    return 0;
}
int bionic_pthread_attr_getstacksize(const bionic_pthread_attr_t *attr, size_t *stacksize) {
    if (!attr || !stacksize) return EINVAL;
    *stacksize = attr->stack_size ? attr->stack_size : (512u * 1024u);
    return 0;
}
int bionic_pthread_attr_getstack(const bionic_pthread_attr_t *attr, void **stackaddr, size_t *stacksize) {
    if (!attr) return EINVAL;
    if (stackaddr) *stackaddr = attr->stack_base;
    if (stacksize) *stacksize = attr->stack_size;
    return 0;
}
int bionic_pthread_attr_setschedpolicy(bionic_pthread_attr_t *attr, int policy) {
    if (!attr) return EINVAL;
    attr->sched_policy = policy;
    return 0;
}
int bionic_pthread_attr_setschedparam(bionic_pthread_attr_t *attr, const void *param) {
    if (!attr || !param) return EINVAL;
    attr->sched_priority = *(const int *)param;
    return 0;
}

int bionic_pthread_getattr_np(pthread_t thread, bionic_pthread_attr_t *attr) {
    (void)thread;
    if (!attr) return EINVAL;
    memset(attr, 0, sizeof(*attr));
    SceKernelThreadInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    if (sceKernelGetThreadInfo(sceKernelGetThreadId(), &info) >= 0 && info.stack) {
        attr->stack_base = info.stack;
        attr->stack_size = info.stackSize;
    } else {
        volatile uint32_t probe = 0;
        attr->stack_size = 512u * 1024u;
        attr->stack_base = (void *)(((uintptr_t)&probe & ~0xFFFu) - (attr->stack_size - 0x2000u));
    }
    return 0;
}

int bionic_pthread_getschedparam(pthread_t thread, int *policy, void *param) {
    (void)thread;
    if (policy) *policy = 0;
    if (param) *(int *)param = 0;
    return 0;
}
int bionic_pthread_setschedparam(pthread_t thread, int policy, const void *param) {
    (void)thread; (void)policy; (void)param;
    return 0;
}

int bionic_pthread_mutexattr_init(bionic_mutexattr_t *attr) { if (attr) *attr = 0; return 0; }
int bionic_pthread_mutexattr_destroy(bionic_mutexattr_t *attr) { (void)attr; return 0; }
int bionic_pthread_mutexattr_settype(bionic_mutexattr_t *attr, int type) {
    if (!attr) return EINVAL;
    *attr = (uint32_t)type;
    return 0;
}
int bionic_pthread_mutex_init(bionic_mutex_t *mutex, const bionic_mutexattr_t *attr) {
    if (!mutex) return EINVAL;
    int rec = (attr && (*attr == BIONIC_MUTEX_TYPE_RECURSIVE)) ? 1 : 0;
    SceKernelLwMutexWork *m = alloc_lw_mutex(rec);
    if (!m) return ENOMEM;
    mutex->value = (uint32_t)(uintptr_t)m;
    return 0;
}
int bionic_pthread_mutex_destroy(bionic_mutex_t *mutex) {
    if (!mutex) return EINVAL;
    if (is_heap_ptr(mutex->value)) {
        SceKernelLwMutexWork *m = (SceKernelLwMutexWork *)(uintptr_t)mutex->value;
        sceKernelDeleteLwMutex(m);
        free(m);
    }
    mutex->value = 0;
    return 0;
}
int bionic_pthread_mutex_lock(bionic_mutex_t *mutex) {
    bs_gc_poll_safepoint();
    SceKernelLwMutexWork *m = ensure_mutex(mutex);
    if (!m) return EINVAL;
    if (sceKernelTryLockLwMutex(m, 1) == 0) return 0;
    volatile uint32_t sp_mark = 0;
    void *tok = bs_gc_enter_blocking((uintptr_t)&sp_mark);
    int rc = sceKernelLockLwMutex(m, 1, NULL);
    bs_gc_leave_blocking(tok);
    return (rc < 0) ? EINVAL : 0;
}
int bionic_pthread_mutex_trylock(bionic_mutex_t *mutex) {
    SceKernelLwMutexWork *m = ensure_mutex(mutex);
    if (!m) return EINVAL;
    return (sceKernelTryLockLwMutex(m, 1) == 0) ? 0 : EBUSY;
}
int bionic_pthread_mutex_unlock(bionic_mutex_t *mutex) {
    SceKernelLwMutexWork *m = ensure_mutex(mutex);
    if (!m) return EINVAL;
    return (sceKernelUnlockLwMutex(m, 1) < 0) ? EPERM : 0;
}

int bionic_pthread_cond_init(bionic_cond_t *cond, const bionic_condattr_t *attr) {
    (void)attr;
    if (!cond) return EINVAL;
    cond->value = 0;
    ensure_cond(cond, NULL);
    return 0;
}
int bionic_pthread_cond_destroy(bionic_cond_t *cond) {
    if (!cond) return EINVAL;
    if (is_heap_ptr(cond->value)) {
        vita_cond_impl *impl = (vita_cond_impl *)(uintptr_t)cond->value;
        if (impl->created) sceKernelDeleteLwCond(&impl->cond);
        free(impl);
    }
    cond->value = 0;
    return 0;
}
int bionic_pthread_cond_wait(bionic_cond_t *cond, bionic_mutex_t *mutex) {
    SceKernelLwMutexWork *m = ensure_mutex(mutex);
    vita_cond_impl *impl = ensure_cond(cond, m);
    if (!m || !impl || !impl->created) return EINVAL;
    volatile uint32_t sp_mark = 0;
    void *tok = bs_gc_enter_blocking((uintptr_t)&sp_mark);
    int rc = sceKernelWaitLwCond(&impl->cond, NULL);
    bs_gc_leave_blocking(tok);
    return (rc < 0) ? EINVAL : 0;
}
int bionic_pthread_cond_timedwait(bionic_cond_t *cond, bionic_mutex_t *mutex, const struct timespec *abstime) {
    SceKernelLwMutexWork *m = ensure_mutex(mutex);
    vita_cond_impl *impl = ensure_cond(cond, m);
    if (!m || !impl || !impl->created || !abstime) return EINVAL;
    uint64_t diff = abstime_diff_us(abstime);
    if (diff == 0) return 110; /* Bionic ETIMEDOUT */
    SceUInt timeout = (diff > 0x7FFFFFFFULL) ? 0x7FFFFFFFu : (SceUInt)diff;
    volatile uint32_t sp_mark = 0;
    void *tok = bs_gc_enter_blocking((uintptr_t)&sp_mark);
    int rc = sceKernelWaitLwCond(&impl->cond, &timeout);
    bs_gc_leave_blocking(tok);
    if ((uint32_t)rc == 0x80028005u) return 110;
    return (rc < 0) ? EINVAL : 0;
}
int bionic_pthread_cond_signal(bionic_cond_t *cond) {
    if (!cond || !is_heap_ptr(cond->value)) return 0;
    vita_cond_impl *impl = (vita_cond_impl *)(uintptr_t)cond->value;
    if (impl->created) sceKernelSignalLwCond(&impl->cond);
    return 0;
}
int bionic_pthread_cond_broadcast(bionic_cond_t *cond) {
    if (!cond || !is_heap_ptr(cond->value)) return 0;
    vita_cond_impl *impl = (vita_cond_impl *)(uintptr_t)cond->value;
    if (impl->created) sceKernelSignalLwCondAll(&impl->cond);
    return 0;
}

int bionic_pthread_key_create(pthread_key_t *key, void (*destructor)(void *)) { return pthread_key_create(key, destructor); }
int bionic_pthread_key_delete(pthread_key_t key) { return pthread_key_delete(key); }
void *bionic_pthread_getspecific(pthread_key_t key) { return pthread_getspecific(key); }
int bionic_pthread_setspecific(pthread_key_t key, const void *value) { return pthread_setspecific(key, value); }

static __thread bionic_cleanup_t *t_cleanup_top = NULL;
void bionic_pthread_cleanup_push(bionic_cleanup_t *c, void (*routine)(void *), void *arg) {
    if (!c) return;
    c->routine = routine;
    c->arg = arg;
    c->prev = t_cleanup_top;
    t_cleanup_top = c;
}
void bionic_pthread_cleanup_pop(bionic_cleanup_t *c, int execute) {
    if (!c) return;
    t_cleanup_top = c->prev;
    if (execute && c->routine) c->routine(c->arg);
}

int bionic_sem_init(bionic_sem_t *sem, int pshared, unsigned int value) {
    (void)pshared;
    if (!sem) { errno = EINVAL; return -1; }
    vita_sem_impl *s = (vita_sem_impl *)calloc(1, sizeof(vita_sem_impl));
    if (!s) { errno = ENOMEM; return -1; }
    s->sema = sceKernelCreateSema("bs_sem", 0, (int)value, 0x7FFFFFFF, NULL);
    if (s->sema < 0) { free(s); errno = ENOMEM; return -1; }
    s->count = (int)value;
    sem->value = (uint32_t)(uintptr_t)s;
    return 0;
}
int bionic_sem_destroy(bionic_sem_t *sem) {
    vita_sem_impl *s = ensure_sem(sem);
    if (s) {
        sceKernelDeleteSema(s->sema);
        free(s);
        sem->value = 0;
    }
    return 0;
}
int bionic_sem_wait(bionic_sem_t *sem) {
    vita_sem_impl *s = ensure_sem(sem);
    if (!s) { errno = EINVAL; return -1; }
    int is_ack = bs_gc_is_ack_sem(sem);
    if (!is_ack && sceKernelPollSema(s->sema, 1) >= 0) {
        __atomic_sub_fetch(&s->count, 1, __ATOMIC_RELAXED);
        return 0;
    }
    void *tok = NULL;
    if (!is_ack) {
        volatile uint32_t sp_mark = 0;
        tok = bs_gc_enter_blocking((uintptr_t)&sp_mark);
    }
    int rc = sceKernelWaitSema(s->sema, 1, NULL);
    if (!is_ack) bs_gc_leave_blocking(tok);
    if (rc < 0) { errno = EINVAL; return -1; }
    __atomic_sub_fetch(&s->count, 1, __ATOMIC_RELAXED);
    return 0;
}
int bionic_sem_trywait(bionic_sem_t *sem) {
    vita_sem_impl *s = ensure_sem(sem);
    if (!s) { errno = EINVAL; return -1; }
    if (sceKernelPollSema(s->sema, 1) < 0) { errno = EAGAIN; return -1; }
    __atomic_sub_fetch(&s->count, 1, __ATOMIC_RELAXED);
    return 0;
}
int bionic_sem_timedwait(bionic_sem_t *sem, const struct timespec *abstime) {
    vita_sem_impl *s = ensure_sem(sem);
    if (!s || !abstime) { errno = EINVAL; return -1; }
    if (sceKernelPollSema(s->sema, 1) >= 0) {
        __atomic_sub_fetch(&s->count, 1, __ATOMIC_RELAXED);
        return 0;
    }
    uint64_t diff = abstime_diff_us(abstime);
    if (diff == 0) { errno = ETIMEDOUT; return -1; }
    SceUInt timeout = (diff > 0x7FFFFFFFULL) ? 0x7FFFFFFFu : (SceUInt)diff;
    volatile uint32_t sp_mark = 0;
    void *tok = bs_gc_enter_blocking((uintptr_t)&sp_mark);
    int rc = sceKernelWaitSema(s->sema, 1, &timeout);
    bs_gc_leave_blocking(tok);
    if ((uint32_t)rc == 0x80028005u) { errno = ETIMEDOUT; return -1; }
    if (rc < 0) { errno = EINVAL; return -1; }
    __atomic_sub_fetch(&s->count, 1, __ATOMIC_RELAXED);
    return 0;
}
int bionic_sem_post(bionic_sem_t *sem) {
    vita_sem_impl *s = ensure_sem(sem);
    if (!s) { errno = EINVAL; return -1; }
    __atomic_add_fetch(&s->count, 1, __ATOMIC_RELAXED);
    int rc = sceKernelSignalSema(s->sema, 1);
    if (rc < 0) { errno = EINVAL; return -1; }
    return 0;
}
int bionic_sem_getvalue(bionic_sem_t *sem, int *sval) {
    vita_sem_impl *s = ensure_sem(sem);
    if (!s || !sval) { errno = EINVAL; return -1; }
    int v = __atomic_load_n(&s->count, __ATOMIC_RELAXED);
    *sval = (v < 0) ? 0 : v;
    return 0;
}

int bionic_sched_yield(void) {
    bs_gc_poll_safepoint();
    sceKernelDelayThread(100);
    return 0;
}
int bionic_sched_get_priority_min(int policy) { (void)policy; return 1; }
int bionic_sched_get_priority_max(int policy) { (void)policy; return 63; }
