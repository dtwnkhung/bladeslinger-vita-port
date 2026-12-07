#include "reimpl/bionic_errno.h"

#include <errno.h>
#include <string.h>

#define _U 0x01
#define _L 0x02
#define _N 0x04
#define _S 0x08
#define _P 0x10
#define _C 0x20
#define _X 0x40
#define _B 0x80

static const char g_bionic_ctype_tab[257] = {
    0,
    _C,    _C,    _C,    _C,    _C,    _C,    _C,    _C,
    _C,    _C|_S, _C|_S, _C|_S, _C|_S, _C|_S, _C,    _C,
    _C,    _C,    _C,    _C,    _C,    _C,    _C,    _C,
    _C,    _C,    _C,    _C,    _C,    _C,    _C,    _C,
    _S|_B, _P,    _P,    _P,    _P,    _P,    _P,    _P,
    _P,    _P,    _P,    _P,    _P,    _P,    _P,    _P,
    _N,    _N,    _N,    _N,    _N,    _N,    _N,    _N,
    _N,    _N,    _P,    _P,    _P,    _P,    _P,    _P,
    _P,    _U|_X, _U|_X, _U|_X, _U|_X, _U|_X, _U|_X, _U,
    _U,    _U,    _U,    _U,    _U,    _U,    _U,    _U,
    _U,    _U,    _U,    _U,    _U,    _U,    _U,    _U,
    _U,    _U,    _U,    _P,    _P,    _P,    _P,    _P,
    _P,    _L|_X, _L|_X, _L|_X, _L|_X, _L|_X, _L|_X, _L,
    _L,    _L,    _L,    _L,    _L,    _L,    _L,    _L,
    _L,    _L,    _L,    _L,    _L,    _L,    _L,    _L,
    _L,    _L,    _L,    _P,    _P,    _P,    _P,    _C
};

static short g_tolower_tab[257];
static short g_toupper_tab[257];
static int g_tabs_inited = 0;

static void init_case_tabs(void) {
    if (g_tabs_inited) return;
    g_tabs_inited = 1;
    g_tolower_tab[0] = -1;
    g_toupper_tab[0] = -1;
    for (int i = 0; i < 256; i++) {
        g_tolower_tab[i + 1] = (short)((i >= 'A' && i <= 'Z') ? (i + 32) : i);
        g_toupper_tab[i + 1] = (short)((i >= 'a' && i <= 'z') ? (i - 32) : i);
    }
}

__attribute__((constructor)) static void bionic_tabs_ctor(void) {
    init_case_tabs();
}

const char *_bionic_ctype_ = g_bionic_ctype_tab;
const short *_bionic_tolower_tab_ = g_tolower_tab;
const short *_bionic_toupper_tab_ = g_toupper_tab;
FILE _bionic_sF[3];

static __thread int g_bionic_errno_tls = 0;
static __thread int g_bionic_h_errno_tls = 0;

static int newlib_to_bionic_errno(int e) {
    switch (e) {
        case 0: return 0;
        case EPERM: return 1;
        case ENOENT: return 2;
        case ESRCH: return 3;
        case EINTR: return 4;
        case EIO: return 5;
        case ENXIO: return 6;
        case E2BIG: return 7;
        case ENOEXEC: return 8;
        case EBADF: return 9;
        case ECHILD: return 10;
        case EAGAIN: return 11;
        case ENOMEM: return 12;
        case EACCES: return 13;
        case EFAULT: return 14;
        case EBUSY: return 16;
        case EEXIST: return 17;
        case EXDEV: return 18;
        case ENODEV: return 19;
        case ENOTDIR: return 20;
        case EISDIR: return 21;
        case EINVAL: return 22;
        case ENFILE: return 23;
        case EMFILE: return 24;
        case ENOTTY: return 25;
        case EFBIG: return 27;
        case ENOSPC: return 28;
        case ESPIPE: return 29;
        case EROFS: return 30;
        case EPIPE: return 32;
        case EDOM: return 33;
        case ERANGE: return 34;
        case ENAMETOOLONG: return 36;
        case ENOSYS: return 38;
        case ENOTEMPTY: return 39;
        case ETIMEDOUT: return 110;
        case ECONNREFUSED: return 111;
        case EINPROGRESS: return 115;
        default: return e;
    }
}

int *bionic_errno(void) {
    g_bionic_errno_tls = newlib_to_bionic_errno(errno);
    return &g_bionic_errno_tls;
}

int *bionic_h_errno(void) {
    return &g_bionic_h_errno_tls;
}

char *bionic_strerror(int errnum) {
    return strerror(errnum);
}
