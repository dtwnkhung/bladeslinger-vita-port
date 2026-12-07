#include "reimpl/test_harness.h"
#include "reimpl/logger.h"
#include "loader/so_util.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <psp2/ctrl.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <vitaGL.h>

#define REPLAY_PATH    DATA_PATH "replay.txt"
#define HEARTBEAT_PATH DATA_PATH "heartbeat.txt"
#define CAP_DIR        DATA_PATH "cap"
#define MAX_EVENTS     512

typedef enum {
    EV_TOUCH = 1,
    EV_SWIPE,
    EV_BTN,
    EV_STICK,
    EV_CAP,
    EV_QUIT,
    EV_LOADLEVEL,
    EV_LOADCHAPTER,
    EV_STARTHORDE,
    EV_STARTGAME,
    EV_LOGSCENE
} EvKind;

typedef struct {
    EvKind   kind;
    uint32_t f0, f1;
    float    x0, y0, x1, y1;
    uint32_t buttons;
    uint8_t  lx, ly, rx, ry;
    int32_t  arg_int;
    char     name[64];
    int      done;
} ReplayEv;

#ifdef BSLG_TEST_HARNESS
static ReplayEv g_evs[MAX_EVENTS];
#endif
static int      g_ev_cnt = 0;
static int      g_inited = 0;
static volatile uint32_t g_cur_frame = 0;
static volatile int g_should_quit = 0;
static uint32_t g_hb_max_us = 0;

/* ---------------- Test-Harness-Only Mono Scene Driver ---------------- */
#ifdef BSLG_TEST_HARNESS
typedef void *(*mono_domain_get_fn)(void);
typedef void  (*mono_gfunc_fn)(void *data, void *user_data);
typedef void  (*mono_assembly_foreach_fn)(mono_gfunc_fn fn, void *user_data);
typedef void *(*mono_assembly_get_image_fn)(void *assembly);
typedef const char *(*mono_image_get_name_fn)(void *image);
typedef void *(*mono_class_from_name_fn)(void *image, const char *ns, const char *name);
typedef void *(*mono_class_get_method_fn)(void *klass, const char *name, int param_count);
typedef void *(*mono_string_new_fn)(void *domain, const char *text);
typedef char *(*mono_string_to_utf8_fn)(void *str);
typedef void *(*mono_runtime_invoke_fn)(void *method, void *obj, void **params, void **exc);
typedef void *(*mono_object_unbox_fn)(void *obj);
typedef void *(*mono_object_get_class_fn)(void *obj);
typedef const char *(*mono_class_get_name_fn)(void *klass);
typedef void  (*mono_gfree_fn)(void *ptr);

static struct {
    int bound;
    mono_domain_get_fn         domain_get;
    mono_assembly_foreach_fn   assembly_foreach;
    mono_assembly_get_image_fn assembly_get_image;
    mono_image_get_name_fn     image_get_name;
    mono_class_from_name_fn    class_from_name;
    mono_class_get_method_fn   class_get_method;
    mono_string_new_fn         string_new;
    mono_string_to_utf8_fn     string_to_utf8;
    mono_runtime_invoke_fn     runtime_invoke;
    mono_object_unbox_fn       object_unbox;
    mono_object_get_class_fn   object_get_class;
    mono_class_get_name_fn     class_get_name;
    mono_gfree_fn              g_free;
    void *img_game;
    void *img_unity;
} g_m;

static void assembly_finder_cb(void *assembly, void *user_data) {
    (void)user_data;
    if (!assembly || !g_m.assembly_get_image || !g_m.image_get_name) return;
    void *img = g_m.assembly_get_image(assembly);
    if (!img) return;
    const char *n = g_m.image_get_name(img);
    if (!n) return;
    if (strcmp(n, "Assembly-CSharp") == 0) g_m.img_game = img;
    else if (strcmp(n, "UnityEngine") == 0) g_m.img_unity = img;
}

static int ensure_mono_images(void) {
    if (!g_m.bound) return 0;
    if (!g_m.img_game || !g_m.img_unity) {
        g_m.assembly_foreach(assembly_finder_cb, NULL);
    }
    return (g_m.img_game != NULL && g_m.img_unity != NULL);
}

