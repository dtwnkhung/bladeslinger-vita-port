#ifndef BLADESLINGER_MONO_GC_VITA_H
#define BLADESLINGER_MONO_GC_VITA_H

#include <stddef.h>
#include <stdint.h>
#include <pthread.h>

#ifdef __cplusplus
extern "C" {
#endif

struct so_module;

/* Initialize the contiguous RWX mmap arena for Mono 2.6.5 JIT + Boehm GC */
void  mono_gc_vita_init(void);
void  mono_gc_vita_bind_libmono(const struct so_module *mod_mono);

/* Hook target for P048: libmono.so+0x117980 mono_arch_flush_icache */
void  bs_mono_flush_icache(void *code, int size);

/* Hook target for P049: wraps libmono.so mono_jit_init_version to enable explicit-null-checks */
void *bs_mono_jit_init_version(const char *file, const char *runtime_version);

/* RWX mmap/munmap/mprotect/mremap/madvise backed by single contiguous kubridge RWX arena */
void *bs_rwx_mmap(void *addr, size_t length, int prot, int flags, int fd, long offset);
int   bs_rwx_munmap(void *addr, size_t length);
int   bs_rwx_mprotect(void *addr, size_t len, int prot);
void *bs_rwx_mremap(void *old_addr, size_t old_size, size_t new_size, int flags, ...);
int   bs_rwx_madvise(void *addr, size_t length, int advice);

/* Cooperative Boehm GC thread registry & safepoint/blocking hooks (P050) */
void  bs_gc_register_thread(int tid, pthread_t pt);
void  bs_gc_unregister_thread(int tid);
void *bs_gc_enter_blocking(uintptr_t sp_approx);
void  bs_gc_leave_blocking(void *token);
void  bs_gc_poll_safepoint(void);
int   bs_gc_is_ack_sem(const void *sem);
int   bs_gc_handle_tkill(int tid, int sig);
int   bs_gc_handle_pthread_kill(pthread_t pt, int sig);

/* Arena stats for [PERF] telemetry */
void  mono_gc_vita_get_stats(uint32_t *total_mb, uint32_t *used_mb, uint32_t *peak_mb);

#ifdef __cplusplus
}
#endif

#endif // BLADESLINGER_MONO_GC_VITA_H
