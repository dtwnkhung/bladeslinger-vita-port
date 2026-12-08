/*
 * main.c — Bladeslinger (Android v1.5.2, Unity 3.5.7f6 + Mono 2.6.5) PS Vita Loader
 *
 * Boot sequence:
 *   1. Maximize PS Vita clocks (444/222/222/166 MHz), install crash handler, init logger.
 *   2. Initialize vitaGL (960x544, shader cache in ux0:data/bladeslinger/shader_cache).
 *   3. Initialize single-arena RWX mmap allocator (48 MB for Mono 2.6.5 JIT + Boehm GC).
 *   4. Load & relocate libmono.so (with P048 mono_arch_flush_icache patch) and
 *      libunity.so (with P001-P047 Linux ARM kuser helper patches).
 *   5. Run .init_array ctors, initialize FalsoJNI, invoke libunity.so JNI_OnLoad(&jvm).
 *   6. Run Unity 3.5.7 Android lifecycle:
 *        initJni() -> nativeFile(obb) -> nativeResize(960,544,960,544) ->
 *        unityAndroidInit("assets/bin", "ux0:data/bladeslinger/files") ->
 *        unityAndroidPrepareGameLoop() -> nativeResume() -> nativeFocusChanged(true)
 *   7. Main render loop: poll PS Vita hybrid input -> nativeRender() -> egl_shim_swap_buffers().
 */
#include "loader/so_util.h"
#include "reimpl/bionic_io.h"
#include "reimpl/dynlib.h"
#include "reimpl/egl_shim.h"
#include "reimpl/fmod_vita.h"
#include "reimpl/input_vita.h"
#include "reimpl/mono_gc_vita.h"
#include "reimpl/prefs_store.h"
#include "reimpl/test_harness.h"
#include "reimpl/trainer_vita.h"
#include "reimpl/vita_overlay.h"
#include "reimpl/crash_handler.h"
#include "reimpl/logger.h"
#include "jni/unity_jni.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <kubridge.h>
#include <psp2/ctrl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/cpu.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>

void *__wrap_memcpy(void *dest, const void *src, size_t n) { return sceClibMemcpy(dest, src, n); }
void *__wrap_memmove(void *dest, const void *src, size_t n) { return sceClibMemmove(dest, src, n); }
void *__wrap_memset(void *s, int c, size_t n) { return sceClibMemset(s, c, n); }

/* Optimized memory budget for ATTRIBUTE2=12 (~330 MB USER_RW on real PS Vita):
 *   Newlib heap = 192 MB (Unity C++ ALLOC_DEFAULT + ALLOC_GFX + FMOD; covers 165 MB scene-overlap peaks)
 *   Mono RWX arena = 48 MB (Boehm GC + Mono JIT; Low preset peaks ~13 MB)
 *   vitaGL RAM = 28 MB (+ 64 MB CDRAM + 12 MB PHYCONT), libmono+libunity+stack = 15 MB
 *   -> ~47 MB free USER_RW OS headroom on real Vita (~85 MB on Vita3K) & 48 MB free CDRAM */
int _newlib_heap_size_user = 192 * 1024 * 1024;
unsigned int sceLibcHeapSize = 4 * 1024 * 1024;
unsigned int sceUserMainThreadStackSize = 4 * 1024 * 1024;
const int sceUserMainThreadPriority = 0x60;

static so_module g_mod_mono;
static so_module g_mod_unity;

static void show_fatal_and_wait(const char *headline, const char *l1, const char *l2, const char *l3) {
    LOGE("[FATAL] %s | %s | %s | %s",
         headline ? headline : "", l1 ? l1 : "", l2 ? l2 : "", l3 ? l3 : "");
    bs_log_flush();
    egl_shim_ensure_vgl_init();
    uint64_t t0 = sceKernelGetProcessTimeWide();
    uint32_t prev = 0xFFFFFFFFu;
    for (;;) {
        vita_overlay_draw_fatal_error(headline, l1, l2, l3);
        SceCtrlData pad;
        memset(&pad, 0, sizeof(pad));
        sceCtrlPeekBufferPositive(0, &pad, 1);
        uint32_t rising = pad.buttons & ~prev;
        prev = pad.buttons;
        if (rising & (SCE_CTRL_CROSS | SCE_CTRL_START)) break;
#ifdef BSLG_TEST_HARNESS
        if (sceKernelGetProcessTimeWide() - t0 > 5000000ULL) break;
#else
        (void)t0;
#endif
        sceKernelDelayThread(16000);
    }
}

