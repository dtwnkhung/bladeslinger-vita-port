/*
 * trainer_vita.c — Clean-room In-Game Trainer for Bladeslinger PS Vita (BSLG00001)
 *
 * Trigger: L + R + SELECT toggles the 4-tab overlay menu (Combat, Gear, World, QoL/HUD).
 * Controls while open:
 *   - L / R               : Switch tabs
 *   - D-Pad Up / Down     : Select option
 *   - CROSS (X)           : Toggle / Activate option
 *   - D-Pad Left / Right  : Cycle values (Move Speed, Game Speed, Warp Target, ON/OFF)
 *   - CIRCLE (O)          : Close menu
 *
 * All game state mutations run strictly on the main Unity/Mono thread via libmono.so's
 * public Mono embedding API (zero modifications to Assembly-CSharp.dll or OBB assets).
 */
#include "reimpl/trainer_vita.h"
#include "reimpl/egl_shim.h"
#include "reimpl/vita_overlay.h"
#include "reimpl/logger.h"
#include "loader/so_util.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <psp2/ctrl.h>
#include <psp2/kernel/processmgr.h>

/* ---------------- Mono 2.6.5 Embedding Function Pointers ---------------- */
typedef void *(*mono_domain_get_fn)(void);
typedef void  (*mono_gfunc_fn)(void *data, void *user_data);
typedef void  (*mono_assembly_foreach_fn)(mono_gfunc_fn fn, void *user_data);
typedef void *(*mono_assembly_get_image_fn)(void *assembly);
typedef const char *(*mono_image_get_name_fn)(void *image);
typedef void *(*mono_class_from_name_fn)(void *image, const char *ns, const char *name);
typedef void *(*mono_class_get_parent_fn)(void *klass);
typedef void *(*mono_class_get_type_fn)(void *klass);
typedef void *(*mono_type_get_object_fn)(void *domain, void *type);
typedef void *(*mono_class_get_method_fn)(void *klass, const char *name, int param_count);
typedef void *(*mono_class_get_field_fn)(void *klass, const char *name);
typedef void  (*mono_field_get_value_fn)(void *obj, void *field, void *value);
typedef void  (*mono_field_set_value_fn)(void *obj, void *field, void *value);
typedef void *(*mono_string_new_fn)(void *domain, const char *text);
typedef void *(*mono_runtime_invoke_fn)(void *method, void *obj, void **params, void **exc);
typedef void *(*mono_object_unbox_fn)(void *obj);
typedef void *(*mono_object_get_class_fn)(void *obj);
typedef const char *(*mono_class_get_name_fn)(void *klass);

static struct {
    int bound;
    mono_domain_get_fn         domain_get;
    mono_assembly_foreach_fn   assembly_foreach;
    mono_assembly_get_image_fn assembly_get_image;
    mono_image_get_name_fn     image_get_name;
    mono_class_from_name_fn    class_from_name;
    mono_class_get_parent_fn   class_get_parent;
    mono_class_get_type_fn     class_get_type;
    mono_type_get_object_fn    type_get_object;
    mono_class_get_method_fn   class_get_method;
    mono_class_get_field_fn    class_get_field;
    mono_field_get_value_fn    field_get_value;
    mono_field_set_value_fn    field_set_value;
    mono_string_new_fn         string_new;
    mono_runtime_invoke_fn     runtime_invoke;
    mono_object_unbox_fn       object_unbox;
    mono_object_get_class_fn   object_get_class;
    mono_class_get_name_fn     class_get_name;

    /* Cached managed images & classes (populated lazily after Unity loads assemblies) */
    void *img_game;
    void *img_unity;
    void *img_mscorlib;
    void *cls_bsgame;
    void *cls_stats;
    void *cls_stats_parent;
    void *cls_player;
    void *cls_actor;
    void *cls_enemy;
    void *cls_time;
    void *cls_uobj;
    void *cls_comp;
    void *cls_array;
} g_m;

/* ---------------- Trainer Menu State ---------------- */
#define NUM_TABS 4

static const char *k_tab_names[NUM_TABS] = {
    "COMBAT", "GEAR", "WORLD", "QOL/HUD"
};

static const int k_tab_counts[NUM_TABS] = { 6, 5, 3, 5 };

typedef struct {
    const char *label;
    int         kind; /* 0 = LoadChapter, 1 = LoadLevel, 2 = StartHorde */
    int32_t     chapter_idx;
    const char *scene_name;
} WarpEntry;

static const WarpEntry k_warps[] = {
    { "CH1 TRAINYARD",    0, 0, "Chapter1_TrainYard" },
    { "CH1 TOWN HUB",     1, 0, "Chapter1_TownA" },
    { "CH2 CAVERN",       0, 1, "Chapter2_Cavern" },
    { "CH3 JAILHOUSE",    0, 2, "Chapter3_Jailhouse" },
    { "CH5 BOSS BARMAN",  0, 4, "Chapter5_BarmanFight" },
    { "CH6 BOSS SHERIFF", 0, 5, "Chapter6_SheriffFight" },
    { "HORDE ARENA",      2, 0, "HordeMode_Arena" },
    { "MAIN MENU",        1, 0, "MainMenu" },
};
#define NUM_WARPS ((int)(sizeof(k_warps) / sizeof(k_warps[0])))

static const float k_move_speeds[] = { 1.0f, 1.5f, 2.0f };
static const char *k_move_labels[] = { "1.0X", "1.5X", "2.0X" };
#define NUM_MOVE_SPEEDS 3

static const float k_game_speeds[] = { 0.5f, 1.0f, 1.25f, 1.5f, 2.0f };
static const char *k_game_labels[] = { "0.5X", "1.0X", "1.25X", "1.5X", "2.0X" };
#define NUM_GAME_SPEEDS 5

typedef enum {
    ACT_NONE = 0,
    ACT_FULL_HEAL,
    ACT_KILL_ENEMIES,
    ACT_ADD_GOLD,
    ACT_ADD_STONES,
    ACT_UNLOCK_UPGRADES,
    ACT_UNLOCK_CARDS,
    ACT_UNLOCK_ITEMS,
    ACT_UNLOCK_CHAPTERS,
    ACT_UNLOCK_HORDE,
    ACT_WARP,
} PendingAction;

