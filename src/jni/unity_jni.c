/*
 * unity_jni.c — FalsoJNI bridge for Bladeslinger (Unity 3.5.7f6 Android).
 *
 * Implements:
 *   - JNI RegisterNatives table (54 UnityPlayer / PlayerPrefs / FMODAudioDevice / UnityJavaRunnable)
 *   - UnityPlayer Java callbacks (getFilesDir, getCacheDir, getPackageName, getScreenDPI,
 *     getDisplaySize, getConnectedJoysticks, getJoystickName, getJoystickAxes, showVideoPlayer,
 *     getTotalMemory, getDeviceUniqueIdentifier, getCPUType, getInternetReachability, etc.)
 *   - Persistent PlayerPrefs (Set/Get Int/Float/String, HasKey, DeleteKey, DeleteAll, Sync)
 *   - FMODAudioDevice (start, stop, close, isRunning, direct ByteBuffer address/capacity)
 *   - Offline Android plugin stubs (Prime31 GoogleIAB/Etcetera/Kontagent, AmazonIAP, Tapjoy,
 *     Nvidia InstallReporter)
 */
#include "jni/unity_jni.h"
#include "reimpl/fmod_vita.h"
#include "reimpl/prefs_store.h"
#include "reimpl/logger.h"

#include <FalsoJNI_Impl.h>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern __thread jobject fjni_cur_this;

#define MAX_NATIVE_METHODS 128
#define MAX_INTERNED_CLASSES 128

typedef struct {
    char  name[96];
    char  sig[128];
    void *fnPtr;
} RegisteredNative;

static RegisteredNative g_natives[MAX_NATIVE_METHODS];
static int g_num_natives = 0;

static char g_class_pool[MAX_INTERNED_CLASSES][128];
static int g_num_classes = 0;

static int g_obj_unity_player = 0x101;
static int g_obj_context      = 0x102;
static int g_obj_fmod_device  = 0x103;
static int g_obj_locale       = 0x104;
static int g_obj_keymap       = 0x105;
static int g_obj_hashmap      = 0x106;
static int g_obj_generic      = 0x199;

/* Reflected Method/Field wrapper pool for com/unity3d/player/ReflectionHelper */
#define MAX_REFLECTED 128
typedef struct {
    uint32_t magic;
    intptr_t id;
} ReflectedMember;
static ReflectedMember g_reflected_methods[MAX_REFLECTED];
static int g_num_reflected_methods = 0;
static ReflectedMember g_reflected_fields[MAX_REFLECTED];
static int g_num_reflected_fields = 0;
#define MAGIC_REFL_METHOD 0x5245464Du
#define MAGIC_REFL_FIELD  0x52454646u

static jmethodID my_GetMethodID_impl(JNIEnv *env, jclass clazz, const char *name, const char *sig, int is_static);
static jfieldID  my_GetFieldID_impl(JNIEnv *env, jclass clazz, const char *name, const char *sig, int is_static);
static jclass    my_GetObjectClass(JNIEnv *env, jobject obj);

/* Lightweight AndroidWWW request objects for Unity 3.5.7 StreamingAssets / offline requests */
#define MAX_WWW_REQS 32
typedef struct {
    volatile int in_use;
    volatile int alive;
    int          native_ptr;
    char         url[512];
} WwwReqObj;
static WwwReqObj g_www_reqs[MAX_WWW_REQS];

static WwwReqObj *as_www_obj(jobject obj) {
    uintptr_t a = (uintptr_t)obj;
    if (a >= (uintptr_t)&g_www_reqs[0] && a < (uintptr_t)&g_www_reqs[MAX_WWW_REQS]) {
        return (WwwReqObj *)obj;
    }
    return NULL;
}

