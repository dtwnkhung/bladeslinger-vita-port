#ifndef BLADESLINGER_BIONIC_SYS_H
#define BLADESLINGER_BIONIC_SYS_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/time.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

extern uintptr_t bionic_stack_chk_guard;
extern char **bionic_environ;
extern unsigned int bionic_page_size;
extern uintptr_t bionic_data_start;

char *bionic_getenv(const char *name);
int   bionic_setenv(const char *name, const char *value, int overwrite);
int   bionic_unsetenv(const char *name);

void *bionic_dlopen(const char *filename, int flag);
void *bionic_dlsym(void *handle, const char *symbol);
int   bionic_dlclose(void *handle);
const char *bionic_dlerror(void);

int   bionic_android_log_print(int prio, const char *tag, const char *fmt, ...);
int   bionic_android_log_vprint(int prio, const char *tag, const char *fmt, va_list ap);
int   bionic_android_log_write(int prio, const char *tag, const char *text);

uint64_t bionic_get_unix_us(void);
int   bionic_clock_gettime(int clk_id, struct timespec *tp);
int   bionic_clock_getres(int clk_id, struct timespec *res);
int   bionic_gettimeofday(struct timeval *tv, void *tz);
int   bionic_nanosleep(const struct timespec *req, struct timespec *rem);
int   bionic_usleep(unsigned int usec);
unsigned int bionic_sleep(unsigned int seconds);
long  bionic_sysconf(int name);
int   bionic_getdtablesize(void);
int   bionic_getpid(void);
int   bionic_gettid(void);
int   bionic_getuid(void);
int   bionic_geteuid(void);
int   bionic_getresuid(unsigned int *r, unsigned int *e, unsigned int *s);
int   bionic_setresuid(unsigned int r, unsigned int e, unsigned int s);
int   bionic_getpriority(int which, int who);
int   bionic_setpriority(int which, int who, int prio);
int   bionic_getrusage(int who, void *usage);
int   bionic_uname(void *buf);
int   bionic_prctl(int option, ...);
long  bionic_syscall(long number, ...);
int   bionic_tkill(int tid, int sig);
int   bionic_kill(int pid, int sig);
int   bionic_raise(int sig);
int   bionic_sigaction(int sig, const void *act, void *oldact);
void *bionic_bsd_signal(int sig, void *handler);
int   bionic_sigprocmask(int how, const void *set, void *oldset);
int   bionic_sigsuspend(const void *mask);
int   bionic_setitimer(int which, const void *new_val, void *old_val);
int   bionic_gethostname(char *name, size_t len);
int   bionic_isatty(int fd);

void *bionic_getpwuid(unsigned int uid);
void *bionic_getpwnam(const char *name);
void *bionic_getgrgid(unsigned int gid);
void *bionic_getgrnam(const char *name);

int   bionic_fork(void);
int   bionic_waitpid(int pid, int *status, int options);
int   bionic_execv(const char *path, char *const argv[]);
int   bionic_execve(const char *path, char *const argv[], char *const envp[]);
int   bionic_execl(const char *path, const char *arg, ...);
int   bionic_system(const char *cmd);
void *bionic_popen(const char *cmd, const char *type);
int   bionic_pclose(void *fp);
int   bionic_pipe(int fds[2]);
int   bionic_dup2(int oldfd, int newfd);
int   bionic_epoll_create(int size);
int   bionic_epoll_ctl(int epfd, int op, int fd, void *ev);
int   bionic_epoll_wait(int epfd, void *events, int maxevents, int timeout);
int   bionic_poll(void *fds, unsigned long nfds, int timeout);
int   bionic_select(int nfds, void *rfds, void *wfds, void *efds, struct timeval *tv);
int   bionic_ioctl(int fd, unsigned long req, ...);
long  bionic_sendfile(int out_fd, int in_fd, long *offset, size_t count);

int   bionic_socket(int domain, int type, int protocol);
int   bionic_connect(int s, const void *addr, unsigned int len);
int   bionic_bind(int s, const void *addr, unsigned int len);
int   bionic_listen(int s, int backlog);
int   bionic_accept(int s, void *addr, unsigned int *len);
int   bionic_shutdown(int s, int how);
int   bionic_getsockname(int s, void *addr, unsigned int *len);
int   bionic_getpeername(int s, void *addr, unsigned int *len);
int   bionic_getsockopt(int s, int lvl, int opt, void *val, unsigned int *len);
int   bionic_setsockopt(int s, int lvl, int opt, const void *val, unsigned int len);
long  bionic_send(int s, const void *buf, size_t len, int flags);
long  bionic_sendto(int s, const void *buf, size_t len, int flags, const void *addr, unsigned int alen);
long  bionic_sendmsg(int s, const void *msg, int flags);
long  bionic_recv(int s, void *buf, size_t len, int flags);
long  bionic_recvfrom(int s, void *buf, size_t len, int flags, void *addr, unsigned int *alen);
long  bionic_recvmsg(int s, void *msg, int flags);
void *bionic_gethostbyname(const char *name);
void *bionic_gethostbyaddr(const void *addr, int len, int type);
int   bionic_getaddrinfo(const char *node, const char *service, const void *hints, void **res);
void  bionic_freeaddrinfo(void *res);
const char *bionic_gai_strerror(int errcode);
uint32_t bionic_inet_addr(const char *cp);
int   bionic_inet_aton(const char *cp, void *inp);
char *bionic_inet_ntoa(uint32_t in_addr);
const char *bionic_inet_ntop(int af, const void *src, char *dst, unsigned int size);
int   bionic_inet_pton(int af, const char *src, void *dst);

/* SHA1 (imported by libunity.so from Android libc/libcrypto) */
typedef struct {
    uint32_t state[5];
    uint32_t count[2];
    uint8_t  buffer[64];
} BS_SHA1_CTX;
void bionic_SHA1Init(BS_SHA1_CTX *ctx);
void bionic_SHA1Update(BS_SHA1_CTX *ctx, const uint8_t *data, uint32_t len);
void bionic_SHA1Final(uint8_t digest[20], BS_SHA1_CTX *ctx);

void  bionic_exit(int status);
void  bionic_abort(void);
int   bionic_atexit(void (*fn)(void));
int   bionic_aeabi_atexit(void *obj, void (*dtor)(void *), void *dso);
void  bionic_cxa_finalize(void *dso);
void  bionic_cxa_pure_virtual(void);
int   bionic_cxa_guard_acquire(uint64_t *guard);
void  bionic_cxa_guard_release(uint64_t *guard);
void *bionic_gnu_Unwind_Find_exidx(void *pc, int *pcount);
void  bionic_stack_chk_fail(void);
void *bionic_memalign(size_t alignment, size_t size);
__attribute__((pcs("aapcs"))) int bionic_fpclassifyf(float x);
size_t bionic_strlcpy(char *dst, const char *src, size_t size);
void *bionic_memmem(const void *haystack, size_t hlen, const void *needle, size_t nlen);
char *bionic_strcasestr(const char *haystack, const char *needle);
int   bionic_vasprintf(char **strp, const char *fmt, va_list ap);
long  bionic_lrand48(void);
void  bionic_srand48(long seedval);

#ifdef __cplusplus
}
#endif

#endif // BLADESLINGER_BIONIC_SYS_H
