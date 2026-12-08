#include "reimpl/bionic_sys.h"
#include "reimpl/dynlib.h"
#include "reimpl/mono_gc_vita.h"
#include "reimpl/logger.h"
#include "loader/so_util.h"

#include <ctype.h>
#include <errno.h>
#include <malloc.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/rtc.h>
#include <kubridge.h>
#include <vitaGL.h>

#define UNIX_EPOCH_US 62135596800000000ULL /* 719162 days * 86400 * 1e6 (0001-01-01 -> 1970-01-01) */

uintptr_t    bionic_stack_chk_guard = 0xDEADBEEFu;
unsigned int bionic_page_size       = 4096u;
uintptr_t    bionic_data_start      = 0;

#define BIONIC_ENV_MAX 64
#define BIONIC_ENV_BUF 256
static char g_env_storage[BIONIC_ENV_MAX][BIONIC_ENV_BUF] = {
    "HOME=/data/data/com.kerosenegames.bsep1free",
    "TMPDIR=/data/data/com.kerosenegames.bsep1free/files",
    "TMP=/data/data/com.kerosenegames.bsep1free/files",
    "MONO_DEBUG=explicit-null-checks",
};
static char *g_env_ptrs[BIONIC_ENV_MAX + 1] = {
    g_env_storage[0], g_env_storage[1], g_env_storage[2], g_env_storage[3], NULL
};
static int g_env_count = 4;
char **bionic_environ = g_env_ptrs;

static int env_find(const char *name, size_t nlen) {
    for (int i = 0; i < g_env_count; i++) {
        if (strncmp(g_env_storage[i], name, nlen) == 0 && g_env_storage[i][nlen] == '=') return i;
    }
    return -1;
}

char *bionic_getenv(const char *name) {
    if (!name || !name[0]) return NULL;
    size_t nlen = strlen(name);
    int idx = env_find(name, nlen);
    char *val = (idx >= 0) ? (g_env_storage[idx] + nlen + 1) : NULL;
    if (strcmp(name, "MONO_DEBUG") == 0) {
        LOGI("[ENV] getenv(\"%s\") -> \"%s\"", name, val ? val : "(null)");
    }
    return val;
}

int bionic_setenv(const char *name, const char *value, int overwrite) {
    if (!name || !name[0] || !value) { errno = EINVAL; return -1; }
    size_t nlen = strlen(name);
    int idx = env_find(name, nlen);
    if (idx >= 0) {
        if (overwrite) snprintf(g_env_storage[idx], BIONIC_ENV_BUF, "%s=%s", name, value);
        return 0;
    }
    if (g_env_count >= BIONIC_ENV_MAX) { errno = ENOMEM; return -1; }
    snprintf(g_env_storage[g_env_count], BIONIC_ENV_BUF, "%s=%s", name, value);
    g_env_ptrs[g_env_count] = g_env_storage[g_env_count];
    g_env_count++;
    g_env_ptrs[g_env_count] = NULL;
    return 0;
}

int bionic_unsetenv(const char *name) {
    if (!name || !name[0]) { errno = EINVAL; return -1; }
    size_t nlen = strlen(name);
    int idx = env_find(name, nlen);
    if (idx >= 0) {
        for (int i = idx; i < g_env_count - 1; i++) {
            memcpy(g_env_storage[i], g_env_storage[i + 1], BIONIC_ENV_BUF);
            g_env_ptrs[i] = g_env_storage[i];
        }
        g_env_count--;
        g_env_ptrs[g_env_count] = NULL;
    }
    return 0;
}

static const char *g_dlerror_msg = NULL;
#define DL_HANDLE_GLES  ((void *)0x1001)
#define DL_HANDLE_EGL   ((void *)0x1002)
#define DL_HANDLE_LIBC  ((void *)0x1003)

#define DL_NEG_CACHE_MAX 32
static char g_dl_neg_cache[DL_NEG_CACHE_MAX][256];
static int  g_dl_neg_count = 0;