static int      g_open = 0;
static int      g_tab  = 0;
static int      g_sel  = 0;
static int      g_wait_chord_release = 0;
static uint32_t g_prev_btn = 0;
static uint32_t g_tick_frame = 0;

/* Continuous toggles */
static int g_god_mode        = 0;
static int g_god_dirty_off   = 0;
static int g_inf_spirit      = 0;
static int g_one_hit_kill    = 0;
static int g_max_streak      = 0;
static int g_auto_qte        = 0;
static int g_auto_qte_dirty  = 0;
static int g_move_speed_idx  = 0; /* 0 = 1.0x */
static int g_game_speed_idx  = 1; /* 1 = 1.0x */
static int g_game_speed_dirty = 0;
static int g_warp_idx        = 0;

/* Baseline PlayerController speed tracking (per instance to avoid drift) */
static void *g_speed_pc      = NULL;
static float g_base_walk_spd = 0.0f;
static float g_base_run_spd  = 0.0f;

/* Pending one-shot action executed safely on main Unity/Mono thread */
static PendingAction g_pending_act = ACT_NONE;

/* Footer status message */
static char     g_status_msg[64] = "READY";
static uint64_t g_status_until_us = 0;

static void set_status(const char *msg) {
    if (!msg) return;
    snprintf(g_status_msg, sizeof(g_status_msg), "%s", msg);
    g_status_until_us = sceKernelGetProcessTimeWide() + 4000000ULL;
    LOGI("[TRAINER] %s", g_status_msg);
}

/* ---------------- Mono Reflection Helpers ---------------- */
static void assembly_finder_cb(void *assembly, void *user_data) {
    (void)user_data;
    if (!assembly || !g_m.assembly_get_image || !g_m.image_get_name) return;
    void *img = g_m.assembly_get_image(assembly);
    if (!img) return;
    const char *n = g_m.image_get_name(img);
    if (!n) return;
    if (strcmp(n, "Assembly-CSharp") == 0) g_m.img_game = img;
    else if (strcmp(n, "UnityEngine") == 0) g_m.img_unity = img;
    else if (strcmp(n, "mscorlib") == 0) g_m.img_mscorlib = img;
}

static int ensure_mono_ready(void) {
    if (!g_m.bound) return 0;
    if (!g_m.domain_get()) return 0;
    if (!g_m.img_game || !g_m.img_unity || !g_m.img_mscorlib) {
        g_m.assembly_foreach(assembly_finder_cb, NULL);
    }
    if (!g_m.img_game || !g_m.img_unity) return 0;
    if (!g_m.cls_bsgame) {
        g_m.cls_bsgame = g_m.class_from_name(g_m.img_game, "", "BsGame");
        g_m.cls_stats  = g_m.class_from_name(g_m.img_game, "", "BSPlayerStats");
        if (g_m.cls_stats && g_m.class_get_parent) {
            g_m.cls_stats_parent = g_m.class_get_parent(g_m.cls_stats);
        }
        g_m.cls_player = g_m.class_from_name(g_m.img_game, "", "PlayerController");
        g_m.cls_actor  = g_m.class_from_name(g_m.img_game, "", "ActorController");
        g_m.cls_enemy  = g_m.class_from_name(g_m.img_game, "", "EnemyController");
        g_m.cls_time   = g_m.class_from_name(g_m.img_unity, "UnityEngine", "Time");
        g_m.cls_uobj   = g_m.class_from_name(g_m.img_unity, "UnityEngine", "Object");
        g_m.cls_comp   = g_m.class_from_name(g_m.img_unity, "UnityEngine", "Component");
        if (g_m.img_mscorlib) {
            g_m.cls_array = g_m.class_from_name(g_m.img_mscorlib, "System", "Array");
        }
    }
    return (g_m.cls_bsgame != NULL);
}

static void log_exc(const char *tag, void *exc) {
    if (!exc) return;
    const char *cname = "?";
    if (g_m.object_get_class && g_m.class_get_name) {
        void *k = g_m.object_get_class(exc);
        if (k) cname = g_m.class_get_name(k);
    }
    LOGW("[TRAINER] %s exception: %s", tag, cname);
}

static void *find_field_hier(void *cls, const char *name) {
    if (!cls || !g_m.class_get_field) return NULL;
    void *cur = cls;
    while (cur) {
        void *f = g_m.class_get_field(cur, name);
        if (f) return f;
        cur = g_m.class_get_parent ? g_m.class_get_parent(cur) : NULL;
    }
    return NULL;
}

static void *find_method_hier(void *cls, const char *name, int argc) {
    if (!cls || !g_m.class_get_method) return NULL;
    void *cur = cls;
    while (cur) {
        void *m = g_m.class_get_method(cur, name, argc);
        if (m) return m;
        cur = g_m.class_get_parent ? g_m.class_get_parent(cur) : NULL;
    }
    return NULL;
}

/* Check UnityEngine.Object validity (op_Implicit / non-destroyed native pointer) */
static int is_unity_obj_alive(void *obj) {
    if (!obj) return 0;
    if (!g_m.cls_uobj) return 1;
    void *m_imp = g_m.class_get_method(g_m.cls_uobj, "op_Implicit", 1);
    if (!m_imp) return 1;
    void *params[1] = { obj };
    void *exc = NULL;
    void *res = g_m.runtime_invoke(m_imp, NULL, params, &exc);
    if (exc || !res) return 0;
    return (*(uint8_t *)g_m.object_unbox(res)) != 0;
}

static void *get_bsgame(void) {
    if (!ensure_mono_ready() || !g_m.cls_bsgame) return NULL;
    void *m = g_m.class_get_method(g_m.cls_bsgame, "get_Instance", 0);
    if (!m) return NULL;
    void *exc = NULL;
    void *inst = g_m.runtime_invoke(m, NULL, NULL, &exc);
    if (exc || !inst) return NULL;
    return is_unity_obj_alive(inst) ? inst : NULL;
}

