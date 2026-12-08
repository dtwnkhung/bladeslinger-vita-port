#include "reimpl/fmod_vita.h"
#include "jni/unity_jni.h"
#include "reimpl/logger.h"

#include <malloc.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <psp2/audioout.h>
#include <psp2/kernel/cpu.h>
#include <psp2/kernel/threadmgr.h>

static int g_fmod_buf_sentinel = 0xF0D0B0F0;

static volatile int g_fmod_running = 0;
static volatile int g_fmod_stop_req = 0;
static SceUID g_fmod_thread = -1;
static int g_audio_port = -1;

static int16_t *g_pcm_buf[2] = { NULL, NULL };
static volatile int g_pcm_idx = 0;
static size_t g_pcm_bytes = 0;
static int g_pcm_frames = 512;
static int g_sample_rate = 44100;
static jobject g_fmod_obj = NULL;

jobject fmod_vita_get_buffer_obj(void) { return (jobject)&g_fmod_buf_sentinel; }
void   *fmod_vita_get_buffer_addr(void) { return (void *)g_pcm_buf[g_pcm_idx]; }
jlong   fmod_vita_get_buffer_capacity(void) { return (jlong)g_pcm_bytes; }
int     fmod_vita_is_running(void) { return g_fmod_running; }

static int is_valid_vita_rate(int hz) {
    switch (hz) {
        case 8000: case 11025: case 12000: case 16000:
        case 22050: case 24000: case 32000: case 44100: case 48000:
            return 1;
        default:
            return 0;
    }
}

static int fmod_audio_thread(SceSize args, void *argp) {
    (void)args; (void)argp;
    typedef jint (*fmod_process_fn)(JNIEnv *, jobject, jobject);
    fmod_process_fn fn_proc = (fmod_process_fn)unity_jni_get_native("fmodProcess");
    if (!fn_proc) {
        LOGE("[AUDIO] fmodProcess native not registered!");
        g_fmod_running = 0;
        return 0;
    }

    LOGI("[AUDIO] FMOD Vita audio thread started (port=%d, rate=%d Hz, grain=%d frames, 2x%u B ping-pong)",
         g_audio_port, g_sample_rate, g_pcm_frames, (unsigned)g_pcm_bytes);

    uint32_t blocks = 0;
    uint32_t nonzero_blocks = 0;
    int logged_first = 0;

    while (!g_fmod_stop_req) {
        int cur = g_pcm_idx;
        int16_t *buf = g_pcm_buf[cur];
        memset(buf, 0, g_pcm_bytes);
        jint rc = fn_proc(&jni, g_fmod_obj, fmod_vita_get_buffer_obj());
        g_pcm_idx = cur ^ 1;
        blocks++;

        /* Only scan PCM peak/RMS when logging or awaiting first audible block
         * (avoids per-21ms-block sqrt() overhead on the real-time audio core). */
        int do_log = (blocks == 1u) || ((blocks % 400u) == 0u);
        if (!logged_first || do_log) {
            int peak = 0;
            uint64_t sum_sq = 0;
            size_t nsamples = g_pcm_bytes / sizeof(int16_t);
            size_t count = 0;
            for (size_t i = 0; i < nsamples; i += 4) {
                int v = buf[i];
                int av = (v < 0) ? -v : v;
                if (av > peak) peak = av;
                sum_sq += (uint64_t)av * (uint64_t)av;
                count++;
            }
            int rms = (count > 0) ? (int)sqrt((double)sum_sq / (double)count) : 0;
            if (peak > 4) {
                nonzero_blocks++;
                if (!logged_first) {
                    logged_first = 1;
                    LOGI("[AUDIO] First non-silent FMOD PCM block #%u! peak=%d rms=%d rc=%d",
                         blocks, peak, rms, (int)rc);
                }
            }
            if (do_log) {
                LOGI("[AUDIO] blocks=%u nonzero=%u peak=%d rms=%d rc=%d",
                     blocks, nonzero_blocks, peak, rms, (int)rc);
            }
        }

        if (g_audio_port >= 0) {
            sceAudioOutOutput(g_audio_port, buf);
        } else {
            sceKernelDelayThread(10000);
        }
    }

    g_fmod_running = 0;
    return 0;
}