void *bionic_dlopen(const char *filename, int flag) {
    (void)flag;
    g_dlerror_msg = NULL;
    if (!filename) return DL_HANDLE_LIBC;
    so_module *m = so_find_module(filename);
    if (m) return (void *)m;
    if (strstr(filename, "GLES")) return DL_HANDLE_GLES;
    if (strstr(filename, "EGL"))  return DL_HANDLE_EGL;
    if (strstr(filename, "libc") || strstr(filename, "libm") || strstr(filename, "libz")) return DL_HANDLE_LIBC;
    for (int i = 0; i < g_dl_neg_count; i++) {
        if (strcmp(g_dl_neg_cache[i], filename) == 0) {
            g_dlerror_msg = "library not found";
            return NULL;
        }
    }
    if (g_dl_neg_count < DL_NEG_CACHE_MAX) {
        snprintf(g_dl_neg_cache[g_dl_neg_count], sizeof(g_dl_neg_cache[0]), "%s", filename);
        g_dl_neg_count++;
    }
    LOGW("[DL] dlopen(\"%s\") -> NULL", filename);
    g_dlerror_msg = "library not found";
    return NULL;
}

void *bionic_dlsym(void *handle, const char *symbol) {
    if (!symbol) return NULL;
    g_dlerror_msg = NULL;
    if (handle && handle != DL_HANDLE_GLES && handle != DL_HANDLE_EGL && handle != DL_HANDLE_LIBC &&
        handle != (void *)-1) {
        uintptr_t p = so_symbol((const so_module *)handle, symbol);
        if (p) return (void *)p;
    }
    void *dyn = (void *)dynlib_lookup(symbol);
    if (dyn) return dyn;
    if (handle == DL_HANDLE_GLES || handle == DL_HANDLE_EGL || handle == (void *)-1) {
        void *glp = vglGetProcAddress(symbol);
        if (glp) return glp;
    }
    so_module *mu = so_find_module("libunity.so");
    if (mu) { uintptr_t p = so_symbol(mu, symbol); if (p) return (void *)p; }
    so_module *mm = so_find_module("libmono.so");
    if (mm) { uintptr_t p = so_symbol(mm, symbol); if (p) return (void *)p; }
    g_dlerror_msg = "symbol not found";
    return NULL;
}

int bionic_dlclose(void *handle) { (void)handle; return 0; }
const char *bionic_dlerror(void) { const char *m = g_dlerror_msg; g_dlerror_msg = NULL; return m; }

static const char *prio_str(int p) {
    switch (p) {
        case 2: return "AND-V"; case 3: return "AND-D"; case 4: return "AND-I";
        case 5: return "AND-W"; case 6: return "AND-E"; case 7: return "AND-F";
        default: return "AND";
    }
}

int bionic_android_log_vprint(int prio, const char *tag, const char *fmt, va_list ap) {
    char msg[1536];
    vsnprintf(msg, sizeof(msg), fmt ? fmt : "", ap);
    bs_log_printf(prio_str(prio), "[%s] %s", tag ? tag : "Unity", msg);
    return 0;
}
int bionic_android_log_print(int prio, const char *tag, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    int r = bionic_android_log_vprint(prio, tag, fmt, ap);
    va_end(ap);
    return r;
}
int bionic_android_log_write(int prio, const char *tag, const char *text) {
    bs_log_printf(prio_str(prio), "[%s] %s", tag ? tag : "Unity", text ? text : "");
    return 0;
}

uint64_t bionic_get_unix_us(void) {
    SceDateTime dt;
    SceRtcTick tick = {0};
    if (sceRtcGetCurrentClock(&dt, 0) >= 0 && sceRtcGetTick(&dt, &tick) >= 0) {
        if (tick.tick > UNIX_EPOCH_US) return tick.tick - UNIX_EPOCH_US;
    }
    return 1700000000000000ULL + sceKernelGetProcessTimeWide();
}