static void *get_player_stats(void) {
    if (!ensure_mono_ready() || !g_m.cls_stats) return NULL;
    /* Primary: LumaExplicitSingletonComponent<BSPlayerStats>.get_InstanceExists / get_Instance */
    if (g_m.cls_stats_parent) {
        void *m_ex = g_m.class_get_method(g_m.cls_stats_parent, "get_InstanceExists", 0);
        void *m_in = g_m.class_get_method(g_m.cls_stats_parent, "get_Instance", 0);
        if (m_ex && m_in) {
            void *exc = NULL;
            void *r_ex = g_m.runtime_invoke(m_ex, NULL, NULL, &exc);
            if (!exc && r_ex && (*(uint8_t *)g_m.object_unbox(r_ex)) != 0) {
                void *inst = g_m.runtime_invoke(m_in, NULL, NULL, &exc);
                if (!exc && inst && is_unity_obj_alive(inst)) return inst;
            }
        }
    }
    /* Fallback: UnityEngine.Object.FindObjectOfType(typeof(BSPlayerStats)) */
    if (g_m.cls_uobj && g_m.class_get_type && g_m.type_get_object) {
        void *dom = g_m.domain_get();
        void *m_find = g_m.class_get_method(g_m.cls_uobj, "FindObjectOfType", 1);
        void *t = g_m.class_get_type(g_m.cls_stats);
        if (dom && m_find && t) {
            void *tobj = g_m.type_get_object(dom, t);
            if (tobj) {
                void *params[1] = { tobj };
                void *exc = NULL;
                void *inst = g_m.runtime_invoke(m_find, NULL, params, &exc);
                if (!exc && inst && is_unity_obj_alive(inst)) return inst;
            }
        }
    }
    return NULL;
}

static void *get_player_controller(void) {
    if (!ensure_mono_ready() || !g_m.cls_player) return NULL;
    void *m_ex = g_m.class_get_method(g_m.cls_player, "get_InstanceExists", 0);
    void *m_in = g_m.class_get_method(g_m.cls_player, "get_Instance", 0);
    if (!m_ex || !m_in) return NULL;
    void *exc = NULL;
    void *r_ex = g_m.runtime_invoke(m_ex, NULL, NULL, &exc);
    if (exc || !r_ex || (*(uint8_t *)g_m.object_unbox(r_ex)) == 0) return NULL;
    void *inst = g_m.runtime_invoke(m_in, NULL, NULL, &exc);
    if (exc || !inst) return NULL;
    return is_unity_obj_alive(inst) ? inst : NULL;
}

static float invoke_get_float(void *cls, void *obj, const char *name, float fallback) {
    void *m = find_method_hier(cls, name, 0);
    if (!m) return fallback;
    void *exc = NULL;
    void *r = g_m.runtime_invoke(m, obj, NULL, &exc);
    if (exc || !r) return fallback;
    return *(float *)g_m.object_unbox(r);
}

static void invoke_set_float(void *cls, void *obj, const char *name, float val) {
    void *m = find_method_hier(cls, name, 1);
    if (!m) return;
    void *params[1] = { &val };
    void *exc = NULL;
    g_m.runtime_invoke(m, obj, params, &exc);
    if (exc) log_exc(name, exc);
}

static void invoke_set_int(void *cls, void *obj, const char *name, int32_t val) {
    void *m = find_method_hier(cls, name, 1);
    if (!m) return;
    void *params[1] = { &val };
    void *exc = NULL;
    g_m.runtime_invoke(m, obj, params, &exc);
    if (exc) log_exc(name, exc);
}

static int32_t invoke_get_int(void *cls, void *obj, const char *name, int32_t fallback) {
    void *m = find_method_hier(cls, name, 0);
    if (!m) return fallback;
    void *exc = NULL;
    void *r = g_m.runtime_invoke(m, obj, NULL, &exc);
    if (exc || !r) return fallback;
    return *(int32_t *)g_m.object_unbox(r);
}

static void invoke_set_bool(void *cls, void *obj, const char *name, uint8_t val) {
    void *m = find_method_hier(cls, name, 1);
    if (!m) return;
    void *params[1] = { &val };
    void *exc = NULL;
    g_m.runtime_invoke(m, obj, params, &exc);
    if (exc) log_exc(name, exc);
}

static void invoke_void0(void *cls, void *obj, const char *name) {
    void *m = find_method_hier(cls, name, 0);
    if (!m) return;
    void *exc = NULL;
    g_m.runtime_invoke(m, obj, NULL, &exc);
    if (exc) log_exc(name, exc);
}

static void save_player_stats(void *stats) {
    if (!stats) return;
    void *m_save = g_m.class_get_method(g_m.cls_stats, "Save", 1);
    if (!m_save) return;
    uint8_t force = 1;
    void *params[1] = { &force };
    void *exc = NULL;
    g_m.runtime_invoke(m_save, stats, params, &exc);
    if (exc) log_exc("BSPlayerStats.Save", exc);
}

/* Iterate all live EnemyController objects via FindObjectsOfType(typeof(EnemyController))
 * Uses runtime-verified Mono 2.6.5 ARMv7 32-bit MonoArray layout (+12 max_length, +16 vector). */