static int file_exists(const char *path) {
    SceIoStat st;
    memset(&st, 0, sizeof(st));
    return (sceIoGetstat(path, &st) >= 0) && !SCE_S_ISDIR(st.st_mode);
}

static int check_runtime_preflight(void) {
    /* 1. Verify kubridge v0.2+ weak stub resolution before calling kuKernelMemProtect.
     * Unresolved Vita weak stubs retain header 0x00010008 and raw NID at word[2]. */
    const uint32_t *st_mp = (const uint32_t *)((uintptr_t)kuKernelMemProtect & ~1u);
    const uint32_t *st_fc = (const uint32_t *)((uintptr_t)kuKernelFlushCaches & ~1u);
    LOGI("[KU] kuKernelMemProtect stub=0x%08x/0x%08x/0x%08x flush=0x%08x/0x%08x/0x%08x",
         (unsigned)st_mp[0], (unsigned)st_mp[1], (unsigned)st_mp[2],
         (unsigned)st_fc[0], (unsigned)st_fc[1], (unsigned)st_fc[2]);
    if (st_mp[0] == 0x00010008u && st_mp[2] == 0x566d2af1u) {
        if (st_fc[0] == 0x00010008u && st_fc[2] == 0x38b70744u) {
            show_fatal_and_wait("KUBRIDGE.SKPRX NOT LOADED",
                                "KUBRIDGE KERNEL PLUGIN IS MISSING.",
                                "INSTALL BYTHOS14 KUBRIDGE V0.3.1_HOTFIX",
                                "UNDER *KERNEL IN UR0:TAI/CONFIG.TXT.");
        } else {
            show_fatal_and_wait("KUBRIDGE TOO OLD (V0.1)",
                                "KUBRIDGE V0.2+ (MEMPROTECT) IS REQUIRED.",
                                "UPDATE TO BYTHOS14 KUBRIDGE V0.3.1_HOTFIX",
                                "UNDER *KERNEL IN UR0:TAI/CONFIG.TXT.");
        }
        return -1;
    }

    /* 2. Verify required user-supplied Android v1.5.2 game data files */
    static const char *kReqFiles[] = {
        "libmono.so",
        "libunity.so",
        "main.29.com.kerosenegames.bsep1free.obb",
    };
    for (size_t i = 0; i < sizeof(kReqFiles) / sizeof(kReqFiles[0]); i++) {
        char full[256];
        snprintf(full, sizeof(full), DATA_PATH "%s", kReqFiles[i]);
        if (!file_exists(full)) {
            char msg[128];
            snprintf(msg, sizeof(msg), "MISSING: %s", kReqFiles[i]);
            show_fatal_and_wait("MISSING GAME DATA FILES",
                                msg,
                                "COPY ANDROID V1.5.2 FILES TO:",
                                "UX0:DATA/BLADESLINGER/");
            return -1;
        }
    }
    return 0;
}

static void log_cpu_census(void) {
    SceUID thid = sceKernelGetThreadId();
    int cur_mask = sceKernelGetThreadCpuAffinityMask(thid);
    int probe_rc = sceKernelChangeThreadCpuAffinityMask(thid, 0x80000);
    int after_probe = sceKernelGetThreadCpuAffinityMask(thid);
    int has_4th = (probe_rc >= 0 && (after_probe & 0x80000));
    sceKernelChangeThreadCpuAffinityMask(thid, SCE_KERNEL_CPU_MASK_USER_0);
    LOGI("[CPU] main_thid=0x%x mask=0x%x (USER_0) cap_unlocker_4th_core=%s",
         (unsigned)thid, (unsigned)cur_mask, has_4th ? "AVAILABLE" : "UNAVAILABLE");
}

static void log_free_mem(const char *stage) {
    SceKernelFreeMemorySizeInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    if (sceKernelGetFreeMemorySize(&info) >= 0) {
        LOGI("[MEM] %-22s lpddr=%u MB, cdram=%u MB, phycont=%u MB",
             stage,
             (unsigned)(info.size_user / (1024u * 1024u)),
             (unsigned)(info.size_cdram / (1024u * 1024u)),
             (unsigned)(info.size_phycont / (1024u * 1024u)));
    }
}