int bionic_clock_gettime(int clk_id, struct timespec *tp) {
    if (!tp) { errno = EFAULT; return -1; }
    uint64_t us = (clk_id == 0) ? bionic_get_unix_us() : sceKernelGetProcessTimeWide();
    tp->tv_sec  = (time_t)(us / 1000000ULL);
    tp->tv_nsec = (long)((us % 1000000ULL) * 1000ULL);
    return 0;
}
int bionic_clock_getres(int clk_id, struct timespec *res) {
    (void)clk_id;
    if (res) { res->tv_sec = 0; res->tv_nsec = 1000; }
    return 0;
}
int bionic_gettimeofday(struct timeval *tv, void *tz) {
    (void)tz;
    if (!tv) { errno = EFAULT; return -1; }
    uint64_t us = bionic_get_unix_us();
    tv->tv_sec  = (time_t)(us / 1000000ULL);
    tv->tv_usec = (suseconds_t)(us % 1000000ULL);
    return 0;
}
int bionic_nanosleep(const struct timespec *req, struct timespec *rem) {
    (void)rem;
    if (!req) return 0;
    uint64_t us = (uint64_t)req->tv_sec * 1000000ULL + (uint64_t)req->tv_nsec / 1000ULL;
    volatile uint32_t sp_mark = 0;
    void *tok = bs_gc_enter_blocking((uintptr_t)&sp_mark);
    if (us > 0) sceKernelDelayThread((SceUInt)(us > 0x7FFFFFFFULL ? 0x7FFFFFFFu : us));
    else sceKernelDelayThread(500);
    bs_gc_leave_blocking(tok);
    return 0;
}
int bionic_usleep(unsigned int usec) {
    volatile uint32_t sp_mark = 0;
    void *tok = bs_gc_enter_blocking((uintptr_t)&sp_mark);
    sceKernelDelayThread(usec);
    bs_gc_leave_blocking(tok);
    return 0;
}
unsigned int bionic_sleep(unsigned int seconds) {
    if (seconds > 0) bionic_usleep(seconds * 1000000u);
    return 0;
}

long bionic_sysconf(int name) {
    /* Android Bionic _SC_ constants */
    switch (name) {
        case 0x0027: return 4096;  /* _SC_PAGESIZE / _SC_PAGE_SIZE */
        case 0x0028: return 4096;
        case 0x0060: return 3;     /* _SC_NPROCESSORS_CONF */
        case 0x0061: return 3;     /* _SC_NPROCESSORS_ONLN */
        case 0x0002: return 100;   /* _SC_CLK_TCK */
        case 0x0004: return 1024;  /* _SC_OPEN_MAX */
        case 0x0062: return 131072;/* _SC_PHYS_PAGES (512MB) */
        case 0x0063: return 65536; /* _SC_AVPHYS_PAGES (256MB) */
        default:     return 4096;
    }
}
int bionic_getdtablesize(void) { return 1024; }
int bionic_getpid(void) { return 1000; }
int bionic_gettid(void) { return (int)sceKernelGetThreadId(); }
int bionic_getuid(void) { return 1000; }
int bionic_geteuid(void) { return 1000; }
int bionic_getresuid(unsigned int *r, unsigned int *e, unsigned int *s) {
    if (r) *r = 1000;
    if (e) *e = 1000;
    if (s) *s = 1000;
    return 0;
}
int bionic_setresuid(unsigned int r, unsigned int e, unsigned int s) { (void)r;(void)e;(void)s; return 0; }
int bionic_getpriority(int which, int who) { (void)which; (void)who; return 0; }
int bionic_setpriority(int which, int who, int prio) { (void)which; (void)who; (void)prio; return 0; }
int bionic_getrusage(int who, void *usage) { (void)who; if (usage) memset(usage, 0, 72); return 0; }

int bionic_uname(void *buf) {
    if (!buf) return -1;
    struct uts { char s[65], n[65], r[65], v[65], m[65], d[65]; };
    struct uts *u = (struct uts *)buf;
    memset(u, 0, sizeof(*u));
    strcpy(u->s, "Linux");
    strcpy(u->n, "psvita");
    strcpy(u->r, "3.4.0-vita");
    strcpy(u->v, "#1 SMP PREEMPT");
    strcpy(u->m, "armv7l");
    return 0;
}
int bionic_prctl(int option, ...) { (void)option; return 0; }