static int for_each_live_enemy(void (*cb)(void *enemy, void *ud), void *ud) {
    if (!ensure_mono_ready() || !g_m.cls_enemy || !g_m.cls_uobj || !g_m.cls_array) return 0;
    if (!g_m.class_get_type || !g_m.type_get_object) return 0;
    void *dom = g_m.domain_get();
    void *m_find = g_m.class_get_method(g_m.cls_uobj, "FindObjectsOfType", 1);
    void *m_len  = g_m.class_get_method(g_m.cls_array, "get_Length", 0);
    void *t = g_m.class_get_type(g_m.cls_enemy);
    if (!dom || !m_find || !m_len || !t) return 0;
    void *tobj = g_m.type_get_object(dom, t);
    if (!tobj) return 0;
    void *params[1] = { tobj };
    void *exc = NULL;
    void *arr = g_m.runtime_invoke(m_find, NULL, params, &exc);
    if (exc || !arr) return 0;

    void *r_len = g_m.runtime_invoke(m_len, arr, NULL, &exc);
    if (exc || !r_len) return 0;
    int32_t len = *(int32_t *)g_m.object_unbox(r_len);
    if (len <= 0 || len > 128) return 0;

    /* Runtime invariant check: Mono 2.6.5 32-bit MonoArray.max_length is at offset +12 */
    uint32_t raw_len = *(const uint32_t *)((const uint8_t *)arr + 12);
    if (raw_len != (uint32_t)len) {
        LOGW("[TRAINER] MonoArray layout mismatch (raw_len=%u != len=%d)", (unsigned)raw_len, (int)len);
        return 0;
    }
    void **elems = (void **)((uint8_t *)arr + 16);
    void *f_alive = find_field_hier(g_m.cls_enemy, "isAlive");
    void *f_act   = find_field_hier(g_m.cls_enemy, "isActive");
    int count = 0;
    for (int32_t i = 0; i < len; i++) {
        void *en = elems[i];
        if (!en || !is_unity_obj_alive(en)) continue;
        if (f_alive && g_m.field_get_value) {
            uint8_t alive = 0;
            g_m.field_get_value(en, f_alive, &alive);
            if (!alive) continue;
        }
        if (f_act && g_m.field_get_value) {
            uint8_t act = 0;
            g_m.field_get_value(en, f_act, &act);
            if (!act) continue;
        }
        cb(en, ud);
        count++;
    }
    return count;
}

static void cb_ohk_enemy(void *enemy, void *ud) {
    (void)ud;
    float hp = invoke_get_float(g_m.cls_enemy, enemy, "get_CurHealth", 0.0f);
    if (hp > 1.0f) {
        invoke_set_float(g_m.cls_enemy, enemy, "set_CurHealth", 1.0f);
    }
}

typedef struct {
    void *player_go;
    void *empty_str;
    void *m_takedmg;
    int   killed;
} KillCtx;

static void cb_kill_enemy(void *enemy, void *ud) {
    KillCtx *ctx = (KillCtx *)ud;
    float hp = invoke_get_float(g_m.cls_enemy, enemy, "get_CurHealth", 0.0f);
    if (hp <= 0.0f) return;
    if (ctx->m_takedmg) {
        float dmg = 999999.0f;
        int32_t react_lvl = 3;
        float react_mod = 1.0f;
        float knockback = 0.0f;
        int32_t dmg_type = 0;
        uint8_t can_block = 0;
        void *params[9] = {
            ctx->player_go, &dmg, &react_lvl, &react_mod,
            ctx->empty_str, ctx->empty_str, &knockback, &dmg_type, &can_block
        };
        void *exc = NULL;
        g_m.runtime_invoke(ctx->m_takedmg, enemy, params, &exc);
        if (exc) {
            log_exc("EnemyController.TakeDamage", exc);
            invoke_set_float(g_m.cls_enemy, enemy, "set_CurHealth", 0.0f);
            invoke_void0(g_m.cls_enemy, enemy, "OnDead");
        }
        ctx->killed++;
    } else {
        invoke_set_float(g_m.cls_enemy, enemy, "set_CurHealth", 0.0f);
        invoke_void0(g_m.cls_enemy, enemy, "OnDead");
        ctx->killed++;
    }
}