static void log_mono_exc(const char *tag, void *exc) {
    if (!exc) return;
    const char *cname = "?";
    if (g_m.object_get_class && g_m.class_get_name) {
        void *k = g_m.object_get_class(exc);
        if (k) cname = g_m.class_get_name(k);
    }
    LOGE("[SCENE-TEST] %s threw managed exception: %s", tag, cname);
    bs_log_flush();
}

static void log_current_unity_scene(const char *tag) {
    if (!ensure_mono_images()) return;
    void *app_cls = g_m.class_from_name(g_m.img_unity, "UnityEngine", "Application");
    if (!app_cls) return;
    void *m_name = g_m.class_get_method(app_cls, "get_loadedLevelName", 0);
    void *m_idx  = g_m.class_get_method(app_cls, "get_loadedLevel", 0);
    if (!m_name || !m_idx) return;
    void *exc = NULL;
    void *s_obj = g_m.runtime_invoke(m_name, NULL, NULL, &exc);
    if (exc) { log_mono_exc("get_loadedLevelName", exc); return; }
    void *i_obj = g_m.runtime_invoke(m_idx, NULL, NULL, &exc);
    if (exc) { log_mono_exc("get_loadedLevel", exc); return; }
    int32_t idx = i_obj ? *(int32_t *)g_m.object_unbox(i_obj) : -1;
    char *utf8 = s_obj ? g_m.string_to_utf8(s_obj) : NULL;
    LOGI("[SCENE] (%s) frame=%u loadedLevel=%d name=\"%s\"",
         tag ? tag : "check", (unsigned)g_cur_frame, (int)idx, utf8 ? utf8 : "<null>");
    bs_log_flush();
    if (utf8 && g_m.g_free) g_m.g_free(utf8);
}

static void *get_bsgame_instance(void **out_cls) {
    if (!ensure_mono_images()) return NULL;
    void *cls = g_m.class_from_name(g_m.img_game, "", "BsGame");
    if (!cls) { LOGE("[SCENE-TEST] BsGame class not found"); return NULL; }
    void *m_inst = g_m.class_get_method(cls, "get_Instance", 0);
    if (!m_inst) { LOGE("[SCENE-TEST] BsGame.get_Instance not found"); return NULL; }
    void *exc = NULL;
    void *inst = g_m.runtime_invoke(m_inst, NULL, NULL, &exc);
    if (exc) { log_mono_exc("BsGame.get_Instance", exc); return NULL; }
    if (!inst) { LOGW("[SCENE-TEST] BsGame.Instance is NULL at frame=%u", (unsigned)g_cur_frame); return NULL; }
    if (out_cls) *out_cls = cls;
    return inst;
}

static void invoke_load_level(const char *scene_name) {
    void *cls = NULL;
    void *inst = get_bsgame_instance(&cls);
    if (!inst || !cls) return;
    void *dom = g_m.domain_get();
    void *m = g_m.class_get_method(cls, "LoadLevel", 5);
    if (!dom || !m) { LOGE("[SCENE-TEST] BsGame.LoadLevel(5) not found"); return; }
    void *mstr = g_m.string_new(dom, scene_name);
    uint8_t b_force = 1, b_music = 0, b_reset = 1, b_save = 0;
    void *params[5] = { mstr, &b_force, &b_music, &b_reset, &b_save };
    void *exc = NULL;
    LOGI("[SCENE-TEST] Calling BsGame.LoadLevel(\"%s\", force=1, music=0, reset=1, save=0) @ frame=%u",
         scene_name, (unsigned)g_cur_frame);
    bs_log_flush();
    g_m.runtime_invoke(m, inst, params, &exc);
    if (exc) log_mono_exc("BsGame.LoadLevel", exc);
}

static void invoke_load_chapter(int32_t chapter_idx, const char *scene_name) {
    void *cls = NULL;
    void *inst = get_bsgame_instance(&cls);
    if (!inst || !cls) return;
    void *dom = g_m.domain_get();
    void *m = g_m.class_get_method(cls, "LoadChapter", 6);
    if (!dom || !m) { LOGE("[SCENE-TEST] BsGame.LoadChapter(6) not found"); return; }
    void *mstr = g_m.string_new(dom, scene_name);
    uint8_t b_music = 0, b_reset = 1, b_force = 1;
    void *params[6] = { &chapter_idx, mstr, &b_music, &b_reset, &b_force, NULL };
    void *exc = NULL;
    LOGI("[SCENE-TEST] Calling BsGame.LoadChapter(ch=%d, \"%s\") @ frame=%u",
         (int)chapter_idx, scene_name, (unsigned)g_cur_frame);
    bs_log_flush();
    g_m.runtime_invoke(m, inst, params, &exc);
    if (exc) log_mono_exc("BsGame.LoadChapter", exc);
}