long bionic_syscall(long number, ...) {
    /* 0xf0002 = __ARM_NR_cacheflush, 224 = gettid, 316..318 = inotify */
    if (number == 0xf0002L) {
        va_list ap; va_start(ap, number);
        uintptr_t start = va_arg(ap, uintptr_t);
        uintptr_t end   = va_arg(ap, uintptr_t);
        va_end(ap);
        if (end > start) kuKernelFlushCaches((void *)start, (size_t)(end - start));
        return 0;
    }
    if (number == 224L) return (long)sceKernelGetThreadId();
    errno = ENOSYS;
    return -1;
}

int bionic_tkill(int tid, int sig) { return bs_gc_handle_tkill(tid, sig); }
int bionic_kill(int pid, int sig) { (void)pid; (void)sig; return 0; }
int bionic_raise(int sig) { LOGW("[SYS] raise(%d) ignored", sig); return 0; }
int bionic_sigaction(int sig, const void *act, void *oldact) {
    (void)sig; (void)act;
    if (oldact) memset(oldact, 0, 20);
    return 0;
}
void *bionic_bsd_signal(int sig, void *handler) { (void)sig; (void)handler; return NULL; }
int bionic_sigprocmask(int how, const void *set, void *oldset) { (void)how;(void)set; if (oldset) memset(oldset,0,4); return 0; }
int bionic_sigsuspend(const void *mask) { (void)mask; errno = EINTR; return -1; }
int bionic_setitimer(int which, const void *nv, void *ov) { (void)which;(void)nv; if (ov) memset(ov,0,16); return 0; }
int bionic_gethostname(char *name, size_t len) { if (name && len) snprintf(name, len, "psvita"); return 0; }
int bionic_isatty(int fd) { (void)fd; return 0; }

void *bionic_getpwuid(unsigned int uid) { (void)uid; return NULL; }
void *bionic_getpwnam(const char *name) { (void)name; return NULL; }
void *bionic_getgrgid(unsigned int gid) { (void)gid; return NULL; }
void *bionic_getgrnam(const char *name) { (void)name; return NULL; }

int bionic_fork(void) { errno = ENOSYS; return -1; }
int bionic_waitpid(int pid, int *status, int options) { (void)pid;(void)status;(void)options; errno = ECHILD; return -1; }
int bionic_execv(const char *p, char *const a[]) { (void)p;(void)a; errno = ENOSYS; return -1; }
int bionic_execve(const char *p, char *const a[], char *const e[]) { (void)p;(void)a;(void)e; errno = ENOSYS; return -1; }
int bionic_execl(const char *p, const char *a, ...) { (void)p;(void)a; errno = ENOSYS; return -1; }
int bionic_system(const char *cmd) { (void)cmd; return -1; }
void *bionic_popen(const char *cmd, const char *type) { (void)cmd;(void)type; errno = ENOSYS; return NULL; }
int bionic_pclose(void *fp) { (void)fp; return -1; }
int bionic_pipe(int fds[2]) { (void)fds; errno = ENOSYS; return -1; }
int bionic_dup2(int o, int n) { (void)o;(void)n; errno = ENOSYS; return -1; }
int bionic_epoll_create(int sz) { (void)sz; errno = ENOSYS; return -1; }
int bionic_epoll_ctl(int ep, int op, int fd, void *ev) { (void)ep;(void)op;(void)fd;(void)ev; errno = ENOSYS; return -1; }
int bionic_epoll_wait(int ep, void *ev, int mx, int to) { (void)ep;(void)ev;(void)mx;(void)to; errno = ENOSYS; return -1; }
int bionic_poll(void *fds, unsigned long nfds, int timeout) { (void)fds;(void)nfds; if (timeout > 0) bionic_usleep((unsigned)timeout * 1000u); return 0; }
int bionic_select(int nfds, void *rfds, void *wfds, void *efds, struct timeval *tv) {
    (void)nfds;(void)rfds;(void)wfds;(void)efds;
    if (tv) { uint64_t us = (uint64_t)tv->tv_sec * 1000000ULL + (uint64_t)tv->tv_usec; if (us > 0) bionic_usleep((unsigned)(us > 100000u ? 100000u : us)); }
    return 0;
}
int bionic_ioctl(int fd, unsigned long req, ...) { (void)fd;(void)req; errno = ENOTTY; return -1; }
long bionic_sendfile(int o, int i, long *off, size_t cnt) { (void)o;(void)i;(void)off;(void)cnt; errno = ENOSYS; return -1; }