/* ---------------- One-Shot Action Executor ---------------- */
static void execute_pending_action(PendingAction act) {
    if (!ensure_mono_ready()) {
        set_status("MONO NOT READY");
        return;
    }

    switch (act) {
    case ACT_FULL_HEAL: {
        void *pc = get_player_controller();
        void *st = get_player_stats();
        int done = 0;
        if (st) {
            float mhp = invoke_get_float(g_m.cls_stats, st, "get_MaxHealth", 100.0f);
            float msp = invoke_get_float(g_m.cls_stats, st, "get_MaxSpirit", 100.0f);
            invoke_set_float(g_m.cls_stats, st, "set_Health", mhp);
            invoke_set_float(g_m.cls_stats, st, "set_Spirit", msp);
            done = 1;
        }
        if (pc) {
            float mhp = invoke_get_float(g_m.cls_player, pc, "get_MaxHealth", 100.0f);
            float msp = invoke_get_float(g_m.cls_player, pc, "get_MaxSpirit", 100.0f);
            invoke_set_float(g_m.cls_player, pc, "set_CurHealth", mhp);
            invoke_set_float(g_m.cls_player, pc, "set_CurSpirit", msp);
            done = 1;
        }
        set_status(done ? "FULL HEALTH + SPIRIT RESTORED" : "NOT IN GAMEPLAY");
        break;
    }
    case ACT_KILL_ENEMIES: {
        KillCtx ctx;
        memset(&ctx, 0, sizeof(ctx));
        void *dom = g_m.domain_get();
        ctx.empty_str = dom ? g_m.string_new(dom, "") : NULL;
        ctx.m_takedmg = find_method_hier(g_m.cls_enemy, "TakeDamage", 9);
        void *pc = get_player_controller();
        if (pc && g_m.cls_comp) {
            void *m_go = find_method_hier(g_m.cls_player, "get_gameObject", 0);
            if (m_go) {
                void *exc = NULL;
                ctx.player_go = g_m.runtime_invoke(m_go, pc, NULL, &exc);
            }
        }
        for_each_live_enemy(cb_kill_enemy, &ctx);
        if (ctx.killed > 0) {
            char buf[64];
            snprintf(buf, sizeof(buf), "DEFEATED %d ENEMIES", ctx.killed);
            set_status(buf);
        } else {
            set_status("NO ACTIVE ENEMIES FOUND");
        }
        break;
    }
    case ACT_ADD_GOLD: {
        void *st = get_player_stats();
        if (!st) { set_status("STATS NOT LOADED YET"); break; }
        void *m = g_m.class_get_method(g_m.cls_stats, "AddGold", 3);
        if (!m) { set_status("ADDGOLD NOT FOUND"); break; }
        int32_t amt = 100000;
        uint8_t metrics = 0, ignore_wh = 1;
        void *params[3] = { &amt, &metrics, &ignore_wh };
        void *exc = NULL;
        g_m.runtime_invoke(m, st, params, &exc);
        if (exc) { log_exc("AddGold", exc); set_status("ADD GOLD FAILED"); break; }
        save_player_stats(st);
        int32_t cur = invoke_get_int(g_m.cls_stats, st, "get_Gold", 0);
        char buf[64];
        snprintf(buf, sizeof(buf), "+100K GOLD (TOTAL %d)", (int)cur);
        set_status(buf);
        break;
    }
    case ACT_ADD_STONES: {
        void *st = get_player_stats();
        if (!st) { set_status("STATS NOT LOADED YET"); break; }
        void *m = g_m.class_get_method(g_m.cls_stats, "AddSpiritStones", 3);
        if (!m) { set_status("ADDSTONES NOT FOUND"); break; }
        int32_t amt = 50;
        uint8_t metrics = 0, ignore_wh = 1;
        void *params[3] = { &amt, &metrics, &ignore_wh };
        void *exc = NULL;
        g_m.runtime_invoke(m, st, params, &exc);
        if (exc) { log_exc("AddSpiritStones", exc); set_status("ADD STONES FAILED"); break; }
        save_player_stats(st);
        int32_t cur = invoke_get_int(g_m.cls_stats, st, "get_SpiritStones", 0);
        char buf[64];
        snprintf(buf, sizeof(buf), "+50 STONES (TOTAL %d)", (int)cur);
        set_status(buf);
        break;
    }
    case ACT_UNLOCK_UPGRADES: {
        void *st = get_player_stats();
        if (!st) { set_status("STATS NOT LOADED YET"); break; }
        invoke_void0(g_m.cls_stats, st, "UnlockAllUpgrades");
        save_player_stats(st);
        set_status("ALL UPGRADES UNLOCKED");
        break;
    }
    case ACT_UNLOCK_CARDS: {
        void *st = get_player_stats();
        if (!st) { set_status("STATS NOT LOADED YET"); break; }
        invoke_void0(g_m.cls_stats, st, "UnlockAndBuyAllTechniques");
        save_player_stats(st);
        set_status("ALL SPIRIT CARDS UNLOCKED");
        break;
    }
    case ACT_UNLOCK_ITEMS: {
        void *st = get_player_stats();
        if (!st) { set_status("STATS NOT LOADED YET"); break; }
        invoke_void0(g_m.cls_stats, st, "UnlockAllItems");
        save_player_stats(st);
        set_status("ALL STORE ITEMS UNLOCKED");
        break;
    }
    case ACT_UNLOCK_CHAPTERS: {
        void *st = get_player_stats();
        if (!st) { set_status("STATS NOT LOADED YET"); break; }
        int32_t orig_diff = invoke_get_int(g_m.cls_stats, st, "get_Difficulty", 1);
        for (int32_t d = 0; d < 4; d++) {
            invoke_set_int(g_m.cls_stats, st, "set_Difficulty", d);
            invoke_set_int(g_m.cls_stats, st, "set_HighestUnlockedChapter", 5); /* EP1_CP6 */
        }
        invoke_set_int(g_m.cls_stats, st, "set_Difficulty", orig_diff);
        invoke_set_int(g_m.cls_stats, st, "set_CompletedDifficulty", 3); /* Insane */
        save_player_stats(st);
        set_status("ALL 6 CHAPTERS + DIFFICULTIES UNLOCKED");
        break;
    }
    case ACT_UNLOCK_HORDE: {
        void *st = get_player_stats();
        if (!st) { set_status("STATS NOT LOADED YET"); break; }
        invoke_set_bool(g_m.cls_stats, st, "set_ArenaUnlocked", 1);
        save_player_stats(st);
        set_status("HORDE ARENA UNLOCKED");
        break;
    }
    case ACT_WARP: {
        void *bg = get_bsgame();
        void *dom = g_m.domain_get();
        if (!bg || !dom) { set_status("BSGAME NOT READY"); break; }
        const WarpEntry *w = &k_warps[g_warp_idx];
        void *exc = NULL;
        if (w->kind == 0) {
            void *m = g_m.class_get_method(g_m.cls_bsgame, "LoadChapter", 6);
            if (m) {
                int32_t ch = w->chapter_idx;
                void *mstr = g_m.string_new(dom, w->scene_name);
                uint8_t b_music = 0, b_reset = 1, b_force = 1;
                void *params[6] = { &ch, mstr, &b_music, &b_reset, &b_force, NULL };
                g_m.runtime_invoke(m, bg, params, &exc);
            }
        } else if (w->kind == 1) {
            void *m = g_m.class_get_method(g_m.cls_bsgame, "LoadLevel", 5);
            if (m) {
                void *mstr = g_m.string_new(dom, w->scene_name);
                uint8_t b_force = 1, b_music = 0, b_reset = 1, b_save = 0;
                void *params[5] = { mstr, &b_force, &b_music, &b_reset, &b_save };
                g_m.runtime_invoke(m, bg, params, &exc);
            }
        } else if (w->kind == 2) {
            void *m = g_m.class_get_method(g_m.cls_bsgame, "StartHorde", 0);
            if (m) {
                g_m.runtime_invoke(m, bg, NULL, &exc);
            }
        }
        if (exc) {
            log_exc("Warp", exc);
            set_status("WARP FAILED");
        } else {
            char buf[64];
            snprintf(buf, sizeof(buf), "WARPING -> %s", w->label);
            set_status(buf);
            g_open = 0; /* Auto-close menu on warp */
        }
        break;
    }
    default:
        break;
    }
}