static void invoke_start_game(int32_t chapter_idx, const char *scene_name) {
    void *cls = NULL;
    void *inst = get_bsgame_instance(&cls);
    if (!inst || !cls) return;
    void *dom = g_m.domain_get();
    void *m = g_m.class_get_method(cls, "StartGame", 4);
    if (!dom || !m) { LOGE("[SCENE-TEST] BsGame.StartGame(4) not found"); return; }
    void *mstr = g_m.string_new(dom, scene_name);
    uint8_t b_newgame = 0;
    int32_t diff = 1; /* Normal */
    void *params[4] = { &b_newgame, &diff, &chapter_idx, mstr };
    void *exc = NULL;
    LOGI("[SCENE-TEST] Calling BsGame.StartGame(newGame=0, diff=1, ch=%d, \"%s\") @ frame=%u",
         (int)chapter_idx, scene_name, (unsigned)g_cur_frame);
    bs_log_flush();
    g_m.runtime_invoke(m, inst, params, &exc);
    if (exc) log_mono_exc("BsGame.StartGame", exc);
}

static void invoke_start_horde(void) {
    void *cls = NULL;
    void *inst = get_bsgame_instance(&cls);
    if (!inst || !cls) return;
    void *m = g_m.class_get_method(cls, "StartHorde", 0);
    if (!m) { LOGE("[SCENE-TEST] BsGame.StartHorde(0) not found"); return; }
    void *exc = NULL;
    LOGI("[SCENE-TEST] Calling BsGame.StartHorde() @ frame=%u", (unsigned)g_cur_frame);
    bs_log_flush();
    g_m.runtime_invoke(m, inst, NULL, &exc);
    if (exc) log_mono_exc("BsGame.StartHorde", exc);
}
#endif /* BSLG_TEST_HARNESS */

void test_harness_bind_mono(void *mono_mod_ptr) {
#ifdef BSLG_TEST_HARNESS
    so_module *mod = (so_module *)mono_mod_ptr;
    if (!mod) return;
    memset(&g_m, 0, sizeof(g_m));
    g_m.domain_get         = (mono_domain_get_fn)so_symbol(mod, "mono_domain_get");
    g_m.assembly_foreach   = (mono_assembly_foreach_fn)so_symbol(mod, "mono_assembly_foreach");
    g_m.assembly_get_image = (mono_assembly_get_image_fn)so_symbol(mod, "mono_assembly_get_image");
    g_m.image_get_name     = (mono_image_get_name_fn)so_symbol(mod, "mono_image_get_name");
    g_m.class_from_name    = (mono_class_from_name_fn)so_symbol(mod, "mono_class_from_name");
    g_m.class_get_method   = (mono_class_get_method_fn)so_symbol(mod, "mono_class_get_method_from_name");
    g_m.string_new         = (mono_string_new_fn)so_symbol(mod, "mono_string_new");
    g_m.string_to_utf8     = (mono_string_to_utf8_fn)so_symbol(mod, "mono_string_to_utf8");
    g_m.runtime_invoke     = (mono_runtime_invoke_fn)so_symbol(mod, "mono_runtime_invoke");
    g_m.object_unbox       = (mono_object_unbox_fn)so_symbol(mod, "mono_object_unbox");
    g_m.object_get_class   = (mono_object_get_class_fn)so_symbol(mod, "mono_object_get_class");
    g_m.class_get_name     = (mono_class_get_name_fn)so_symbol(mod, "mono_class_get_name");
    g_m.g_free             = (mono_gfree_fn)so_symbol(mod, "g_free");
    g_m.bound = (g_m.domain_get && g_m.assembly_foreach && g_m.assembly_get_image &&
                 g_m.image_get_name && g_m.class_from_name && g_m.class_get_method &&
                 g_m.string_new && g_m.string_to_utf8 && g_m.runtime_invoke && g_m.object_unbox);
    LOGI("[SCENE-TEST] Mono scene driver bound=%d", g_m.bound);
#else
    (void)mono_mod_ptr;
#endif
}