/* Offline socket stubs */
int bionic_socket(int d, int t, int p) {
    LOGI("[NET] socket(%d,%d,%d) -> EAFNOSUPPORT", d, t, p);
    errno = EAFNOSUPPORT;
    return -1;
}
int bionic_connect(int s, const void *a, unsigned int l) {
    LOGI("[NET] connect(%d) -> ENETUNREACH", s);
    (void)a;(void)l; errno = ENETUNREACH; return -1;
}
int bionic_bind(int s, const void *a, unsigned int l) { (void)s;(void)a;(void)l; errno = EACCES; return -1; }
int bionic_listen(int s, int b) { (void)s;(void)b; errno = EOPNOTSUPP; return -1; }
int bionic_accept(int s, void *a, unsigned int *l) { (void)s;(void)a;(void)l; errno = EOPNOTSUPP; return -1; }
int bionic_shutdown(int s, int h) { (void)s;(void)h; return 0; }
int bionic_getsockname(int s, void *a, unsigned int *l) { (void)s;(void)a;(void)l; errno = ENOTSOCK; return -1; }
int bionic_getpeername(int s, void *a, unsigned int *l) { (void)s;(void)a;(void)l; errno = ENOTSOCK; return -1; }
int bionic_getsockopt(int s, int lv, int op, void *v, unsigned int *l) { (void)s;(void)lv;(void)op;(void)v;(void)l; errno = ENOTSOCK; return -1; }
int bionic_setsockopt(int s, int lv, int op, const void *v, unsigned int l) { (void)s;(void)lv;(void)op;(void)v;(void)l; return 0; }
long bionic_send(int s, const void *b, size_t l, int f) { (void)s;(void)b;(void)l;(void)f; errno = ENOTSOCK; return -1; }
long bionic_sendto(int s, const void *b, size_t l, int f, const void *a, unsigned int al) { (void)s;(void)b;(void)l;(void)f;(void)a;(void)al; errno = ENOTSOCK; return -1; }
long bionic_sendmsg(int s, const void *m, int f) { (void)s;(void)m;(void)f; errno = ENOTSOCK; return -1; }
long bionic_recv(int s, void *b, size_t l, int f) { (void)s;(void)b;(void)l;(void)f; errno = ENOTSOCK; return -1; }
long bionic_recvfrom(int s, void *b, size_t l, int f, void *a, unsigned int *al) { (void)s;(void)b;(void)l;(void)f;(void)a;(void)al; errno = ENOTSOCK; return -1; }
long bionic_recvmsg(int s, void *m, int f) { (void)s;(void)m;(void)f; errno = ENOTSOCK; return -1; }
void *bionic_gethostbyname(const char *n) { (void)n; return NULL; }
void *bionic_gethostbyaddr(const void *a, int l, int t) { (void)a;(void)l;(void)t; return NULL; }
int bionic_getaddrinfo(const char *n, const char *s, const void *h, void **r) { (void)n;(void)s;(void)h; if (r) *r = NULL; return -2; }
void bionic_freeaddrinfo(void *r) { (void)r; }
const char *bionic_gai_strerror(int e) { (void)e; return "offline"; }
uint32_t bionic_inet_addr(const char *cp) {
    if (!cp) return 0xFFFFFFFFu;
    unsigned a, b, c, d;
    if (sscanf(cp, "%u.%u.%u.%u", &a, &b, &c, &d) == 4 && a<256 && b<256 && c<256 && d<256)
        return (uint32_t)(a | (b<<8) | (c<<16) | (d<<24));
    return 0xFFFFFFFFu;
}
int bionic_inet_aton(const char *cp, void *inp) {
    uint32_t v = bionic_inet_addr(cp);
    if (v == 0xFFFFFFFFu && (!cp || strcmp(cp, "255.255.255.255") != 0)) return 0;
    if (inp) *(uint32_t *)inp = v;
    return 1;
}
char *bionic_inet_ntoa(uint32_t in_addr) {
    static char buf[32];
    snprintf(buf, sizeof(buf), "%u.%u.%u.%u", in_addr&255u, (in_addr>>8)&255u, (in_addr>>16)&255u, (in_addr>>24)&255u);
    return buf;
}
const char *bionic_inet_ntop(int af, const void *src, char *dst, unsigned int size) {
    if (af == 2 && src && dst && size >= 16) {
        const uint8_t *p = (const uint8_t *)src;
        snprintf(dst, size, "%u.%u.%u.%u", p[0], p[1], p[2], p[3]);
        return dst;
    }
    return NULL;
}
int bionic_inet_pton(int af, const char *src, void *dst) {
    if (af == 2 && src && dst) return bionic_inet_aton(src, dst);
    return 0;
}