/* ---------------- Public API ---------------- */
void trainer_vita_bind_mono(void *mono_mod_ptr) {
    so_module *mod = (so_module *)mono_mod_ptr;
    memset(&g_m, 0, sizeof(g_m));
    if (!mod) return;
    g_m.domain_get         = (mono_domain_get_fn)so_symbol(mod, "mono_domain_get");
    g_m.assembly_foreach   = (mono_assembly_foreach_fn)so_symbol(mod, "mono_assembly_foreach");
    g_m.assembly_get_image = (mono_assembly_get_image_fn)so_symbol(mod, "mono_assembly_get_image");
    g_m.image_get_name     = (mono_image_get_name_fn)so_symbol(mod, "mono_image_get_name");
    g_m.class_from_name    = (mono_class_from_name_fn)so_symbol(mod, "mono_class_from_name");
    g_m.class_get_parent   = (mono_class_get_parent_fn)so_symbol(mod, "mono_class_get_parent");
    g_m.class_get_type     = (mono_class_get_type_fn)so_symbol(mod, "mono_class_get_type");
    g_m.type_get_object    = (mono_type_get_object_fn)so_symbol(mod, "mono_type_get_object");
    g_m.class_get_method   = (mono_class_get_method_fn)so_symbol(mod, "mono_class_get_method_from_name");
    g_m.class_get_field    = (mono_class_get_field_fn)so_symbol(mod, "mono_class_get_field_from_name");
    g_m.field_get_value    = (mono_field_get_value_fn)so_symbol(mod, "mono_field_get_value");
    g_m.field_set_value    = (mono_field_set_value_fn)so_symbol(mod, "mono_field_set_value");
    g_m.string_new         = (mono_string_new_fn)so_symbol(mod, "mono_string_new");
    g_m.runtime_invoke     = (mono_runtime_invoke_fn)so_symbol(mod, "mono_runtime_invoke");
    g_m.object_unbox       = (mono_object_unbox_fn)so_symbol(mod, "mono_object_unbox");
    g_m.object_get_class   = (mono_object_get_class_fn)so_symbol(mod, "mono_object_get_class");
    g_m.class_get_name     = (mono_class_get_name_fn)so_symbol(mod, "mono_class_get_name");

    g_m.bound = (g_m.domain_get && g_m.assembly_foreach && g_m.assembly_get_image &&
                 g_m.image_get_name && g_m.class_from_name && g_m.class_get_method &&
                 g_m.class_get_field && g_m.field_get_value && g_m.field_set_value &&
                 g_m.string_new && g_m.runtime_invoke && g_m.object_unbox);
    LOGI("[TRAINER] Mono runtime bridge bound=%d (toggle: L+R+SELECT)", g_m.bound);
}

void trainer_vita_toggle(void) {
    g_open = !g_open;
    g_wait_chord_release = 1;
    g_prev_btn = 0xFFFFFFFFu; /* Ignore held chord buttons until released */
    LOGI("[TRAINER] Menu %s (tab=%s)", g_open ? "OPENED" : "CLOSED", k_tab_names[g_tab]);
}

int trainer_vita_is_open(void) {
    return g_open;
}

static void activate_current_item(int dir) {
    /* dir: 0 = CROSS press, -1 = D-Pad Left, +1 = D-Pad Right */
    if (g_tab == 0) {
        switch (g_sel) {
        case 0:
            g_god_mode = !g_god_mode;
            if (!g_god_mode) g_god_dirty_off = 1;
            set_status(g_god_mode ? "GOD MODE: ON" : "GOD MODE: OFF");
            break;
        case 1:
            g_inf_spirit = !g_inf_spirit;
            set_status(g_inf_spirit ? "INFINITE SPIRIT: ON" : "INFINITE SPIRIT: OFF");
            break;
        case 2:
            g_one_hit_kill = !g_one_hit_kill;
            set_status(g_one_hit_kill ? "ONE-HIT KILL: ON" : "ONE-HIT KILL: OFF");
            break;
        case 3:
            g_max_streak = !g_max_streak;
            set_status(g_max_streak ? "MAX COMBO STREAK: ON" : "MAX COMBO STREAK: OFF");
            break;
        case 4:
            if (dir == 0) g_pending_act = ACT_FULL_HEAL;
            break;
        case 5:
            if (dir == 0) g_pending_act = ACT_KILL_ENEMIES;
            break;
        }
    } else if (g_tab == 1) {
        if (dir != 0) return;
        switch (g_sel) {
        case 0: g_pending_act = ACT_ADD_GOLD; break;
        case 1: g_pending_act = ACT_ADD_STONES; break;
        case 2: g_pending_act = ACT_UNLOCK_UPGRADES; break;
        case 3: g_pending_act = ACT_UNLOCK_CARDS; break;
        case 4: g_pending_act = ACT_UNLOCK_ITEMS; break;
        }
    } else if (g_tab == 2) {
        switch (g_sel) {
        case 0: if (dir == 0) g_pending_act = ACT_UNLOCK_CHAPTERS; break;
        case 1: if (dir == 0) g_pending_act = ACT_UNLOCK_HORDE; break;
        case 2:
            if (dir < 0) g_warp_idx = (g_warp_idx + NUM_WARPS - 1) % NUM_WARPS;
            else if (dir > 0) g_warp_idx = (g_warp_idx + 1) % NUM_WARPS;
            else g_pending_act = ACT_WARP;
            break;
        }
    } else if (g_tab == 3) {
        switch (g_sel) {
        case 0:
            g_auto_qte = !g_auto_qte;
            g_auto_qte_dirty = 1;
            set_status(g_auto_qte ? "AUTO-PASS QTE: ON" : "AUTO-PASS QTE: OFF");
            break;
        case 1:
            if (dir < 0) g_move_speed_idx = (g_move_speed_idx + NUM_MOVE_SPEEDS - 1) % NUM_MOVE_SPEEDS;
            else g_move_speed_idx = (g_move_speed_idx + 1) % NUM_MOVE_SPEEDS;
            {
                char buf[48];
                snprintf(buf, sizeof(buf), "MOVE SPEED: %s", k_move_labels[g_move_speed_idx]);
                set_status(buf);
            }
            break;
        case 2:
            if (dir < 0) g_game_speed_idx = (g_game_speed_idx + NUM_GAME_SPEEDS - 1) % NUM_GAME_SPEEDS;
            else g_game_speed_idx = (g_game_speed_idx + 1) % NUM_GAME_SPEEDS;
            g_game_speed_dirty = 1;
            {
                char buf[48];
                snprintf(buf, sizeof(buf), "GAME SPEED: %s", k_game_labels[g_game_speed_idx]);
                set_status(buf);
            }
            break;
        case 3:
            egl_shim_toggle_hud();
            set_status(egl_shim_get_hud() ? "PERF HUD: ON" : "PERF HUD: OFF");
            break;
        case 4:
            {
                int next_cap = (egl_shim_get_fps_cap() == 30) ? 60 : 30;
                egl_shim_set_fps_cap(next_cap);
                set_status(next_cap == 30 ? "FPS CAP: 30 FPS (LOCKED)" : "FPS CAP: 60 FPS (VSYNC)");
            }
            break;
        }
    }
}