static inline uint16_t rd16_le(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static inline uint32_t rd32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Read an uncompressed (STORED) entry directly from the 4KB-aligned OBB ZIP */
static int read_obb_zip_entry(const char *entry_name, uint8_t **out_buf, size_t *out_len) {
    *out_buf = NULL;
    *out_len = 0;
    SceUID fd = sceIoOpen(DATA_PATH "main.29.com.kerosenegames.bsep1free.obb", SCE_O_RDONLY, 0);
    if (fd < 0) return -1;
    SceOff fsz = sceIoLseek(fd, 0, SCE_SEEK_END);
    if (fsz < 22) { sceIoClose(fd); return -1; }

    size_t tail_sz = (fsz > 65558) ? 65558u : (size_t)fsz;
    uint8_t *tail = (uint8_t *)malloc(tail_sz);
    if (!tail) { sceIoClose(fd); return -1; }
    sceIoLseek(fd, fsz - (SceOff)tail_sz, SCE_SEEK_SET);
    int rd = sceIoRead(fd, tail, (SceSize)tail_sz);
    if (rd < 22) { free(tail); sceIoClose(fd); return -1; }

    int eocd = -1;
    for (int i = rd - 22; i >= 0; i--) {
        if (tail[i] == 0x50 && tail[i+1] == 0x4b && tail[i+2] == 0x05 && tail[i+3] == 0x06) {
            eocd = i;
            break;
        }
    }
    if (eocd < 0) { free(tail); sceIoClose(fd); return -1; }
    uint32_t cd_size = rd32_le(tail + eocd + 12);
    uint32_t cd_off  = rd32_le(tail + eocd + 16);
    free(tail);

    uint8_t *cd = (uint8_t *)malloc(cd_size);
    if (!cd) { sceIoClose(fd); return -1; }
    sceIoLseek(fd, (SceOff)cd_off, SCE_SEEK_SET);
    int cd_rd = sceIoRead(fd, cd, (SceSize)cd_size);
    if (cd_rd < (int)cd_size) { free(cd); sceIoClose(fd); return -1; }

    size_t target_len = strlen(entry_name);
    uint32_t pos = 0;
    int found = 0;
    uint32_t local_off = 0, uncomp_sz = 0;
    while (pos + 46 <= cd_size) {
        if (rd32_le(cd + pos) != 0x02014b50u) break;
        uint16_t comp    = rd16_le(cd + pos + 10);
        uint32_t usz     = rd32_le(cd + pos + 24);
        uint16_t fn_len  = rd16_le(cd + pos + 28);
        uint16_t ex_len  = rd16_le(cd + pos + 30);
        uint16_t cm_len  = rd16_le(cd + pos + 32);
        uint32_t lhoff   = rd32_le(cd + pos + 42);
        if (pos + 46u + fn_len <= cd_size && fn_len == target_len &&
            memcmp(cd + pos + 46, entry_name, target_len) == 0 && comp == 0) {
            local_off = lhoff;
            uncomp_sz = usz;
            found = 1;
            break;
        }
        pos += 46u + fn_len + ex_len + cm_len;
    }
    free(cd);
    if (!found) { sceIoClose(fd); return -1; }

    uint8_t lh[30];
    sceIoLseek(fd, (SceOff)local_off, SCE_SEEK_SET);
    if (sceIoRead(fd, lh, 30) != 30 || rd32_le(lh) != 0x04034b50u) { sceIoClose(fd); return -1; }
    uint32_t data_off = local_off + 30u + rd16_le(lh + 26) + rd16_le(lh + 28);
    uint8_t *buf = (uint8_t *)malloc(uncomp_sz ? uncomp_sz : 1u);
    if (!buf) { sceIoClose(fd); return -1; }
    sceIoLseek(fd, (SceOff)data_off, SCE_SEEK_SET);
    size_t got = 0;
    while (got < uncomp_sz) {
        int r = sceIoRead(fd, buf + got, (SceSize)(uncomp_sz - got));
        if (r <= 0) break;
        got += (size_t)r;
    }
    sceIoClose(fd);
    if (got != uncomp_sz) { free(buf); return -1; }
    *out_buf = buf;
    *out_len = uncomp_sz;
    return 0;
}

static jstring make_jstr(const char *s);
static jclass  intern_class(const char *name);

typedef jboolean (*www_header_cb_fn)(JNIEnv *, jclass, jint, jstring);
typedef jboolean (*www_read_cb_fn)(JNIEnv *, jclass, jint, jbyteArray, jint);
typedef void     (*www_error_cb_fn)(JNIEnv *, jclass, jint, jstring);
typedef void     (*www_done_cb_fn)(JNIEnv *, jclass, jint);

static int www_worker_thread(SceSize args, void *argp) {
    (void)args;
    WwwReqObj *req = *(WwwReqObj **)argp;
    /* Let AndroidWWW::AndroidWWW finish storing m_JavaObject & URL before firing callbacks */
    sceKernelDelayThread(2000);
    jclass www_cls = (jclass)intern_class("com/unity3d/player/WWW");
    www_header_cb_fn fn_hdr  = (www_header_cb_fn)unity_jni_get_native("headerCallback");
    www_read_cb_fn   fn_read = (www_read_cb_fn)unity_jni_get_native("readCallback");
    www_error_cb_fn  fn_err  = (www_error_cb_fn)unity_jni_get_native("errorCallback");
    www_done_cb_fn   fn_done = (www_done_cb_fn)unity_jni_get_native("doneCallback");

    LOGI("[WWW] Handling url=\"%s\" ptr=0x%x (hdr=%p rd=%p err=%p done=%p)",
         req->url, (unsigned)req->native_ptr,
         (void *)fn_hdr, (void *)fn_read, (void *)fn_err, (void *)fn_done);

    uint8_t *payload = NULL;
    size_t   plen    = 0;
    int      ok      = 0;

    const char *bang = strstr(req->url, "!/");
    if (strncmp(req->url, "jar:file://", 11) == 0 && bang) {
        const char *entry = bang + 2;
        if (strstr(entry, "Video/") || strstr(entry, ".mov") || strstr(entry, ".mp4")) {
            /* Fast 16-byte dummy payload so BsIntroVideo skips 20 MB video extraction cleanly */
            static const uint8_t kDummyVid[16] = "PSVITA_SKIP_VID";
            payload = (uint8_t *)malloc(sizeof(kDummyVid));
            if (payload) {
                memcpy(payload, kDummyVid, sizeof(kDummyVid));
                plen = sizeof(kDummyVid);
                ok = 1;
                LOGI("[WWW] Video asset \"%s\" -> fast 16B stub", entry);
            }
        } else {
            if (read_obb_zip_entry(entry, &payload, &plen) == 0) {
                ok = 1;
                LOGI("[WWW] Loaded OBB entry \"%s\" (%u B)", entry, (unsigned)plen);
            } else {
                LOGW("[WWW] OBB entry not found: \"%s\"", entry);
            }
        }
    } else if (strncmp(req->url, "file://", 7) == 0) {
        const char *fpath = req->url + 7;
        char mapped[512];
        extern void bionic_io_remap_path(const char *in, char *out, size_t out_sz);
        bionic_io_remap_path(fpath, mapped, sizeof(mapped));
        SceUID fd = sceIoOpen(mapped, SCE_O_RDONLY, 0);
        if (fd >= 0) {
            SceOff sz = sceIoLseek(fd, 0, SCE_SEEK_END);
            sceIoLseek(fd, 0, SCE_SEEK_SET);
            if (sz >= 0 && sz <= 16 * 1024 * 1024) {
                payload = (uint8_t *)malloc((size_t)(sz ? sz : 1));
                if (payload) {
                    int r = (sz > 0) ? sceIoRead(fd, payload, (SceSize)sz) : 0;
                    if (r == (int)sz) { plen = (size_t)sz; ok = 1; }
                }
            }
            sceIoClose(fd);
        }
    }

    if (ok && payload) {
        if (fn_hdr) {
            char hdrs[128];
            snprintf(hdrs, sizeof(hdrs), "HTTP/1.1 200 OK\r\ncontent-length: %u\r\n", (unsigned)plen);
            fn_hdr(&jni, www_cls, (jint)req->native_ptr, make_jstr(hdrs));
        }
        if (fn_read && plen > 0) {
            const size_t chunk_max = 32768u;
            size_t off = 0;
            while (off < plen) {
                size_t n = plen - off;
                if (n > chunk_max) n = chunk_max;
                jbyteArray jarr = jni->NewByteArray(&jni, (jsize)n);
                if (!jarr) break;
                jni->SetByteArrayRegion(&jni, jarr, 0, (jsize)n, (const jbyte *)(payload + off));
                jboolean stop = fn_read(&jni, www_cls, (jint)req->native_ptr, jarr, (jint)n);
                off += n;
                if (stop) break;
            }
        }
        if (fn_done) fn_done(&jni, www_cls, (jint)req->native_ptr);
    } else {
        if (fn_err)  fn_err(&jni, www_cls, (jint)req->native_ptr, make_jstr("Offline mode on PS Vita"));
        if (fn_done) fn_done(&jni, www_cls, (jint)req->native_ptr);
    }
    free(payload);
    __atomic_store_n(&req->alive, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&req->in_use, 0, __ATOMIC_RELEASE);
    return 0;
}

static jthrowable g_pending_exc = NULL;
static volatile int g_video_pulse_pending = 0;

int unity_jni_consume_video_pulse(void) {
    return __atomic_exchange_n(&g_video_pulse_pending, 0, __ATOMIC_ACQ_REL);
}

jobject unity_jni_get_unity_player(void) { return (jobject)&g_obj_unity_player; }
jobject unity_jni_get_context(void)      { return (jobject)&g_obj_context; }
jobject unity_jni_get_fmod_device(void)  { return (jobject)&g_obj_fmod_device; }

static jstring make_jstr(const char *s) {
    return jni->NewStringUTF(&jni, s ? s : "");
}

static jclass intern_class(const char *name) {
    if (!name) return NULL;
    for (int i = 0; i < g_num_classes; i++) {
        if (strcmp(g_class_pool[i], name) == 0) return (jclass)g_class_pool[i];
    }
    if (g_num_classes < MAX_INTERNED_CLASSES) {
        snprintf(g_class_pool[g_num_classes], sizeof(g_class_pool[0]), "%s", name);
        LOGI("[JNI] FindClass(\"%s\")", name);
        return (jclass)g_class_pool[g_num_classes++];
    }
    return (jclass)g_class_pool[0];
}

/* --- Object-returning JNI methods --- */
static jobject m_getPackageName(jmethodID id, va_list args) { (void)id;(void)args; return make_jstr("com.kerosenegames.bsep1free"); }
static jobject m_getFilesDir(jmethodID id, va_list args)    { (void)id;(void)args; return make_jstr("/data/data/com.kerosenegames.bsep1free/files"); }
static jobject m_getCacheDir(jmethodID id, va_list args)    { (void)id;(void)args; return make_jstr("/data/data/com.kerosenegames.bsep1free/cache"); }
static jobject m_getDeviceUID(jmethodID id, va_list args)   { (void)id;(void)args; return make_jstr("PSVITA-BSLG00001-0001"); }
static jobject m_getLocaleDefault(jmethodID id, va_list args) { (void)id;(void)args; return (jobject)&g_obj_locale; }
static jobject m_getISO3Language(jmethodID id, va_list args)  { (void)id;(void)args; return make_jstr("eng"); }
static jobject m_getKeyCharMap(jmethodID id, va_list args)    { (void)id;(void)args; return (jobject)&g_obj_keymap; }
static jobject m_getDisplaySize(jmethodID id, va_list args) {
    (void)id;(void)args;
    jintArray arr = jni->NewIntArray(&jni, 2);
    jint dims[2] = { 960, 544 };
    jni->SetIntArrayRegion(&jni, arr, 0, 2, dims);
    return (jobject)arr;
}
static jobject m_getConnectedJoysticks(jmethodID id, va_list args) {
    (void)id;(void)args;
    jintArray arr = jni->NewIntArray(&jni, 1);
    jint ids[1] = { 1 };
    jni->SetIntArrayRegion(&jni, arr, 0, 1, ids);
    return (jobject)arr;
}
static jobject m_getJoystickName(jmethodID id, va_list args) {
    (void)id;(void)args;
    return make_jstr("PS Vita Controller");
}
static jobject m_getJoystickAxes(jmethodID id, va_list args) {
    (void)id;(void)args;
    /* 5 axes matching Bladeslinger mainData: Left X/Y (0,1), Z (2), Right X/Y (3,4) */
    jintArray arr = jni->NewIntArray(&jni, 5);
    jint axes[5] = { 0, 1, 2, 11, 14 };
    jni->SetIntArrayRegion(&jni, arr, 0, 5, axes);
    return (jobject)arr;
}
static jobject m_getCPUType(jmethodID id, va_list args) {
    (void)id;(void)args;
    return make_jstr("ARMv7 VFPv3 NEON");
}
static jobject m_initCamera(jmethodID id, va_list args) { (void)id;(void)args; return NULL; }

static void rel_jstr(jstring js, const char *s) {
    if (js && s) jni->ReleaseStringUTFChars(&jni, js, (char *)s);
}

static jobject m_prefsGetString(jmethodID id, va_list args) {
    (void)id;
    jstring jkey = va_arg(args, jstring);
    jstring jdef = va_arg(args, jstring);
    const char *key = jkey ? jni->GetStringUTFChars(&jni, jkey, NULL) : "";
    const char *def = jdef ? jni->GetStringUTFChars(&jni, jdef, NULL) : "";
    const char *val = prefs_store_get_string(key, def);
    jstring res = make_jstr(val);
    rel_jstr(jkey, key);
    rel_jstr(jdef, def);
    return (jobject)res;
}

static jobject m_genericObj(jmethodID id, va_list args) {
    (void)id;(void)args;
    return (jobject)&g_obj_generic;
}
static jobject m_nullObj(jmethodID id, va_list args) { (void)id;(void)args; return NULL; }
static jobject m_emptyStr(jmethodID id, va_list args) { (void)id;(void)args; return make_jstr(""); }

static jobject m_classForName(jmethodID id, va_list args) {
    (void)id;
    jstring jname = va_arg(args, jstring);
    const char *name = jname ? jni->GetStringUTFChars(&jni, jname, NULL) : "";
    char norm[128];
    snprintf(norm, sizeof(norm), "%s", name ? name : "java/lang/Object");
    for (char *p = norm; *p; p++) if (*p == '.') *p = '/';
    rel_jstr(jname, name);
    return (jobject)intern_class(norm);
}

static jobject m_getApplicationContext(jmethodID id, va_list args) {
    (void)id;(void)args;
    return (jobject)&g_obj_context;
}

static jobject m_getClass(jmethodID id, va_list args) {
    (void)id;(void)args;
    return (jobject)my_GetObjectClass(&jni, fjni_cur_this);
}

static jobject m_getName(jmethodID id, va_list args) {
    (void)id;(void)args;
    uintptr_t a = (uintptr_t)fjni_cur_this;
    if (a >= (uintptr_t)&g_class_pool[0] && a < (uintptr_t)&g_class_pool[MAX_INTERNED_CLASSES]) {
        return make_jstr((const char *)fjni_cur_this);
    }
    return make_jstr("java.lang.Object");
}

static jobject m_reflGetMethodID(jmethodID id, va_list args) {
    (void)id;
    jclass cls = va_arg(args, jclass);
    jstring jname = va_arg(args, jstring);
    jstring jsig  = va_arg(args, jstring);
    int is_static = va_arg(args, int);
    const char *name = jname ? jni->GetStringUTFChars(&jni, jname, NULL) : "";
    const char *sig  = jsig  ? jni->GetStringUTFChars(&jni, jsig, NULL)  : "()V";
    jmethodID mid = my_GetMethodID_impl(&jni, cls, name, sig, is_static);
    rel_jstr(jname, name);
    rel_jstr(jsig, sig);
    int slot = g_num_reflected_methods % MAX_REFLECTED;
    g_num_reflected_methods++;
    g_reflected_methods[slot].magic = MAGIC_REFL_METHOD;
    g_reflected_methods[slot].id    = (intptr_t)mid;
    return (jobject)&g_reflected_methods[slot];
}

static jobject m_reflGetFieldID(jmethodID id, va_list args) {
    (void)id;
    jclass cls = va_arg(args, jclass);
    jstring jname = va_arg(args, jstring);
    jstring jsig  = va_arg(args, jstring);
    int is_static = va_arg(args, int);
    const char *name = jname ? jni->GetStringUTFChars(&jni, jname, NULL) : "";
    const char *sig  = jsig  ? jni->GetStringUTFChars(&jni, jsig, NULL)  : "Ljava/lang/String;";
    jfieldID fid = my_GetFieldID_impl(&jni, cls, name, sig, is_static);
    rel_jstr(jname, name);
    rel_jstr(jsig, sig);
    int slot = g_num_reflected_fields % MAX_REFLECTED;
    g_num_reflected_fields++;
    g_reflected_fields[slot].magic = MAGIC_REFL_FIELD;
    g_reflected_fields[slot].id    = (intptr_t)fid;
    return (jobject)&g_reflected_fields[slot];
}

/* --- Int-returning JNI methods --- */
static jint m_getDeviceOrientation(jmethodID id, va_list args) { (void)id;(void)args; return 3; /* LandscapeLeft */ }
static jint m_getTotalMemory(jmethodID id, va_list args)       { (void)id;(void)args; return 512; /* 512 MB */ }
static jint m_getInternetReach(jmethodID id, va_list args)     { (void)id;(void)args; return 0; /* Offline */ }
static jint m_getNumCameras(jmethodID id, va_list args)        { (void)id;(void)args; return 0; }
static jint m_getScreenTimeout(jmethodID id, va_list args)     { (void)id;(void)args; return -1; }
static jint m_getAndroidAPIVersion(jmethodID id, va_list args) { (void)id;(void)args; return 16; /* Android 4.1 JellyBean */ }
static jint m_keyMapGet(jmethodID id, va_list args)            { (void)id;(void)args; return 0; }
static jint m_prefsGetInt(jmethodID id, va_list args) {
    (void)id;
    jstring jkey = va_arg(args, jstring);
    jint def = va_arg(args, jint);
    const char *key = jkey ? jni->GetStringUTFChars(&jni, jkey, NULL) : "";
    int val = prefs_store_get_int(key, (int)def);
    rel_jstr(jkey, key);
    return (jint)val;
}
static jint m_retZeroI(jmethodID id, va_list args) { (void)id;(void)args; return 0; }

/* --- Float-returning JNI methods --- */
static jfloat m_getScreenDPI(jmethodID id, va_list args) { (void)id;(void)args; return 220.0f; /* PS Vita 5" 960x544 */ }
static jfloat m_prefsGetFloat(jmethodID id, va_list args) {
    (void)id;
    jstring jkey = va_arg(args, jstring);
    double def = va_arg(args, double);
    const char *key = jkey ? jni->GetStringUTFChars(&jni, jkey, NULL) : "";
    float val = prefs_store_get_float(key, (float)def);
    rel_jstr(jkey, key);
    return (jfloat)val;
}
static jfloat m_retZeroF(jmethodID id, va_list args) { (void)id;(void)args; return 0.0f; }

/* --- Long-returning JNI methods --- */
static jlong m_uptimeMillis(jmethodID id, va_list args) {
    (void)id;(void)args;
    return (jlong)(sceKernelGetProcessTimeWide() / 1000ULL);
}

/* --- Boolean-returning JNI methods --- */
static jboolean m_retFalse(jmethodID id, va_list args) { (void)id;(void)args; return JNI_FALSE; }
static jboolean m_retTrue(jmethodID id, va_list args)  { (void)id;(void)args; return JNI_TRUE; }
static jboolean m_isAlive(jmethodID id, va_list args) {
    (void)id;(void)args;
    WwwReqObj *req = as_www_obj(fjni_cur_this);
    if (req) return __atomic_load_n(&req->alive, __ATOMIC_ACQUIRE) ? JNI_TRUE : JNI_FALSE;
    return JNI_FALSE;
}
static jboolean m_fmodIsRunning(jmethodID id, va_list args) {
    (void)id;(void)args;
    return fmod_vita_is_running() ? JNI_TRUE : JNI_FALSE;
}
static jboolean m_prefsSetInt(jmethodID id, va_list args) {
    (void)id;
    jstring jkey = va_arg(args, jstring);
    jint val = va_arg(args, jint);
    const char *key = jkey ? jni->GetStringUTFChars(&jni, jkey, NULL) : "";
    prefs_store_set_int(key, (int)val);
    rel_jstr(jkey, key);
    return JNI_TRUE;
}
static jboolean m_prefsSetFloat(jmethodID id, va_list args) {
    (void)id;
    jstring jkey = va_arg(args, jstring);
    double val = va_arg(args, double);
    const char *key = jkey ? jni->GetStringUTFChars(&jni, jkey, NULL) : "";
    prefs_store_set_float(key, (float)val);
    rel_jstr(jkey, key);
    return JNI_TRUE;
}
static jboolean m_prefsSetString(jmethodID id, va_list args) {
    (void)id;
    jstring jkey = va_arg(args, jstring);
    jstring jval = va_arg(args, jstring);
    const char *key = jkey ? jni->GetStringUTFChars(&jni, jkey, NULL) : "";
    const char *val = jval ? jni->GetStringUTFChars(&jni, jval, NULL) : "";
    prefs_store_set_string(key, val);
    rel_jstr(jkey, key);
    rel_jstr(jval, val);
    return JNI_TRUE;
}
static jboolean m_prefsHasKey(jmethodID id, va_list args) {
    (void)id;
    jstring jkey = va_arg(args, jstring);
    const char *key = jkey ? jni->GetStringUTFChars(&jni, jkey, NULL) : "";
    int has = prefs_store_contains(key);
    rel_jstr(jkey, key);
    return has ? JNI_TRUE : JNI_FALSE;
}

/* --- Void-returning JNI methods --- */
static void m_noopVoid(jmethodID id, va_list args) { (void)id;(void)args; }
static void m_showVideoPlayer(jmethodID id, va_list args) {
    (void)id;
    jstring jpath = va_arg(args, jstring);
    const char *path = jpath ? jni->GetStringUTFChars(&jni, jpath, NULL) : "(null)";
    LOGI("[VIDEO] showVideoPlayer(\"%s\") -> completed cleanly (queuing OnApplicationPause pulse)", path);
    rel_jstr(jpath, path);
    __atomic_store_n(&g_video_pulse_pending, 1, __ATOMIC_RELEASE);
}
static void start_www_request(WwwReqObj *req) {
    if (!req) return;
    __atomic_store_n(&req->alive, 1, __ATOMIC_RELEASE);
    SceUID th = sceKernelCreateThread("bs_www", www_worker_thread, 0x10000100, 0x20000, 0, 0, NULL);
    if (th >= 0) {
        WwwReqObj *p = req;
        sceKernelStartThread(th, sizeof(p), &p);
    } else {
        __atomic_store_n(&req->alive, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&req->in_use, 0, __ATOMIC_RELEASE);
    }
}

static void m_wwwJoin(jmethodID id, va_list args) {
    (void)id;(void)args;
    WwwReqObj *req = as_www_obj(fjni_cur_this);
    if (!req) return;
    for (int i = 0; i < 5000 && __atomic_load_n(&req->alive, __ATOMIC_ACQUIRE); i++) {
        sceKernelDelayThread(1000);
    }
}

static void m_fmodStart(jmethodID id, va_list args) {
    (void)id;(void)args;
    WwwReqObj *req = as_www_obj(fjni_cur_this);
    if (req) return; /* already started in WWW.<init> */
    fmod_vita_start(fjni_cur_this ? fjni_cur_this : (jobject)&g_obj_fmod_device);
}
static void m_fmodStop(jmethodID id, va_list args)  { (void)id;(void)args; fmod_vita_stop(); }
static void m_fmodClose(jmethodID id, va_list args) { (void)id;(void)args; fmod_vita_close(); }
static void m_prefsDeleteKey(jmethodID id, va_list args) {
    (void)id;
    jstring jkey = va_arg(args, jstring);
    const char *key = jkey ? jni->GetStringUTFChars(&jni, jkey, NULL) : "";
    prefs_store_remove(key);
    rel_jstr(jkey, key);
}
static void m_prefsDeleteAll(jmethodID id, va_list args) { (void)id;(void)args; prefs_store_clear(); }
static void m_prefsSync(jmethodID id, va_list args)      { (void)id;(void)args; prefs_store_save(); }

/* --- FalsoJNI method & field tables --- */
enum {
    MID_NOOP_VOID = 1,
    MID_RET_ZERO_I,
    MID_RET_ZERO_F,
    MID_RET_FALSE,
    MID_RET_TRUE,
    MID_IS_ALIVE,
    MID_GENERIC_OBJ,
    MID_NULL_OBJ,
    MID_EMPTY_STR,
    MID_GET_PKG_NAME,
    MID_GET_FILES_DIR,
    MID_GET_CACHE_DIR,
    MID_GET_DEV_UID,
    MID_GET_LOCALE_DEF,
    MID_GET_ISO3_LANG,
    MID_GET_KEYMAP,
    MID_KEYMAP_GET,
    MID_GET_DISP_SIZE,
    MID_GET_JOYSTICKS,
    MID_GET_JOY_NAME,
    MID_GET_JOY_AXES,
    MID_GET_ORIENT,
    MID_GET_TOTAL_MEM,
    MID_GET_CPU_TYPE,
    MID_GET_INTERNET,
    MID_GET_NUM_CAMS,
    MID_GET_TIMEOUT,
    MID_GET_API_VER,
    MID_GET_DPI,
    MID_UPTIME_MS,
    MID_SHOW_VIDEO,
    MID_FMOD_START,
    MID_FMOD_STOP,
    MID_FMOD_CLOSE,
    MID_FMOD_IS_RUN,
    MID_WWW_JOIN,
    MID_PREFS_SET_I,
    MID_PREFS_SET_F,
    MID_PREFS_SET_S,
    MID_PREFS_GET_I,
    MID_PREFS_GET_F,
    MID_PREFS_GET_S,
    MID_PREFS_HAS,
    MID_PREFS_DEL,
    MID_PREFS_DEL_ALL,
    MID_PREFS_SYNC,
    MID_INIT_CAMERA,
    MID_CLASS_FOR_NAME,
    MID_GET_APP_CTX,
    MID_GET_CLASS,
    MID_GET_NAME,
    MID_REFL_GET_MID,
    MID_REFL_GET_FID,
};

enum {
    FID_SDK_INT = 1,
    FID_ZERO_INT,
    FID_MODEL,
    FID_RELEASE,
    FID_BRAND,
    FID_DEVICE,
    FID_MANUFACTURER,
    FID_PRODUCT,
    FID_INCREMENTAL,
    FID_ID,
    FID_DISPLAY,
    FID_FINGERPRINT,
    FID_HARDWARE,
    FID_CPU_ABI,
    FID_EMPTY_STR,
    FID_UNITY_PLAYER,
};

NameToMethodID nameToMethodId[] = {
    { MID_GET_PKG_NAME,   "getPackageName",            METHOD_TYPE_OBJECT },
    { MID_GET_FILES_DIR,  "getFilesDir",               METHOD_TYPE_OBJECT },
    { MID_GET_CACHE_DIR,  "getCacheDir",               METHOD_TYPE_OBJECT },
    { MID_GET_DEV_UID,    "getDeviceUniqueIdentifier", METHOD_TYPE_OBJECT },
    { MID_GET_LOCALE_DEF, "getDefault",                METHOD_TYPE_OBJECT },
    { MID_GET_ISO3_LANG,  "getISO3Language",           METHOD_TYPE_OBJECT },
    { MID_GET_KEYMAP,     "load",                      METHOD_TYPE_OBJECT },
    { MID_KEYMAP_GET,     "get",                       METHOD_TYPE_INT    },
    { MID_GET_DISP_SIZE,  "getDisplaySize",            METHOD_TYPE_OBJECT },
    { MID_GET_JOYSTICKS,  "getConnectedJoysticks",     METHOD_TYPE_OBJECT },
    { MID_GET_JOY_NAME,   "getJoystickName",           METHOD_TYPE_OBJECT },
    { MID_GET_JOY_AXES,   "getJoystickAxes",           METHOD_TYPE_OBJECT },
    { MID_INIT_CAMERA,    "initCamera",                METHOD_TYPE_OBJECT },
    { MID_GET_ORIENT,     "getDeviceOrientation",      METHOD_TYPE_INT    },
    { MID_GET_ORIENT,     "getOrientation",            METHOD_TYPE_INT    },
    { MID_GET_TOTAL_MEM,  "getTotalMemory",            METHOD_TYPE_INT    },
    { MID_GET_CPU_TYPE,   "getCPUType",                METHOD_TYPE_OBJECT },
    { MID_GET_INTERNET,   "getInternetReachability",   METHOD_TYPE_INT    },
    { MID_GET_NUM_CAMS,   "getNumCameras",             METHOD_TYPE_INT    },
    { MID_GET_TIMEOUT,    "getScreenTimeout",          METHOD_TYPE_INT    },
    { MID_GET_API_VER,    "getAndroidAPIVersion",      METHOD_TYPE_INT    },
    { MID_GET_DPI,        "getScreenDPI",              METHOD_TYPE_FLOAT  },
    { MID_RET_ZERO_F,     "getGyroUpdateDelay",        METHOD_TYPE_FLOAT  },
    { MID_UPTIME_MS,      "uptimeMillis",              METHOD_TYPE_LONG   },
    { MID_SHOW_VIDEO,     "showVideoPlayer",           METHOD_TYPE_VOID   },
    { MID_FMOD_START,     "start",                     METHOD_TYPE_VOID   },
    { MID_FMOD_STOP,      "stop",                      METHOD_TYPE_VOID   },
    { MID_FMOD_CLOSE,     "close",                     METHOD_TYPE_VOID   },
    { MID_FMOD_IS_RUN,    "isRunning",                 METHOD_TYPE_BOOLEAN },
    { MID_PREFS_SET_I,    "SetInt",                    METHOD_TYPE_BOOLEAN },
    { MID_PREFS_SET_F,    "SetFloat",                  METHOD_TYPE_BOOLEAN },
    { MID_PREFS_SET_S,    "SetString",                 METHOD_TYPE_BOOLEAN },
    { MID_PREFS_GET_I,    "GetInt",                    METHOD_TYPE_INT    },
    { MID_PREFS_GET_F,    "GetFloat",                  METHOD_TYPE_FLOAT  },
    { MID_PREFS_GET_S,    "GetString",                 METHOD_TYPE_OBJECT },
    { MID_PREFS_HAS,      "HasKey",                    METHOD_TYPE_BOOLEAN },
    { MID_PREFS_DEL,      "DeleteKey",                 METHOD_TYPE_VOID   },
    { MID_PREFS_DEL_ALL,  "DeleteAll",                 METHOD_TYPE_VOID   },
    { MID_PREFS_SYNC,     "Sync",                      METHOD_TYPE_VOID   },
    { MID_RET_TRUE,       "loadLibrary",               METHOD_TYPE_BOOLEAN },
    { MID_RET_FALSE,      "hasWakeLock",               METHOD_TYPE_BOOLEAN },
    { MID_RET_FALSE,      "getIsGyroAvailable",        METHOD_TYPE_BOOLEAN },
    { MID_RET_FALSE,      "getIsGyroEnabled",          METHOD_TYPE_BOOLEAN },
    { MID_RET_FALSE,      "isCompassEnabled",          METHOD_TYPE_BOOLEAN },
    { MID_RET_FALSE,      "isCameraFrontFacing",       METHOD_TYPE_BOOLEAN },
    { MID_RET_FALSE,      "Location_IsServiceEnabledByUser", METHOD_TYPE_BOOLEAN },
    { MID_RET_FALSE,      "isAmazonAppStore",          METHOD_TYPE_BOOLEAN },
    { MID_RET_FALSE,      "getBoolean",                METHOD_TYPE_BOOLEAN },
    { MID_IS_ALIVE,       "isAlive",                   METHOD_TYPE_BOOLEAN },
    { MID_NOOP_VOID,      "<init>",                    METHOD_TYPE_VOID   },
    { MID_NOOP_VOID,      "setOrientation",            METHOD_TYPE_VOID   },
    { MID_NOOP_VOID,      "showSoftInput",             METHOD_TYPE_VOID   },
    { MID_NOOP_VOID,      "hideSoftInput",             METHOD_TYPE_VOID   },
    { MID_NOOP_VOID,      "vibrate",                   METHOD_TYPE_VOID   },
    { MID_NOOP_VOID,      "setWakeLock",               METHOD_TYPE_VOID   },
    { MID_NOOP_VOID,      "openURL",                   METHOD_TYPE_VOID   },
    { MID_NOOP_VOID,      "setScreenSize",             METHOD_TYPE_VOID   },
    { MID_NOOP_VOID,      "setHideInputField",         METHOD_TYPE_VOID   },
    { MID_NOOP_VOID,      "startActivityIndicator",    METHOD_TYPE_VOID   },
    { MID_NOOP_VOID,      "stopActivityIndicator",     METHOD_TYPE_VOID   },
    { MID_NOOP_VOID,      "setGyroEnabled",            METHOD_TYPE_VOID   },
    { MID_NOOP_VOID,      "setGyroUpdateDelay",        METHOD_TYPE_VOID   },
    { MID_NOOP_VOID,      "setCompassEnabled",         METHOD_TYPE_VOID   },
    { MID_NOOP_VOID,      "closeCamera",               METHOD_TYPE_VOID   },
    { MID_NOOP_VOID,      "kill",                      METHOD_TYPE_VOID   },
    { MID_WWW_JOIN,       "join",                      METHOD_TYPE_VOID   },
    { MID_NOOP_VOID,      "forwardMotionEventToDalvik",METHOD_TYPE_VOID   },
    { MID_NOOP_VOID,      "Location_SetDesiredAccuracy", METHOD_TYPE_VOID },
    { MID_NOOP_VOID,      "Location_SetDistanceFilter",  METHOD_TYPE_VOID },
    { MID_NOOP_VOID,      "Location_StartUpdatingLocation", METHOD_TYPE_VOID },
    { MID_NOOP_VOID,      "Location_StopUpdatingLocation",  METHOD_TYPE_VOID },
    /* Third-party offline plugin methods (Prime31 / Amazon / Tapjoy / Nvidia) */
    { MID_GENERIC_OBJ,    "instance",                  METHOD_TYPE_OBJECT },
    { MID_GENERIC_OBJ,    "getTapjoyConnectInstance",  METHOD_TYPE_OBJECT },
    { MID_NOOP_VOID,      "init",                      METHOD_TYPE_VOID   },
    { MID_NOOP_VOID,      "requestTapjoyConnect",      METHOD_TYPE_VOID   },
    { MID_NOOP_VOID,      "reportInstall",             METHOD_TYPE_VOID   },
    { MID_NOOP_VOID,      "playMovie",                 METHOD_TYPE_VOID   },
    { MID_GENERIC_OBJ,    "put",                       METHOD_TYPE_OBJECT },
    { MID_CLASS_FOR_NAME, "forName",                   METHOD_TYPE_OBJECT },
    { MID_GET_APP_CTX,    "getApplicationContext",     METHOD_TYPE_OBJECT },
    { MID_GET_CLASS,      "getClass",                  METHOD_TYPE_OBJECT },
    { MID_GET_NAME,       "getName",                   METHOD_TYPE_OBJECT },
    { MID_REFL_GET_MID,   "getMethodID",               METHOD_TYPE_OBJECT },
    { MID_REFL_GET_FID,   "getFieldID",                METHOD_TYPE_OBJECT },
    { MID_REFL_GET_MID,   "getConstructorID",          METHOD_TYPE_OBJECT },
};

MethodsBoolean methodsBoolean[] = {
    { MID_RET_FALSE,   m_retFalse },
    { MID_RET_TRUE,    m_retTrue },
    { MID_IS_ALIVE,    m_isAlive },
    { MID_FMOD_IS_RUN, m_fmodIsRunning },
    { MID_PREFS_SET_I, m_prefsSetInt },
    { MID_PREFS_SET_F, m_prefsSetFloat },
    { MID_PREFS_SET_S, m_prefsSetString },
    { MID_PREFS_HAS,   m_prefsHasKey },
};
MethodsByte   methodsByte[]   = { { 0, NULL } };
MethodsChar   methodsChar[]   = { { 0, NULL } };
MethodsDouble methodsDouble[] = { { 0, NULL } };
MethodsFloat  methodsFloat[]  = {
    { MID_GET_DPI,     m_getScreenDPI },
    { MID_PREFS_GET_F, m_prefsGetFloat },
    { MID_RET_ZERO_F,  m_retZeroF },
};
MethodsInt    methodsInt[]    = {
    { MID_GET_ORIENT,    m_getDeviceOrientation },
    { MID_GET_TOTAL_MEM, m_getTotalMemory },
    { MID_GET_INTERNET,  m_getInternetReach },
    { MID_GET_NUM_CAMS,  m_getNumCameras },
    { MID_GET_TIMEOUT,   m_getScreenTimeout },
    { MID_GET_API_VER,   m_getAndroidAPIVersion },
    { MID_KEYMAP_GET,    m_keyMapGet },
    { MID_PREFS_GET_I,   m_prefsGetInt },
    { MID_RET_ZERO_I,    m_retZeroI },
};
MethodsLong   methodsLong[]   = { { MID_UPTIME_MS, m_uptimeMillis } };
MethodsShort  methodsShort[]  = { { 0, NULL } };
MethodsObject methodsObject[] = {
    { MID_GET_PKG_NAME,   m_getPackageName },
    { MID_GET_FILES_DIR,  m_getFilesDir },
    { MID_GET_CACHE_DIR,  m_getCacheDir },
    { MID_GET_DEV_UID,    m_getDeviceUID },
    { MID_GET_LOCALE_DEF, m_getLocaleDefault },
    { MID_GET_ISO3_LANG,  m_getISO3Language },
    { MID_GET_KEYMAP,     m_getKeyCharMap },
    { MID_GET_DISP_SIZE,  m_getDisplaySize },
    { MID_GET_JOYSTICKS,  m_getConnectedJoysticks },
    { MID_GET_JOY_NAME,   m_getJoystickName },
    { MID_GET_JOY_AXES,   m_getJoystickAxes },
    { MID_GET_CPU_TYPE,   m_getCPUType },
    { MID_INIT_CAMERA,    m_initCamera },
    { MID_PREFS_GET_S,    m_prefsGetString },
    { MID_GENERIC_OBJ,    m_genericObj },
    { MID_NULL_OBJ,       m_nullObj },
    { MID_EMPTY_STR,      m_emptyStr },
    { MID_CLASS_FOR_NAME, m_classForName },
    { MID_GET_APP_CTX,    m_getApplicationContext },
    { MID_GET_CLASS,      m_getClass },
    { MID_GET_NAME,       m_getName },
    { MID_REFL_GET_MID,   m_reflGetMethodID },
    { MID_REFL_GET_FID,   m_reflGetFieldID },
};
MethodsVoid   methodsVoid[]   = {
    { MID_NOOP_VOID,     m_noopVoid },
    { MID_SHOW_VIDEO,    m_showVideoPlayer },
    { MID_FMOD_START,    m_fmodStart },
    { MID_FMOD_STOP,     m_fmodStop },
    { MID_FMOD_CLOSE,    m_fmodClose },
    { MID_WWW_JOIN,      m_wwwJoin },
    { MID_PREFS_DEL,     m_prefsDeleteKey },
    { MID_PREFS_DEL_ALL, m_prefsDeleteAll },
    { MID_PREFS_SYNC,    m_prefsSync },
};

NameToFieldID nameToFieldId[] = {
    { FID_SDK_INT,      "SDK_INT",         FIELD_TYPE_INT    },
    { FID_MODEL,        "MODEL",           FIELD_TYPE_OBJECT },
    { FID_RELEASE,      "RELEASE",         FIELD_TYPE_OBJECT },
    { FID_BRAND,        "BRAND",           FIELD_TYPE_OBJECT },
    { FID_DEVICE,       "DEVICE",          FIELD_TYPE_OBJECT },
    { FID_MANUFACTURER, "MANUFACTURER",    FIELD_TYPE_OBJECT },
    { FID_PRODUCT,      "PRODUCT",         FIELD_TYPE_OBJECT },
    { FID_INCREMENTAL,  "INCREMENTAL",     FIELD_TYPE_OBJECT },
    { FID_ID,           "ID",              FIELD_TYPE_OBJECT },
    { FID_DISPLAY,      "DISPLAY",         FIELD_TYPE_OBJECT },
    { FID_FINGERPRINT,  "FINGERPRINT",     FIELD_TYPE_OBJECT },
    { FID_HARDWARE,     "HARDWARE",        FIELD_TYPE_OBJECT },
    { FID_CPU_ABI,      "CPU_ABI",         FIELD_TYPE_OBJECT },
    { FID_CPU_ABI,      "CPU_ABI2",        FIELD_TYPE_OBJECT },
    { FID_EMPTY_STR,    "HOST",            FIELD_TYPE_OBJECT },
    { FID_EMPTY_STR,    "TAGS",            FIELD_TYPE_OBJECT },
    { FID_EMPTY_STR,    "TYPE",            FIELD_TYPE_OBJECT },
    { FID_EMPTY_STR,    "USER",            FIELD_TYPE_OBJECT },
    { FID_EMPTY_STR,    "BOARD",           FIELD_TYPE_OBJECT },
    { FID_EMPTY_STR,    "BOOTLOADER",      FIELD_TYPE_OBJECT },
    { FID_EMPTY_STR,    "SERIAL",          FIELD_TYPE_OBJECT },
    { FID_EMPTY_STR,    "CODENAME",        FIELD_TYPE_OBJECT },
    { FID_UNITY_PLAYER, "mUnityPlayer",    FIELD_TYPE_OBJECT },
    { FID_UNITY_PLAYER, "currentActivity", FIELD_TYPE_OBJECT },
};

FieldsBoolean fieldsBoolean[] = { { 0, JNI_FALSE } };
FieldsByte    fieldsByte[]    = { { 0, 0 } };
FieldsChar    fieldsChar[]    = { { 0, 0 } };
FieldsDouble  fieldsDouble[]  = { { 0, 0.0 } };
FieldsFloat   fieldsFloat[]   = { { 0, 0.0f } };
FieldsInt     fieldsInt[]     = { { FID_SDK_INT, 16 }, { FID_ZERO_INT, 0 } };
FieldsLong    fieldsLong[]    = { { 0, 0 } };
FieldsShort   fieldsShort[]   = { { 0, 0 } };
FieldsObject  fieldsObject[]  = {
    { FID_MODEL,        NULL },
    { FID_RELEASE,      NULL },
    { FID_BRAND,        NULL },
    { FID_DEVICE,       NULL },
    { FID_MANUFACTURER, NULL },
    { FID_PRODUCT,      NULL },
    { FID_INCREMENTAL,  NULL },
    { FID_ID,           NULL },
    { FID_DISPLAY,      NULL },
    { FID_FINGERPRINT,  NULL },
    { FID_HARDWARE,     NULL },
    { FID_CPU_ABI,      NULL },
    { FID_EMPTY_STR,    NULL },
    { FID_UNITY_PLAYER, NULL },
};

__FALSOJNI_IMPL_CONTAINER_SIZES

/* --- Custom JNIEnv overrides --- */
static jclass my_FindClass(JNIEnv *env, const char *name) {
    (void)env;
    return intern_class(name);
}

static jint my_RegisterNatives(JNIEnv *env, jclass clazz, const JNINativeMethod *methods, jint nMethods) {
    (void)env;
    const char *cls = clazz ? (const char *)clazz : "?";
    LOGI("[JNI] RegisterNatives(%s, %d methods)", cls, (int)nMethods);
    for (int i = 0; i < nMethods && g_num_natives < MAX_NATIVE_METHODS; i++) {
        snprintf(g_natives[g_num_natives].name, sizeof(g_natives[0].name), "%s", methods[i].name ? methods[i].name : "");
        snprintf(g_natives[g_num_natives].sig,  sizeof(g_natives[0].sig),  "%s", methods[i].signature ? methods[i].signature : "");
        g_natives[g_num_natives].fnPtr = methods[i].fnPtr;
        g_num_natives++;
    }
    return JNI_OK;
}

static jmethodID my_GetMethodID_impl(JNIEnv *env, jclass clazz, const char *name, const char *sig, int is_static) {
    (void)env;
    const char *cls = clazz ? (const char *)clazz : "?";
    if (!name) return (jmethodID)MID_NOOP_VOID;

    /* Match signature return type cleanly for fallback when method isn't explicitly listed */
    for (size_t i = 0; i < sizeof(nameToMethodId) / sizeof(nameToMethodId[0]); i++) {
        if (strcmp(nameToMethodId[i].name, name) == 0) {
            return (jmethodID)(intptr_t)nameToMethodId[i].id;
        }
    }

    const char *ret = sig ? strchr(sig, ')') : NULL;
    char rch = (ret && ret[1]) ? ret[1] : 'V';
    LOGI("[JNI] Fallback %s(%s.%s %s)", is_static ? "GetStaticMethodID" : "GetMethodID",
         cls, name, sig ? sig : "");
    switch (rch) {
        case 'Z': return (jmethodID)MID_RET_FALSE;
        case 'I': return (jmethodID)MID_RET_ZERO_I;
        case 'F': return (jmethodID)MID_RET_ZERO_F;
        case 'J': return (jmethodID)MID_UPTIME_MS;
        case 'L':
        case '[': return (sig && strstr(ret, "Ljava/lang/String;")) ? (jmethodID)MID_EMPTY_STR : (jmethodID)MID_GENERIC_OBJ;
        default:  return (jmethodID)MID_NOOP_VOID;
    }
}

static jmethodID my_GetMethodID(JNIEnv *env, jclass clazz, const char *name, const char *sig) {
    return my_GetMethodID_impl(env, clazz, name, sig, 0);
}
static jmethodID my_GetStaticMethodID(JNIEnv *env, jclass clazz, const char *name, const char *sig) {
    return my_GetMethodID_impl(env, clazz, name, sig, 1);
}

static jobject my_NewObjectV(JNIEnv *env, jclass clazz, jmethodID methodID, va_list args) {
    (void)env; (void)methodID;
    const char *cls = clazz ? (const char *)clazz : "";
    if (strstr(cls, "WWW")) {
        jint ptr = va_arg(args, jint);
        jstring jurl = va_arg(args, jstring);
        const char *url = jurl ? jni->GetStringUTFChars(&jni, jurl, NULL) : "";
        for (int i = 0; i < MAX_WWW_REQS; i++) {
            int expected = 0;
            if (__atomic_compare_exchange_n(&g_www_reqs[i].in_use, &expected, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                g_www_reqs[i].alive = 0;
                g_www_reqs[i].native_ptr = (int)ptr;
                snprintf(g_www_reqs[i].url, sizeof(g_www_reqs[i].url), "%s", url ? url : "");
                rel_jstr(jurl, url);
                start_www_request(&g_www_reqs[i]);
                return (jobject)&g_www_reqs[i];
            }
        }
        rel_jstr(jurl, url);
        return (jobject)&g_obj_generic;
    }
    if (strstr(cls, "FMODAudioDevice")) return (jobject)&g_obj_fmod_device;
    if (strstr(cls, "HashMap"))         return (jobject)&g_obj_hashmap;
    return (jobject)&g_obj_generic;
}
static jobject my_NewObject(JNIEnv *env, jclass clazz, jmethodID methodID, ...) {
    va_list ap; va_start(ap, methodID);
    jobject r = my_NewObjectV(env, clazz, methodID, ap);
    va_end(ap);
    return r;
}
static jobject my_NewObjectA(JNIEnv *env, jclass clazz, jmethodID methodID, const jvalue *args) {
    (void)env; (void)methodID;
    const char *cls = clazz ? (const char *)clazz : "";
    if (strstr(cls, "WWW") && args) {
        jint ptr = args[0].i;
        jstring jurl = (jstring)args[1].l;
        const char *url = jurl ? jni->GetStringUTFChars(&jni, jurl, NULL) : "";
        for (int i = 0; i < MAX_WWW_REQS; i++) {
            int expected = 0;
            if (__atomic_compare_exchange_n(&g_www_reqs[i].in_use, &expected, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                g_www_reqs[i].alive = 0;
                g_www_reqs[i].native_ptr = (int)ptr;
                snprintf(g_www_reqs[i].url, sizeof(g_www_reqs[i].url), "%s", url ? url : "");
                rel_jstr(jurl, url);
                start_www_request(&g_www_reqs[i]);
                return (jobject)&g_www_reqs[i];
            }
        }
        rel_jstr(jurl, url);
        return (jobject)&g_obj_generic;
    }
    if (strstr(cls, "FMODAudioDevice")) return (jobject)&g_obj_fmod_device;
    if (strstr(cls, "HashMap"))         return (jobject)&g_obj_hashmap;
    return (jobject)&g_obj_generic;
}

static void *my_GetDirectBufferAddress(JNIEnv *env, jobject buf) {
    (void)env;
    if (buf == fmod_vita_get_buffer_obj()) return fmod_vita_get_buffer_addr();
    return NULL;
}
static jlong my_GetDirectBufferCapacity(JNIEnv *env, jobject buf) {
    (void)env;
    if (buf == fmod_vita_get_buffer_obj()) return fmod_vita_get_buffer_capacity();
    return 0;
}

static jboolean my_ExceptionCheck(JNIEnv *env) { (void)env; return g_pending_exc ? JNI_TRUE : JNI_FALSE; }
static jthrowable my_ExceptionOccurred(JNIEnv *env) { (void)env; return g_pending_exc; }
static void my_ExceptionClear(JNIEnv *env) { (void)env; g_pending_exc = NULL; }
static void my_ExceptionDescribe(JNIEnv *env) { (void)env; }
static jint my_PushLocalFrame(JNIEnv *env, jint cap) { (void)env;(void)cap; return 0; }
static jobject my_PopLocalFrame(JNIEnv *env, jobject res) { (void)env; return res; }
static jint my_EnsureLocalCapacity(JNIEnv *env, jint cap) { (void)env;(void)cap; return 0; }
static void my_DeleteGlobalRef(JNIEnv *env, jobject obj) {
    (void)env;
    /* Never call free() on static BSS class/object/WWW handles! */
    (void)obj;
}

static jmethodID my_FromReflectedMethod(JNIEnv *env, jobject method) {
    (void)env;
    uintptr_t a = (uintptr_t)method;
    if (a >= (uintptr_t)&g_reflected_methods[0] && a < (uintptr_t)&g_reflected_methods[MAX_REFLECTED]) {
        ReflectedMember *rm = (ReflectedMember *)method;
        if (rm->magic == MAGIC_REFL_METHOD) return (jmethodID)rm->id;
    }
    return (jmethodID)MID_NOOP_VOID;
}

static jfieldID my_FromReflectedField(JNIEnv *env, jobject field) {
    (void)env;
    uintptr_t a = (uintptr_t)field;
    if (a >= (uintptr_t)&g_reflected_fields[0] && a < (uintptr_t)&g_reflected_fields[MAX_REFLECTED]) {
        ReflectedMember *rf = (ReflectedMember *)field;
        if (rf->magic == MAGIC_REFL_FIELD) return (jfieldID)rf->id;
    }
    return (jfieldID)FID_EMPTY_STR;
}

static jclass my_GetObjectClass(JNIEnv *env, jobject obj) {
    (void)env;
    if (obj == (jobject)&g_obj_unity_player) return intern_class("com/unity3d/player/UnityPlayer");
    if (obj == (jobject)&g_obj_context)      return intern_class("android/content/Context");
    if (obj == (jobject)&g_obj_fmod_device)  return intern_class("org/fmod/FMODAudioDevice");
    if (obj == (jobject)&g_obj_locale)       return intern_class("java/util/Locale");
    uintptr_t a = (uintptr_t)obj;
    if (a >= (uintptr_t)&g_class_pool[0] && a < (uintptr_t)&g_class_pool[MAX_INTERNED_CLASSES]) {
        return intern_class("java/lang/Class");
    }
    return intern_class("java/lang/Object");
}

static jfieldID my_GetFieldID_impl(JNIEnv *env, jclass clazz, const char *name, const char *sig, int is_static) {
    (void)env;
    const char *cls = clazz ? (const char *)clazz : "?";
    if (name) {
        for (size_t i = 0; i < sizeof(nameToFieldId) / sizeof(nameToFieldId[0]); i++) {
            if (strcmp(nameToFieldId[i].name, name) == 0) {
                return (jfieldID)(intptr_t)nameToFieldId[i].id;
            }
        }
    }
    LOGI("[JNI] Fallback %s(%s.%s %s)", is_static ? "GetStaticFieldID" : "GetFieldID",
         cls, name ? name : "?", sig ? sig : "");
    if (sig && sig[0] == 'I') return (jfieldID)FID_ZERO_INT;
    return (jfieldID)FID_EMPTY_STR;
}
static jfieldID my_GetFieldID(JNIEnv *env, jclass clazz, const char *name, const char *sig) {
    return my_GetFieldID_impl(env, clazz, name, sig, 0);
}
static jfieldID my_GetStaticFieldID(JNIEnv *env, jclass clazz, const char *name, const char *sig) {
    return my_GetFieldID_impl(env, clazz, name, sig, 1);
}

static jobject (*g_orig_CallStaticObjectMethodA)(JNIEnv *, jclass, jmethodID, const jvalue *) = NULL;
static jobject my_CallStaticObjectMethodA(JNIEnv *env, jclass clazz, jmethodID methodID, const jvalue *args) {
    intptr_t id = (intptr_t)methodID;
    if (id == MID_CLASS_FOR_NAME && args) {
        jstring jname = (jstring)args[0].l;
        const char *name = jname ? jni->GetStringUTFChars(&jni, jname, NULL) : "";
        char norm[128];
        snprintf(norm, sizeof(norm), "%s", name ? name : "java/lang/Object");
        for (char *p = norm; *p; p++) if (*p == '.') *p = '/';
        rel_jstr(jname, name);
        return (jobject)intern_class(norm);
    }
    if (id == MID_REFL_GET_MID && args) {
        jclass cls = (jclass)args[0].l;
        jstring jname = (jstring)args[1].l;
        jstring jsig  = (jstring)args[2].l;
        int is_static = (int)args[3].z;
        const char *name = jname ? jni->GetStringUTFChars(&jni, jname, NULL) : "";
        const char *sig  = jsig  ? jni->GetStringUTFChars(&jni, jsig, NULL)  : "()V";
        jmethodID mid = my_GetMethodID_impl(&jni, cls, name, sig, is_static);
        rel_jstr(jname, name);
        rel_jstr(jsig, sig);
        int slot = g_num_reflected_methods % MAX_REFLECTED;
        g_num_reflected_methods++;
        g_reflected_methods[slot].magic = MAGIC_REFL_METHOD;
        g_reflected_methods[slot].id    = (intptr_t)mid;
        return (jobject)&g_reflected_methods[slot];
    }
    if (id == MID_REFL_GET_FID && args) {
        jclass cls = (jclass)args[0].l;
        jstring jname = (jstring)args[1].l;
        jstring jsig  = (jstring)args[2].l;
        int is_static = (int)args[3].z;
        const char *name = jname ? jni->GetStringUTFChars(&jni, jname, NULL) : "";
        const char *sig  = jsig  ? jni->GetStringUTFChars(&jni, jsig, NULL)  : "Ljava/lang/String;";
        jfieldID fid = my_GetFieldID_impl(&jni, cls, name, sig, is_static);
        rel_jstr(jname, name);
        rel_jstr(jsig, sig);
        int slot = g_num_reflected_fields % MAX_REFLECTED;
        g_num_reflected_fields++;
        g_reflected_fields[slot].magic = MAGIC_REFL_FIELD;
        g_reflected_fields[slot].id    = (intptr_t)fid;
        return (jobject)&g_reflected_fields[slot];
    }
    return g_orig_CallStaticObjectMethodA ? g_orig_CallStaticObjectMethodA(env, clazz, methodID, args) : (jobject)&g_obj_generic;
}

void unity_jni_init(void) {
    jni_init();
    g_orig_CallStaticObjectMethodA = ((struct JNINativeInterface *)jni)->CallStaticObjectMethodA;
    /* Patch JNIEnv function pointers for Unity 3.5.7 compatibility */
    ((struct JNINativeInterface *)jni)->FindClass               = my_FindClass;
    ((struct JNINativeInterface *)jni)->RegisterNatives         = my_RegisterNatives;
    ((struct JNINativeInterface *)jni)->DeleteGlobalRef         = my_DeleteGlobalRef;
    ((struct JNINativeInterface *)jni)->FromReflectedMethod     = my_FromReflectedMethod;
    ((struct JNINativeInterface *)jni)->FromReflectedField      = my_FromReflectedField;
    ((struct JNINativeInterface *)jni)->CallStaticObjectMethodA = my_CallStaticObjectMethodA;
    ((struct JNINativeInterface *)jni)->GetMethodID             = my_GetMethodID;
    ((struct JNINativeInterface *)jni)->GetStaticMethodID       = my_GetStaticMethodID;
    ((struct JNINativeInterface *)jni)->GetFieldID              = my_GetFieldID;
    ((struct JNINativeInterface *)jni)->GetStaticFieldID        = my_GetStaticFieldID;
    ((struct JNINativeInterface *)jni)->NewObject               = my_NewObject;
    ((struct JNINativeInterface *)jni)->NewObjectV              = my_NewObjectV;
    ((struct JNINativeInterface *)jni)->NewObjectA              = my_NewObjectA;
    ((struct JNINativeInterface *)jni)->GetDirectBufferAddress  = my_GetDirectBufferAddress;
    ((struct JNINativeInterface *)jni)->GetDirectBufferCapacity = my_GetDirectBufferCapacity;
    ((struct JNINativeInterface *)jni)->ExceptionCheck          = my_ExceptionCheck;
    ((struct JNINativeInterface *)jni)->ExceptionOccurred       = my_ExceptionOccurred;
    ((struct JNINativeInterface *)jni)->ExceptionClear          = my_ExceptionClear;
    ((struct JNINativeInterface *)jni)->ExceptionDescribe       = my_ExceptionDescribe;
    ((struct JNINativeInterface *)jni)->PushLocalFrame          = my_PushLocalFrame;
    ((struct JNINativeInterface *)jni)->PopLocalFrame           = my_PopLocalFrame;
    ((struct JNINativeInterface *)jni)->EnsureLocalCapacity     = my_EnsureLocalCapacity;
    ((struct JNINativeInterface *)jni)->GetObjectClass          = my_GetObjectClass;

    /* Populate android.os.Build string fields (SGX / PSVita profile) */
    fieldsObject[0].value  = make_jstr("PSVita");
    fieldsObject[1].value  = make_jstr("4.1.2");
    fieldsObject[2].value  = make_jstr("Sony");
    fieldsObject[3].value  = make_jstr("psvita");
    fieldsObject[4].value  = make_jstr("Sony");
    fieldsObject[5].value  = make_jstr("PSVita");
    fieldsObject[6].value  = make_jstr("1.0");
    fieldsObject[7].value  = make_jstr("JZO54K");
    fieldsObject[8].value  = make_jstr("JZO54K");
    fieldsObject[9].value  = make_jstr("Sony/PSVita/psvita:4.1.2/JZO54K/1.0:user/release-keys");
    fieldsObject[10].value = make_jstr("psvita");
    fieldsObject[11].value = make_jstr("armeabi-v7a");
    fieldsObject[12].value = make_jstr("");
    fieldsObject[13].value = (jobject)&g_obj_unity_player;

    LOGI("[JNI] FalsoJNI initialized for Bladeslinger (Unity 3.5.7)");
}

void *unity_jni_get_native(const char *name) {
    if (!name) return NULL;
    for (int i = 0; i < g_num_natives; i++) {
        if (strcmp(g_natives[i].name, name) == 0) return g_natives[i].fnPtr;
    }
    return NULL;
}