/* Standard FIPS 180-4 SHA-1 */
static inline uint32_t rol32(uint32_t v, int bits) { return (v << bits) | (v >> (32 - bits)); }
static void sha1_transform(uint32_t state[5], const uint8_t *block) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)block[i*4]<<24)|((uint32_t)block[i*4+1]<<16)|((uint32_t)block[i*4+2]<<8)|block[i*4+3];
    for (int i = 16; i < 80; i++)
        w[i] = rol32(w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16], 1);
    uint32_t a=state[0], b=state[1], c=state[2], d=state[3], e=state[4];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20)      { f = (b & c) | ((~b) & d); k = 0x5A827999u; }
        else if (i < 40) { f = b ^ c ^ d;            k = 0x6ED9EBA1u; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
        else             { f = b ^ c ^ d;            k = 0xCA62C1D6u; }
        uint32_t t = rol32(a, 5) + f + e + k + w[i];
        e = d; d = c; c = rol32(b, 30); b = a; a = t;
    }
    state[0]+=a; state[1]+=b; state[2]+=c; state[3]+=d; state[4]+=e;
}
void bionic_SHA1Init(BS_SHA1_CTX *ctx) {
    ctx->state[0]=0x67452301u; ctx->state[1]=0xEFCDAB89u; ctx->state[2]=0x98BADCFEu;
    ctx->state[3]=0x10325476u; ctx->state[4]=0xC3D2E1F0u;
    ctx->count[0]=ctx->count[1]=0;
}
void bionic_SHA1Update(BS_SHA1_CTX *ctx, const uint8_t *data, uint32_t len) {
    uint32_t j = (ctx->count[0] >> 3) & 63u;
    if ((ctx->count[0] += len << 3) < (len << 3)) ctx->count[1]++;
    ctx->count[1] += (len >> 29);
    uint32_t i = 0;
    if (j + len > 63u) {
        i = 64u - j;
        memcpy(&ctx->buffer[j], data, i);
        sha1_transform(ctx->state, ctx->buffer);
        for (; i + 63u < len; i += 64u) sha1_transform(ctx->state, &data[i]);
        j = 0;
    }
    memcpy(&ctx->buffer[j], &data[i], len - i);
}
void bionic_SHA1Final(uint8_t digest[20], BS_SHA1_CTX *ctx) {
    uint8_t fc[8];
    for (int i = 0; i < 8; i++) fc[i] = (uint8_t)((ctx->count[(i >= 4 ? 0 : 1)] >> ((3 - (i & 3)) * 8)) & 255u);
    uint8_t c = 0x80;
    bionic_SHA1Update(ctx, &c, 1);
    c = 0;
    while ((ctx->count[0] & 504u) != 448u) bionic_SHA1Update(ctx, &c, 1);
    bionic_SHA1Update(ctx, fc, 8);
    for (int i = 0; i < 20; i++) digest[i] = (uint8_t)((ctx->state[i >> 2] >> ((3 - (i & 3)) * 8)) & 255u);
}