static void write_heartbeat(uint32_t frame, float fps, float avg_ms, float max_ms, int done) {
    SceKernelFreeMemorySizeInfo mi;
    memset(&mi, 0, sizeof(mi));
    mi.size = sizeof(mi);
    sceKernelGetFreeMemorySize(&mi);
    SceUID fd = sceIoOpen(HEARTBEAT_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd < 0) return;
    char buf[256];
    int n = snprintf(buf, sizeof(buf),
                     "frame=%u fps=%.1f avg_ms=%.2f max_ms=%.2f free_user_kb=%u free_cdram_kb=%u done=%d\n",
                     (unsigned)frame, fps, avg_ms, max_ms,
                     (unsigned)(mi.size_user / 1024u), (unsigned)(mi.size_cdram / 1024u), done ? 1 : 0);
    if (n > 0) sceIoWrite(fd, buf, (SceSize)n);
    sceIoClose(fd);
}

#ifdef BSLG_TEST_HARNESS
static uint32_t parse_buttons(const char *s) {
    uint32_t m = 0;
    char buf[128];
    snprintf(buf, sizeof(buf), "%s", s ? s : "");
    char *p = buf;
    while (*p) {
        char *sep = strchr(p, '+');
        if (sep) *sep = '\0';
        if      (strcasecmp(p, "CROSS") == 0)    m |= SCE_CTRL_CROSS;
        else if (strcasecmp(p, "CIRCLE") == 0)   m |= SCE_CTRL_CIRCLE;
        else if (strcasecmp(p, "SQUARE") == 0)   m |= SCE_CTRL_SQUARE;
        else if (strcasecmp(p, "TRIANGLE") == 0) m |= SCE_CTRL_TRIANGLE;
        else if (strcasecmp(p, "UP") == 0)       m |= SCE_CTRL_UP;
        else if (strcasecmp(p, "DOWN") == 0)     m |= SCE_CTRL_DOWN;
        else if (strcasecmp(p, "LEFT") == 0)     m |= SCE_CTRL_LEFT;
        else if (strcasecmp(p, "RIGHT") == 0)    m |= SCE_CTRL_RIGHT;
        else if (strcasecmp(p, "L") == 0)        m |= SCE_CTRL_LTRIGGER;
        else if (strcasecmp(p, "R") == 0)        m |= SCE_CTRL_RTRIGGER;
        else if (strcasecmp(p, "START") == 0)    m |= SCE_CTRL_START;
        else if (strcasecmp(p, "SELECT") == 0)   m |= SCE_CTRL_SELECT;
        if (!sep) break;
        p = sep + 1;
    }
    return m;
}
#endif