void fmod_vita_start(jobject fmod_device_obj) {
    if (g_fmod_running) return;
    g_fmod_obj = fmod_device_obj;

    typedef jint (*fmod_init_fn)(JNIEnv *, jobject);
    typedef jint (*fmod_getinfo_fn)(JNIEnv *, jobject, jint);
    fmod_init_fn    fn_init = (fmod_init_fn)unity_jni_get_native("fmodInitJni");
    fmod_getinfo_fn fn_info = (fmod_getinfo_fn)unity_jni_get_native("fmodGetInfo");

    if (fn_init) {
        jint irc = fn_init(&jni, fmod_device_obj);
        LOGI("[AUDIO] fmodInitJni() -> %d", (int)irc);
    }

    int info[6] = {0};
    if (fn_info) {
        for (int k = 0; k < 6; k++) info[k] = (int)fn_info(&jni, fmod_device_obj, (jint)k);
        LOGI("[AUDIO] fmodGetInfo(0..5) = [%d, %d, %d, %d, %d, %d]",
             info[0], info[1], info[2], info[3], info[4], info[5]);
    }

    int rate = 44100;
    if (is_valid_vita_rate(info[0])) rate = info[0];
    else if (is_valid_vita_rate(info[1])) rate = info[1];

    int grain = 512;
    if (info[1] >= 64 && info[1] <= 1024 && (info[1] % 64) == 0) grain = info[1];
    else if (info[3] >= 256 && info[3] <= 4096 && ((info[3] / 4) % 64) == 0) grain = info[3] / 4;
    if (grain < 64) grain = 64;
    if (grain > 1024) grain = 1024;
    grain = (grain + 63) & ~63;

    g_sample_rate = rate;
    g_pcm_frames = grain;
    g_pcm_bytes = (size_t)grain * 2 * sizeof(int16_t);

    for (int i = 0; i < 2; i++) {
        if (g_pcm_buf[i]) { free(g_pcm_buf[i]); g_pcm_buf[i] = NULL; }
        g_pcm_buf[i] = (int16_t *)memalign(64, g_pcm_bytes);
        if (!g_pcm_buf[i]) {
            LOGE("[AUDIO] Failed to alloc %u B ping-pong PCM buffer[%d]", (unsigned)g_pcm_bytes, i);
            if (i == 1 && g_pcm_buf[0]) { free(g_pcm_buf[0]); g_pcm_buf[0] = NULL; }
            return;
        }
        memset(g_pcm_buf[i], 0, g_pcm_bytes);
    }
    g_pcm_idx = 0;

    if (g_audio_port < 0) {
        g_audio_port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, grain, rate, SCE_AUDIO_OUT_MODE_STEREO);
        if (g_audio_port < 0) {
            g_audio_port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, grain, rate, SCE_AUDIO_OUT_MODE_STEREO);
        }
        if (g_audio_port >= 0) {
            int vols[2] = { SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB };
            sceAudioOutSetVolume(g_audio_port, SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH, vols);
            LOGI("[AUDIO] sceAudioOutOpenPort OK: port=%d, rate=%d Hz, grain=%d stereo S16LE",
                 g_audio_port, rate, grain);
        }
    }

    g_fmod_stop_req = 0;
    g_fmod_running = 1;
    /* Pin audio to USER_2 at raised priority (0x100000F0) so Core 0 stays dedicated to main/render
     * and audio mixing never starves under heavy scene loads. */
    g_fmod_thread = sceKernelCreateThread("fmod_vita_audio", fmod_audio_thread, 0x100000F0, 0x20000, 0,
                                          SCE_KERNEL_CPU_MASK_USER_2, NULL);
    if (g_fmod_thread >= 0) {
        if (sceKernelStartThread(g_fmod_thread, 0, NULL) < 0) {
            sceKernelDeleteThread(g_fmod_thread);
            g_fmod_thread = -1;
            g_fmod_running = 0;
        }
    } else {
        g_fmod_running = 0;
    }
}

void fmod_vita_stop(void) {
    if (!g_fmod_running && g_fmod_thread < 0) return;
    g_fmod_stop_req = 1;
    if (g_fmod_thread >= 0) {
        SceUInt timeout = 500000;
        sceKernelWaitThreadEnd(g_fmod_thread, NULL, &timeout);
        sceKernelDeleteThread(g_fmod_thread);
        g_fmod_thread = -1;
    }
    g_fmod_running = 0;
}

void fmod_vita_close(void) {
    fmod_vita_stop();
    if (g_audio_port >= 0) {
        sceAudioOutReleasePort(g_audio_port);
        g_audio_port = -1;
    }
    for (int i = 0; i < 2; i++) {
        if (g_pcm_buf[i]) {
            free(g_pcm_buf[i]);
            g_pcm_buf[i] = NULL;
        }
    }
}