void bionic_exit(int status) { LOGI("[SYS] guest exit(%d)", status); bs_log_close(); sceKernelExitProcess(status); }
void bionic_abort(void) {
    LOGE("[SYS] guest abort() from caller=%p!", __builtin_return_address(0));
    bs_log_close();
    sceKernelExitProcess(1);
}
int  bionic_atexit(void (*fn)(void)) { (void)fn; return 0; }
int  bionic_aeabi_atexit(void *o, void (*d)(void *), void *s) { (void)o;(void)d;(void)s; return 0; }
void bionic_cxa_finalize(void *dso) { (void)dso; }
void bionic_cxa_pure_virtual(void) { LOGE("[SYS] __cxa_pure_virtual!"); bs_log_flush(); sceClibAbort(); }
int  bionic_cxa_guard_acquire(uint64_t *g) {
    uint8_t *b = (uint8_t *)g;
    if (__atomic_load_n(b, __ATOMIC_ACQUIRE) != 0) return 0;
    return 1;
}
void bionic_cxa_guard_release(uint64_t *g) {
    uint8_t *b = (uint8_t *)g;
    __atomic_store_n(b, 1, __ATOMIC_RELEASE);
}
void *bionic_gnu_Unwind_Find_exidx(void *pc, int *pcount) {
    so_module *m = so_find_module_by_addr((uintptr_t)pc);
    if (m && m->exidx_base && m->exidx_size) {
        if (pcount) *pcount = (int)(m->exidx_size / 8u);
        return (void *)m->exidx_base;
    }
    if (pcount) *pcount = 0;
    return NULL;
}
void bionic_stack_chk_fail(void) { LOGE("[SYS] __stack_chk_fail!"); bs_log_flush(); sceClibAbort(); }
void *bionic_memalign(size_t alignment, size_t size) { return memalign(alignment, size); }
__attribute__((pcs("aapcs"))) int bionic_fpclassifyf(float x) {
    /* Android Bionic (FreeBSD libm): INFINITE=0x01, NAN=0x02, NORMAL=0x04, SUBNORMAL=0x08, ZERO=0x10 */
    uint32_t u = 0;
    memcpy(&u, &x, sizeof(u));
    uint32_t exp  = (u >> 23) & 0xFFu;
    uint32_t frac = u & 0x007FFFFFu;
    if (exp == 0xFFu) return frac ? 0x02 : 0x01;
    if (exp == 0u)    return frac ? 0x08 : 0x10;
    return 0x04;
}
size_t bionic_strlcpy(char *dst, const char *src, size_t size) {
    size_t srclen = strlen(src);
    if (size > 0) {
        size_t copy = srclen >= size ? size - 1 : srclen;
        memcpy(dst, src, copy);
        dst[copy] = '\0';
    }
    return srclen;
}
void *bionic_memmem(const void *haystack, size_t hlen, const void *needle, size_t nlen) {
    if (nlen == 0) return (void *)haystack;
    if (hlen < nlen) return NULL;
    const uint8_t *h = (const uint8_t *)haystack;
    const uint8_t *n = (const uint8_t *)needle;
    for (size_t i = 0; i <= hlen - nlen; i++) {
        if (h[i] == n[0] && memcmp(h + i, n, nlen) == 0) return (void *)(h + i);
    }
    return NULL;
}
char *bionic_strcasestr(const char *haystack, const char *needle) {
    if (!haystack || !needle) return NULL;
    size_t nlen = strlen(needle);
    if (nlen == 0) return (char *)haystack;
    for (; *haystack; haystack++) {
        if (strncasecmp(haystack, needle, nlen) == 0) return (char *)haystack;
    }
    return NULL;
}
int bionic_vasprintf(char **strp, const char *fmt, va_list ap) {
    va_list cp; va_copy(cp, ap);
    int n = vsnprintf(NULL, 0, fmt, cp);
    va_end(cp);
    if (n < 0) return -1;
    *strp = (char *)malloc((size_t)n + 1u);
    if (!*strp) return -1;
    return vsnprintf(*strp, (size_t)n + 1u, fmt, ap);
}
static uint64_t g_drand_seed = 0x1234ABCD330EULL;
long bionic_lrand48(void) {
    g_drand_seed = (g_drand_seed * 0x5DEECE66DULL + 0xBULL) & ((1ULL << 48) - 1ULL);
    return (long)(g_drand_seed >> 17);
}
void bionic_srand48(long seedval) {
    g_drand_seed = (((uint64_t)(uint32_t)seedval) << 16) | 0x330EULL;
}