void trainer_vita_handle_buttons(uint32_t buttons) {
    if (!g_open) return;
    if (g_wait_chord_release) {
        if ((buttons & (SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER | SCE_CTRL_SELECT)) != 0u) {
            return;
        }
        g_wait_chord_release = 0;
        g_prev_btn = buttons;
        return;
    }
    uint32_t rising = buttons & ~g_prev_btn;
    g_prev_btn = buttons;

    if (rising & SCE_CTRL_CIRCLE) {
        g_open = 0;
        LOGI("[TRAINER] Menu CLOSED (CIRCLE)");
        return;
    }
    if (rising & SCE_CTRL_LTRIGGER) {
        g_tab = (g_tab + NUM_TABS - 1) % NUM_TABS;
        if (g_sel >= k_tab_counts[g_tab]) g_sel = k_tab_counts[g_tab] - 1;
    } else if (rising & SCE_CTRL_RTRIGGER) {
        g_tab = (g_tab + 1) % NUM_TABS;
        if (g_sel >= k_tab_counts[g_tab]) g_sel = k_tab_counts[g_tab] - 1;
    }
    if (rising & SCE_CTRL_UP) {
        g_sel = (g_sel + k_tab_counts[g_tab] - 1) % k_tab_counts[g_tab];
    } else if (rising & SCE_CTRL_DOWN) {
        g_sel = (g_sel + 1) % k_tab_counts[g_tab];
    }
    if (rising & SCE_CTRL_LEFT) {
        activate_current_item(-1);
    } else if (rising & SCE_CTRL_RIGHT) {
        activate_current_item(1);
    } else if (rising & SCE_CTRL_CROSS) {
        activate_current_item(0);
    }
}

void trainer_vita_tick(void) {
    g_tick_frame++;

    /* 1. Execute any queued one-shot action */
    if (g_pending_act != ACT_NONE) {
        PendingAction act = g_pending_act;
        g_pending_act = ACT_NONE;
        execute_pending_action(act);
    }

    /* Fast path: zero Mono calls per frame when no continuous cheats are active */
    int any_cont = g_god_mode || g_god_dirty_off || g_inf_spirit || g_one_hit_kill ||
                   g_max_streak || g_auto_qte || g_auto_qte_dirty ||
                   (g_move_speed_idx != 0) || (g_speed_pc != NULL) ||
                   (g_game_speed_idx != 1) || g_game_speed_dirty;
    if (!any_cont) return;
    if (!ensure_mono_ready()) return;

    /* 2. Auto-Pass Demon Barrier QTE (BsGame.alwaysPassGestures) */
    if (g_auto_qte || g_auto_qte_dirty) {
        void *bg = get_bsgame();
        if (bg) {
            void *f_qte = find_field_hier(g_m.cls_bsgame, "alwaysPassGestures");
            if (f_qte) {
                uint8_t v = g_auto_qte ? 1 : 0;
                g_m.field_set_value(bg, f_qte, &v);
                g_auto_qte_dirty = 0;
            }
        }
    }

    /* 3. Game Speed (UnityEngine.Time.timeScale) — respect pause (timeScale <= 0.01f) */
    if ((g_game_speed_idx != 1 || g_game_speed_dirty) && g_m.cls_time) {
        float cur_ts = invoke_get_float(g_m.cls_time, NULL, "get_timeScale", 1.0f);
        float want_ts = k_game_speeds[g_game_speed_idx];
        if (cur_ts > 0.01f && fabsf(cur_ts - want_ts) > 0.01f) {
            invoke_set_float(g_m.cls_time, NULL, "set_timeScale", want_ts);
        }
        if (g_game_speed_idx == 1) g_game_speed_dirty = 0;
    }

    /* 4. PlayerController continuous modifiers (God Mode, Inf Spirit, Move Speed) */
    if (g_god_mode || g_god_dirty_off || g_inf_spirit || g_move_speed_idx != 0 || g_speed_pc != NULL) {
        void *pc = get_player_controller();
        if (pc) {
            if (g_god_mode || g_god_dirty_off) {
                void *f_dmg = find_field_hier(g_m.cls_player, "canTakeDamage");
                if (f_dmg) {
                    uint8_t allow = g_god_mode ? 0 : 1;
                    g_m.field_set_value(pc, f_dmg, &allow);
                }
                if (g_god_mode) {
                    float mhp = invoke_get_float(g_m.cls_player, pc, "get_MaxHealth", 100.0f);
                    float chp = invoke_get_float(g_m.cls_player, pc, "get_CurHealth", mhp);
                    if (chp < mhp - 0.1f) {
                        invoke_set_float(g_m.cls_player, pc, "set_CurHealth", mhp);
                    }
                }
                g_god_dirty_off = 0;
            }
            if (g_inf_spirit) {
                float msp = invoke_get_float(g_m.cls_player, pc, "get_MaxSpirit", 100.0f);
                float csp = invoke_get_float(g_m.cls_player, pc, "get_CurSpirit", msp);
                if (csp < msp - 0.1f) {
                    invoke_set_float(g_m.cls_player, pc, "set_CurSpirit", msp);
                }
            }
            if (g_move_speed_idx != 0 || g_speed_pc == pc) {
                void *f_walk = find_field_hier(g_m.cls_player, "walkSpeed");
                void *f_run  = find_field_hier(g_m.cls_player, "runSpeed");
                if (f_walk && f_run) {
                    if (g_speed_pc != pc) {
                        g_m.field_get_value(pc, f_walk, &g_base_walk_spd);
                        g_m.field_get_value(pc, f_run, &g_base_run_spd);
                        g_speed_pc = pc;
                    }
                    float mult = k_move_speeds[g_move_speed_idx];
                    float nw = g_base_walk_spd * mult;
                    float nr = g_base_run_spd * mult;
                    g_m.field_set_value(pc, f_walk, &nw);
                    g_m.field_set_value(pc, f_run, &nr);
                    if (g_move_speed_idx == 0) g_speed_pc = NULL;
                }
            }
        } else {
            g_speed_pc = NULL;
        }
    }

    /* 5. BSPlayerStats continuous modifiers (God Health sync, Inf Spirit sync, Max Streak) */
    if ((g_god_mode || g_inf_spirit || g_max_streak) && (g_tick_frame % 4u == 0u)) {
        void *st = get_player_stats();
        if (st) {
            if (g_god_mode) {
                float mhp = invoke_get_float(g_m.cls_stats, st, "get_MaxHealth", 100.0f);
                float chp = invoke_get_float(g_m.cls_stats, st, "get_Health", mhp);
                if (chp < mhp - 0.1f) invoke_set_float(g_m.cls_stats, st, "set_Health", mhp);
            }
            if (g_inf_spirit) {
                float msp = invoke_get_float(g_m.cls_stats, st, "get_MaxSpirit", 100.0f);
                float csp = invoke_get_float(g_m.cls_stats, st, "get_Spirit", msp);
                if (csp < msp - 0.1f) invoke_set_float(g_m.cls_stats, st, "set_Spirit", msp);
            }
            if (g_max_streak) {
                invoke_set_int(g_m.cls_stats, st, "set_StreakMeter", 999);
            }
        }
    }

    /* 6. One-Hit Kill: cap alive EnemyController HP to 1.0f at ~10 Hz */
    if (g_one_hit_kill && (g_tick_frame % 6u == 0u)) {
        for_each_live_enemy(cb_ohk_enemy, NULL);
    }
}