void test_harness_init(void) {
    if (g_inited) return;
    g_inited = 1;
    g_ev_cnt = 0;
    g_should_quit = 0;
    sceIoMkdir(CAP_DIR, 0777);
#ifdef BSLG_TEST_HARNESS
    FILE *f = fopen(REPLAY_PATH, "rb");
    if (!f) {
        LOGI("[REPLAY] No %s found (interactive mode)", REPLAY_PATH);
        return;
    }
    char line[256];
    while (fgets(line, sizeof(line), f) && g_ev_cnt < MAX_EVENTS) {
        char *s = line;
        while (*s && isspace((unsigned char)*s)) s++;
        if (!*s || *s == '#') continue;
        ReplayEv ev;
        memset(&ev, 0, sizeof(ev));
        ev.lx = ev.ly = ev.rx = ev.ry = 128;
        char cmd[32] = {0}, a1[64] = {0}, a2[64] = {0}, a3[64] = {0}, a4[64] = {0}, a5[64] = {0}, a6[64] = {0};
        int n = sscanf(s, "%31s %63s %63s %63s %63s %63s %63s", cmd, a1, a2, a3, a4, a5, a6);
        if (n < 2) continue;
        if (strcasecmp(cmd, "touch") == 0 && n >= 5) {
            ev.kind = EV_TOUCH;
            ev.f0 = (uint32_t)atoi(a1); ev.f1 = (uint32_t)atoi(a2);
            ev.x0 = (float)atof(a3); ev.y0 = (float)atof(a4);
            g_evs[g_ev_cnt++] = ev;
        } else if (strcasecmp(cmd, "swipe") == 0 && n >= 7) {
            ev.kind = EV_SWIPE;
            ev.f0 = (uint32_t)atoi(a1); ev.f1 = (uint32_t)atoi(a2);
            ev.x0 = (float)atof(a3); ev.y0 = (float)atof(a4);
            ev.x1 = (float)atof(a5); ev.y1 = (float)atof(a6);
            g_evs[g_ev_cnt++] = ev;
        } else if (strcasecmp(cmd, "btn") == 0 && n >= 4) {
            ev.kind = EV_BTN;
            ev.f0 = (uint32_t)atoi(a1); ev.f1 = (uint32_t)atoi(a2);
            ev.buttons = parse_buttons(a3);
            g_evs[g_ev_cnt++] = ev;
        } else if (strcasecmp(cmd, "stick") == 0 && n >= 7) {
            ev.kind = EV_STICK;
            ev.f0 = (uint32_t)atoi(a1); ev.f1 = (uint32_t)atoi(a2);
            ev.lx = (uint8_t)atoi(a3); ev.ly = (uint8_t)atoi(a4);
            ev.rx = (uint8_t)atoi(a5); ev.ry = (uint8_t)atoi(a6);
            g_evs[g_ev_cnt++] = ev;
        } else if (strcasecmp(cmd, "cap") == 0 && n >= 3) {
            ev.kind = EV_CAP;
            ev.f0 = (uint32_t)atoi(a1);
            snprintf(ev.name, sizeof(ev.name), "%.63s", a2);
            g_evs[g_ev_cnt++] = ev;
        } else if (strcasecmp(cmd, "loadlevel") == 0 && n >= 3) {
            ev.kind = EV_LOADLEVEL;
            ev.f0 = (uint32_t)atoi(a1);
            snprintf(ev.name, sizeof(ev.name), "%.63s", a2);
            g_evs[g_ev_cnt++] = ev;
        } else if (strcasecmp(cmd, "loadchapter") == 0 && n >= 4) {
            ev.kind = EV_LOADCHAPTER;
            ev.f0 = (uint32_t)atoi(a1);
            ev.arg_int = atoi(a2);
            snprintf(ev.name, sizeof(ev.name), "%.63s", a3);
            g_evs[g_ev_cnt++] = ev;
        } else if (strcasecmp(cmd, "startgame") == 0 && n >= 4) {
            ev.kind = EV_STARTGAME;
            ev.f0 = (uint32_t)atoi(a1);
            ev.arg_int = atoi(a2);
            snprintf(ev.name, sizeof(ev.name), "%.63s", a3);
            g_evs[g_ev_cnt++] = ev;
        } else if (strcasecmp(cmd, "starthorde") == 0 && n >= 2) {
            ev.kind = EV_STARTHORDE;
            ev.f0 = (uint32_t)atoi(a1);
            g_evs[g_ev_cnt++] = ev;
        } else if (strcasecmp(cmd, "logscene") == 0 && n >= 2) {
            ev.kind = EV_LOGSCENE;
            ev.f0 = (uint32_t)atoi(a1);
            g_evs[g_ev_cnt++] = ev;
        } else if (strcasecmp(cmd, "quit") == 0 && n >= 2) {
            ev.kind = EV_QUIT;
            ev.f0 = (uint32_t)atoi(a1);
            g_evs[g_ev_cnt++] = ev;
        }
    }
    fclose(f);
    LOGI("[REPLAY] Loaded %d events from %s", g_ev_cnt, REPLAY_PATH);
#endif
}

void test_harness_pre_render(uint32_t frame_idx) {
#ifdef BSLG_TEST_HARNESS
    g_cur_frame = frame_idx;
    for (int i = 0; i < g_ev_cnt; i++) {
        ReplayEv *e = &g_evs[i];
        if (e->done || frame_idx < e->f0) continue;
        if (e->kind == EV_LOADLEVEL) {
            e->done = 1;
            invoke_load_level(e->name);
        } else if (e->kind == EV_LOADCHAPTER) {
            e->done = 1;
            invoke_load_chapter(e->arg_int, e->name);
        } else if (e->kind == EV_STARTGAME) {
            e->done = 1;
            invoke_start_game(e->arg_int, e->name);
        } else if (e->kind == EV_STARTHORDE) {
            e->done = 1;
            invoke_start_horde();
        } else if (e->kind == EV_LOGSCENE) {
            e->done = 1;
            log_current_unity_scene("logscene");
        }
    }
#else
    (void)frame_idx;
#endif
}

void test_harness_on_log(const char *msg) { (void)msg; }