int main(int argc, char *argv[]) {
    (void)argc; (void)argv;

    scePowerSetArmClockFrequency(444);
    scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(222);
    scePowerSetGpuXbarClockFrequency(166);
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);

    /* Pin main/render thread to Core 0 (KB-CPU-001) */
    sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(), SCE_KERNEL_CPU_MASK_USER_0);

    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir("ux0:data/bladeslinger", 0777);
    sceIoMkdir("ux0:data/bladeslinger/files", 0777);
    sceIoMkdir("ux0:data/bladeslinger/cache", 0777);
    sceIoMkdir("ux0:data/bladeslinger/shader_cache", 0777);
    sceIoMkdir("ux0:data/bladeslinger/cap", 0777);

    bs_log_init(DATA_PATH "boot.log");
    LOGI("=== Bladeslinger (PS Vita Port BSLG00001) Boot ===");
    log_cpu_census();
    crash_handler_install();
    test_harness_init();
    log_free_mem("startup");

    /* 1. Initialize vitaGL first so CDRAM & GXM pools are reserved cleanly */
    egl_shim_ensure_vgl_init();
    log_free_mem("after_vitaGL");
    if (check_runtime_preflight() < 0) goto fail;
    egl_shim_boot_progress(0.10f, "INITIALIZING MONO VM ARENA", "48 MB RWX MEMORY");

    /* 2. Initialize Mono RWX mmap arena & register main thread for Boehm GC */
    mono_gc_vita_init();
    bs_gc_register_thread((int)sceKernelGetThreadId(), pthread_self());
    log_free_mem("after_mono_arena");

    /* 3. Load libmono.so first (libunity.so depends on it via DT_NEEDED) */
    egl_shim_boot_progress(0.22f, "LOADING ENGINE LIBRARIES", "LIBMONO.SO (3.8 MB)");
    if (so_file_load(&g_mod_mono, DATA_PATH "libmono.so", 0) < 0) {
        show_fatal_and_wait("FAILED TO LOAD LIBMONO.SO",
                            "VERIFY KUBRIDGE V0.3.1_HOTFIX ON FW 3.60/3.65",
                            "AND LIBMONO.SO INTEGRITY IN:",
                            "UX0:DATA/BLADESLINGER/");
        goto fail;
    }
    so_relocate(&g_mod_mono);
    dynlib_resolve_module(&g_mod_mono, 1);
    if (so_apply_mono_patches(&g_mod_mono) < 0) goto fail;
    so_flush_caches(&g_mod_mono);
    mono_gc_vita_bind_libmono(&g_mod_mono);
    test_harness_bind_mono(&g_mod_mono);
    trainer_vita_bind_mono(&g_mod_mono);
    bs_gc_register_thread((int)sceKernelGetThreadId(), pthread_self());

    /* 4. Load libunity.so (resolving mono_* from libmono.so + P049 mono_jit_init_version wrap) */
    egl_shim_boot_progress(0.38f, "LOADING ENGINE LIBRARIES", "LIBUNITY.SO (6.8 MB)");
    if (so_file_load(&g_mod_unity, DATA_PATH "libunity.so", 0) < 0) {
        show_fatal_and_wait("FAILED TO LOAD LIBUNITY.SO",
                            "VERIFY KUBRIDGE V0.3.1_HOTFIX ON FW 3.60/3.65",
                            "AND LIBUNITY.SO INTEGRITY IN:",
                            "UX0:DATA/BLADESLINGER/");
        goto fail;
    }
    so_relocate(&g_mod_unity);
    dynlib_resolve_module(&g_mod_unity, 0);
    if (so_apply_kuser_patches_unity(&g_mod_unity) != 0) goto fail;
    so_flush_caches(&g_mod_unity);
    log_free_mem("after_so_load");

    bionic_io_write_proc_self(
        g_mod_mono.text_base, g_mod_mono.text_base + g_mod_mono.text_size,
        g_mod_mono.n_data ? g_mod_mono.data_base[0] : 0,
        g_mod_mono.n_data ? (g_mod_mono.data_base[0] + g_mod_mono.data_size[0]) : 0,
        g_mod_unity.text_base, g_mod_unity.text_base + g_mod_unity.text_size,
        g_mod_unity.n_data ? g_mod_unity.data_base[0] : 0,
        g_mod_unity.n_data ? (g_mod_unity.data_base[0] + g_mod_unity.data_size[0]) : 0
    );

    /* 5. Run ELF .init_array constructors */
    egl_shim_boot_progress(0.52f, "INITIALIZING RUNTIME", "CONSTRUCTORS & JNI");
    so_initialize(&g_mod_mono);
    so_initialize(&g_mod_unity);
    LOGI("ELF .init_array constructors completed.");

    /* 6. Initialize FalsoJNI and call libunity.so JNI_OnLoad(&jvm, NULL) */
    prefs_store_load();
    unity_jni_init();

    typedef jint (*jni_onload_fn)(JavaVM *, void *);
    jni_onload_fn unity_onload = (jni_onload_fn)so_symbol(&g_mod_unity, "JNI_OnLoad");
    if (!unity_onload) {
        LOGE("JNI_OnLoad not found in libunity.so!");
        goto fail;
    }
    LOGI("Calling libunity.so JNI_OnLoad @ %p...", unity_onload);
    jint jni_ver = unity_onload(&jvm, NULL);
    LOGI("libunity.so JNI_OnLoad returned 0x%08x", (unsigned)jni_ver);

    /* 7. Retrieve Unity 3.5.7 registered JNI lifecycle entry points */
    typedef void     (*initJni_fn)(JNIEnv *, jobject);
    typedef void     (*initWWW_fn)(JNIEnv *, jobject, jclass);
    typedef void     (*nativeFile_fn)(JNIEnv *, jobject, jstring);
    typedef void     (*nativeInit_fn)(JNIEnv *, jobject, jint, jint);
    typedef void     (*nativeResize_fn)(JNIEnv *, jobject, jint, jint, jint, jint);
    typedef void     (*androidInit_fn)(JNIEnv *, jobject, jstring, jstring);
    typedef void     (*prepLoop_fn)(JNIEnv *, jobject);
    typedef jboolean (*pause_fn)(JNIEnv *, jobject);
    typedef void     (*resume_fn)(JNIEnv *, jobject);
    typedef void     (*focus_fn)(JNIEnv *, jobject, jboolean);
    typedef jboolean (*render_fn)(JNIEnv *, jobject);
    typedef void     (*initPrefs_fn)(JNIEnv *, jclass);

    initJni_fn      fn_initJni     = (initJni_fn)unity_jni_get_native("initJni");
    initWWW_fn      fn_initWWW     = (initWWW_fn)unity_jni_get_native("nativeInitWWW");
    nativeFile_fn   fn_nativeFile  = (nativeFile_fn)unity_jni_get_native("nativeFile");
    nativeInit_fn   fn_nativeInit  = (nativeInit_fn)unity_jni_get_native("nativeInit");
    nativeResize_fn fn_resize      = (nativeResize_fn)unity_jni_get_native("nativeResize");
    androidInit_fn  fn_androidInit = (androidInit_fn)unity_jni_get_native("unityAndroidInit");
    prepLoop_fn     fn_prepLoop    = (prepLoop_fn)unity_jni_get_native("unityAndroidPrepareGameLoop");
    pause_fn        fn_pause       = (pause_fn)unity_jni_get_native("nativePause");
    resume_fn       fn_resume      = (resume_fn)unity_jni_get_native("nativeResume");
    focus_fn        fn_focus       = (focus_fn)unity_jni_get_native("nativeFocusChanged");
    render_fn       fn_render      = (render_fn)unity_jni_get_native("nativeRender");
    initPrefs_fn    fn_initPrefs   = (initPrefs_fn)unity_jni_get_native("InitPlayerPrefs");

    jobject player = unity_jni_get_unity_player();

    egl_shim_boot_progress(0.65f, "STARTING UNITY 3.5.7", "OPENING OBB & MONO JIT");
    if (fn_initJni) {
        LOGI("Calling UnityPlayer.initJni @ %p...", fn_initJni);
        fn_initJni(&jni, player);
    }
    if (fn_initWWW) {
        jclass www_cls = jni->FindClass(&jni, "com/unity3d/player/WWW");
        LOGI("Calling UnityPlayer.nativeInitWWW(WWW.class) @ %p...", fn_initWWW);
        fn_initWWW(&jni, player, www_cls);
    }
    if (fn_initPrefs) {
        LOGI("Calling PlayerPrefs.InitPlayerPrefs @ %p...", fn_initPrefs);
        fn_initPrefs(&jni, jni->FindClass(&jni, "com/unity3d/player/PlayerPrefs"));
    }