/* ---------------- Trainer Overlay UI ---------------- */
void trainer_vita_draw_overlay(void) {
    if (!g_open) return;

    const char *labels[6] = { NULL };
    char        vals[6][32];
    int         is_on[6] = { 0 };
    int         count = k_tab_counts[g_tab];
    memset(vals, 0, sizeof(vals));

    if (g_tab == 0) {
        labels[0] = "GOD MODE";            snprintf(vals[0], 32, "%s", g_god_mode ? "ON" : "OFF");     is_on[0] = g_god_mode;
        labels[1] = "INFINITE SPIRIT";     snprintf(vals[1], 32, "%s", g_inf_spirit ? "ON" : "OFF");   is_on[1] = g_inf_spirit;
        labels[2] = "ONE-HIT KILL";        snprintf(vals[2], 32, "%s", g_one_hit_kill ? "ON" : "OFF"); is_on[2] = g_one_hit_kill;
        labels[3] = "MAX COMBO STREAK";    snprintf(vals[3], 32, "%s", g_max_streak ? "ON" : "OFF");   is_on[3] = g_max_streak;
        labels[4] = "FULL HEAL NOW";       snprintf(vals[4], 32, "[PRESS X]");
        labels[5] = "KILL ALL ENEMIES";    snprintf(vals[5], 32, "[PRESS X]");
    } else if (g_tab == 1) {
        labels[0] = "ADD +100,000 GOLD";   snprintf(vals[0], 32, "[PRESS X]");
        labels[1] = "ADD +50 SPIRIT STONES"; snprintf(vals[1], 32, "[PRESS X]");
        labels[2] = "UNLOCK ALL UPGRADES"; snprintf(vals[2], 32, "[PRESS X]");
        labels[3] = "UNLOCK ALL CARDS";    snprintf(vals[3], 32, "[PRESS X]");
        labels[4] = "UNLOCK ALL ITEMS";    snprintf(vals[4], 32, "[PRESS X]");
    } else if (g_tab == 2) {
        labels[0] = "UNLOCK ALL CHAPTERS"; snprintf(vals[0], 32, "[PRESS X]");
        labels[1] = "UNLOCK HORDE ARENA";  snprintf(vals[1], 32, "[PRESS X]");
        labels[2] = "WARP TO SCENE";       snprintf(vals[2], 32, "< %s >", k_warps[g_warp_idx].label); is_on[2] = 1;
    } else {
        int hud = egl_shim_get_hud();
        int cap = egl_shim_get_fps_cap();
        labels[0] = "AUTO-PASS BARRIER QTE"; snprintf(vals[0], 32, "%s", g_auto_qte ? "ON" : "OFF"); is_on[0] = g_auto_qte;
        labels[1] = "MOVE SPEED";            snprintf(vals[1], 32, "< %s >", k_move_labels[g_move_speed_idx]); is_on[1] = (g_move_speed_idx != 0);
        labels[2] = "GAME SPEED";            snprintf(vals[2], 32, "< %s >", k_game_labels[g_game_speed_idx]); is_on[2] = (g_game_speed_idx != 1);
        labels[3] = "SHOW PERF HUD";         snprintf(vals[3], 32, "%s", hud ? "ON" : "OFF"); is_on[3] = hud;
        labels[4] = "FPS CAP";               snprintf(vals[4], 32, "< %d FPS >", cap); is_on[4] = (cap == 30);
    }

    const char *status = (sceKernelGetProcessTimeWide() <= g_status_until_us)
                             ? g_status_msg : "L+R+SELECT OR O: CLOSE";

    const char *val_ptrs[6];
    for (int i = 0; i < count; i++) val_ptrs[i] = vals[i];

    vita_overlay_draw_trainer(k_tab_names, NUM_TABS, g_tab,
                              labels, val_ptrs, is_on, count, g_sel, status);
}
