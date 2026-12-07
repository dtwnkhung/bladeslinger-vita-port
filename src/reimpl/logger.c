#include "reimpl/logger.h"
#include "reimpl/test_harness.h"

#include <stdio.h>
#include <string.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#define LOG_BUF_CAP   (32 * 1024)
#define LOG_FLUSH_THR (24 * 1024)

static SceUID g_log_fd = -1;
static SceKernelLwMutexWork g_log_mtx;
static int g_log_mtx_init = 0;

static char     g_log_buf[LOG_BUF_CAP];
static size_t   g_log_used = 0;
static uint64_t g_last_flush_us = 0;

static void flush_locked(void) {
    if (g_log_fd >= 0 && g_log_used > 0) {
        sceIoWrite(g_log_fd, g_log_buf, (SceSize)g_log_used);
        g_log_used = 0;
        g_last_flush_us = sceKernelGetProcessTimeWide();
    }
}

void bs_log_init(const char *path) {
    if (!g_log_mtx_init) {
        sceKernelCreateLwMutex(&g_log_mtx, "bs_log", 0, 0, NULL);
        g_log_mtx_init = 1;
    }
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir("ux0:data/bladeslinger", 0777);
    sceKernelLockLwMutex(&g_log_mtx, 1, NULL);
    flush_locked();
    if (g_log_fd >= 0) sceIoClose(g_log_fd);
    sceIoRemove(path);
    g_log_fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    g_log_used = 0;
    g_last_flush_us = sceKernelGetProcessTimeWide();
    sceKernelUnlockLwMutex(&g_log_mtx, 1);
}

void bs_log_flush(void) {
    if (!g_log_mtx_init) return;
    sceKernelLockLwMutex(&g_log_mtx, 1, NULL);
    flush_locked();
    sceKernelUnlockLwMutex(&g_log_mtx, 1);
}

void bs_log_close(void) {
    if (g_log_mtx_init) sceKernelLockLwMutex(&g_log_mtx, 1, NULL);
    flush_locked();
    if (g_log_fd >= 0) {
        sceIoClose(g_log_fd);
        g_log_fd = -1;
    }
    if (g_log_mtx_init) sceKernelUnlockLwMutex(&g_log_mtx, 1);
}

void bs_log_vprintf(const char *tag, const char *fmt, va_list ap) {
    char msg[1536];
    char line[1664];
    vsnprintf(msg, sizeof(msg), fmt, ap);
    size_t mlen = strlen(msg);
    while (mlen > 0 && (msg[mlen - 1] == '\n' || msg[mlen - 1] == '\r')) {
        msg[--mlen] = '\0';
    }
    int n = snprintf(line, sizeof(line), "[BSLG][%s] %s\n", tag ? tag : "LOG", msg);
    if (n <= 0) return;
    if ((size_t)n >= sizeof(line)) n = (int)(sizeof(line) - 1);

    int is_urgent = (tag && (tag[0] == 'E' || tag[0] == 'F' || tag[0] == 'W'));

    if (g_log_mtx_init) sceKernelLockLwMutex(&g_log_mtx, 1, NULL);
    sceClibPrintf("%s", line);
    if (g_log_fd >= 0) {
        if (g_log_used + (size_t)n > LOG_BUF_CAP) flush_locked();
        if ((size_t)n <= LOG_BUF_CAP) {
            memcpy(g_log_buf + g_log_used, line, (size_t)n);
            g_log_used += (size_t)n;
        } else {
            sceIoWrite(g_log_fd, line, (SceSize)n);
        }
        uint64_t now = sceKernelGetProcessTimeWide();
        if (is_urgent || g_log_used >= LOG_FLUSH_THR ||
            (now > g_last_flush_us && (now - g_last_flush_us) >= 1000000ULL)) {
            flush_locked();
        }
    }
    if (g_log_mtx_init) sceKernelUnlockLwMutex(&g_log_mtx, 1);
    test_harness_on_log(msg);
}

void bs_log_printf(const char *tag, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    bs_log_vprintf(tag, fmt, ap);
    va_end(ap);
}