#define ANDROID_OBB_PATH "/storage/emulated/0/Android/obb/com.kerosenegames.bsep1free/main.29.com.kerosenegames.bsep1free.obb"

    if (fn_nativeFile) {
        jstring jobb = jni->NewStringUTF(&jni, ANDROID_OBB_PATH);
        LOGI("Calling UnityPlayer.nativeFile(OBB) @ %p...", fn_nativeFile);
        fn_nativeFile(&jni, player, jobb);
    }
    if (fn_nativeInit) {
        LOGI("Calling UnityPlayer.nativeInit(2, 0) @ %p...", fn_nativeInit);
        fn_nativeInit(&jni, player, 2, 0);
    }
    if (fn_resize) {
        LOGI("Calling UnityPlayer.nativeResize(960, 544, 960, 544) @ %p...", fn_resize);
        fn_resize(&jni, player, 960, 544, 960, 544);
    }
    if (fn_androidInit) {
        jstring jdata = jni->NewStringUTF(&jni, "assets/bin");
        jstring japk  = jni->NewStringUTF(&jni, ANDROID_OBB_PATH);
        LOGI("Calling UnityPlayer.unityAndroidInit(\"assets/bin\", OBB) @ %p...", fn_androidInit);
        bs_log_flush();
        fn_androidInit(&jni, player, jdata, japk);
        LOGI("UnityPlayer.unityAndroidInit returned!");
    }
    if (fn_prepLoop) {
        LOGI("Calling UnityPlayer.unityAndroidPrepareGameLoop @ %p...", fn_prepLoop);
        fn_prepLoop(&jni, player);
    }
    if (fn_resize) {
        LOGI("Calling UnityPlayer.nativeResize(960, 544, 960, 544) [post-init] @ %p...", fn_resize);
        fn_resize(&jni, player, 960, 544, 960, 544);
    }
    if (fn_resume) {
        LOGI("Calling UnityPlayer.nativeResume @ %p...", fn_resume);
        fn_resume(&jni, player);
    }
    if (fn_focus) {
        LOGI("Calling UnityPlayer.nativeFocusChanged(true) @ %p...", fn_focus);
        fn_focus(&jni, player, JNI_TRUE);
    }
    fmod_vita_start(unity_jni_get_fmod_device());

    log_free_mem("before_render_loop");
    LOGI("Entering main render loop (libmono=0x%08x, libunity=0x%08x)",
         (unsigned)g_mod_mono.load_addr, (unsigned)g_mod_unity.load_addr);
    bs_log_flush();

    input_vita_init();

    uint32_t frame = 0;
    while (fn_render) {
        SceCtrlData pad;
        sceCtrlPeekBufferPositive(0, &pad, 1);
        if ((pad.buttons & (SCE_CTRL_SELECT | SCE_CTRL_START)) == (SCE_CTRL_SELECT | SCE_CTRL_START)) {
            LOGI("Exit requested by user (SELECT+START).");
            break;
        }

        input_vita_poll_and_inject(player);
        test_harness_pre_render(frame);
        trainer_vita_tick();
        if (frame < 3u) {
            LOGI("Calling nativeRender frame=%u...", (unsigned)(frame + 1u));
            bs_log_flush();
        }
        jboolean cont = fn_render(&jni, player);
        if (frame < 3u) {
            LOGI("nativeRender frame=%u returned cont=%d", (unsigned)(frame + 1u), (int)cont);
            bs_log_flush();
        }
        egl_shim_swap_buffers();
        if (unity_jni_consume_video_pulse()) {
            LOGI("[VIDEO] Pulsing nativePause -> nativeResume so BsIntroVideo advances");
            if (fn_pause)  fn_pause(&jni, player);
            if (fn_resume) fn_resume(&jni, player);
            if (fn_focus)  fn_focus(&jni, player, JNI_TRUE);
            if (fn_resize) fn_resize(&jni, player, 960, 544, 960, 544);
        }
        frame++;

        /* Keep PS Vita from auto-suspending during long cutscenes or gameplay */
        if ((frame % 300u) == 0u) {
            sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_AUTO_SUSPEND);
        }

        if (frame == 1 || (frame % 120u) == 0u) {
            LOGI("nativeRender frame=%u ret=%d", (unsigned)frame, (int)cont);
        }
        if (!cont || test_harness_should_quit()) {
            LOGI("Render loop stopping at frame=%u (cont=%d quit=%d)",
                 (unsigned)frame, (int)cont, test_harness_should_quit());
            break;
        }
    }

    fmod_vita_close();
    prefs_store_save();

fail:
    LOGI("=== Bladeslinger loader exiting ===");
    bs_log_close();
    sceKernelExitProcess(0);
    return 0;
}