void test_harness_get_override(ReplayOverride *out) {
    memset(out, 0, sizeof(*out));
    out->lx = out->ly = out->rx = out->ry = 128;
#ifdef BSLG_TEST_HARNESS
    if (g_ev_cnt == 0) return;
    out->active = 1;
    uint32_t f = g_cur_frame;
    for (int i = 0; i < g_ev_cnt; i++) {
        ReplayEv *e = &g_evs[i];
        if (f < e->f0 || f > e->f1) continue;
        if (e->kind == EV_TOUCH) {
            out->has_touch = 1; out->touch_count = 1;
            out->tx = e->x0; out->ty = e->y0;
        } else if (e->kind == EV_SWIPE) {
            float t = (e->f1 > e->f0) ? ((float)(f - e->f0) / (float)(e->f1 - e->f0)) : 1.0f;
            out->has_touch = 1; out->touch_count = 1;
            out->tx = e->x0 + (e->x1 - e->x0) * t;
            out->ty = e->y0 + (e->y1 - e->y0) * t;
        } else if (e->kind == EV_BTN) {
            out->buttons |= e->buttons;
        } else if (e->kind == EV_STICK) {
            out->lx = e->lx; out->ly = e->ly; out->rx = e->rx; out->ry = e->ry;
        }
    }
#endif
}

#ifdef BSLG_TEST_HARNESS
static void capture_ppm(const char *stem) {
    log_current_unity_scene(stem);
    const int w = 960, h = 544;
    size_t rgba_sz = (size_t)w * (size_t)h * 4u;
    uint8_t *rgba = (uint8_t *)malloc(rgba_sz);
    uint8_t *rgb  = (uint8_t *)malloc((size_t)w * (size_t)h * 3u);
    if (!rgba || !rgb) { free(rgba); free(rgb); return; }
    memset(rgba, 0, rgba_sz);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    uint32_t nonblack = 0;
    for (int y = 0; y < h; y++) {
        const uint8_t *sr = rgba + (size_t)(h - 1 - y) * (size_t)w * 4u;
        uint8_t *dr = rgb + (size_t)y * (size_t)w * 3u;
        for (int x = 0; x < w; x++) {
            uint8_t r = sr[x*4+0], g = sr[x*4+1], b = sr[x*4+2];
            dr[x*3+0] = r; dr[x*3+1] = g; dr[x*3+2] = b;
            if ((r | g | b) > 4) nonblack++;
        }
    }
    char path[192];
    snprintf(path, sizeof(path), "%s/%s.ppm", CAP_DIR, stem);
    FILE *f = fopen(path, "wb");
    if (f) {
        fprintf(f, "P6\n%d %d\n255\n", w, h);
        fwrite(rgb, 1, (size_t)w * (size_t)h * 3u, f);
        fclose(f);
        LOGI("[CAP] Saved %s (frame=%u nonblack=%u/%d)", path, (unsigned)g_cur_frame, (unsigned)nonblack, w * h);
        bs_log_flush();
    }
    free(rgba);
    free(rgb);
}
#endif

void test_harness_on_frame_presented(uint32_t frame_idx, float fps, float avg_ms, float max_ms) {
    g_cur_frame = frame_idx;
    if ((uint32_t)(max_ms * 1000.0f) > g_hb_max_us) g_hb_max_us = (uint32_t)(max_ms * 1000.0f);
    if (frame_idx == 1 || (frame_idx % 60u) == 0u) {
        write_heartbeat(frame_idx, fps, avg_ms, (float)g_hb_max_us / 1000.0f, 0);
        g_hb_max_us = 0;
    }
#ifdef BSLG_TEST_HARNESS
    for (int i = 0; i < g_ev_cnt; i++) {
        ReplayEv *e = &g_evs[i];
        if (e->done) continue;
        if (e->kind == EV_CAP && frame_idx >= e->f0) {
            e->done = 1;
            capture_ppm(e->name);
        } else if (e->kind == EV_QUIT && frame_idx >= e->f0) {
            e->done = 1;
            LOGI("[REPLAY] Reached quit frame %u", (unsigned)frame_idx);
            write_heartbeat(frame_idx, fps, avg_ms, max_ms, 1);
            bs_log_flush();
            g_should_quit = 1;
        }
    }
#endif
}

int test_harness_should_quit(void) { return g_should_quit; }
