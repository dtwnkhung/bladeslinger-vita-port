/*
 * input_vita.c — Hybrid PS Vita Gamepad + Front Touchscreen input for Bladeslinger (Unity 3.5.7).
 *
 * Maps into Unity 3.5.7's registered native methods:
 *   - nativeSetJoystickPosition(int devId, int axisId, float val)
 *   - nativeJoyButtonState(int devId, int btnIdx, jboolean down)
 *   - nativeKeyState(int keyCode, int unicodeChar, jboolean down, int scanCode, int devId)
 *   - nativeTouch(int ptrId, float x, float y, int action, jlong timeMs, int src)
 *
 * Because Bladeslinger's Android build routes player movement, camera look, and combat actions
 * through TwoHandCombatInputHandler / OneHandCombatInputHandler (UnityEngine.Input.GetTouch),
 * this module provides a zero-interference Dual-Analog + Physical Button -> Multi-Touch bridge
 * on dedicated virtual pointer IDs (4..6) while keeping native joystick/key events AND direct
 * 4-finger front touchscreen input (pointers 0..3) fully active:
 *   - Left Stick / D-Pad : Virtual Left VPad drag (ptr 4) + axes 0, 1
 *   - Right Stick        : Virtual Right Camera Look drag (ptr 5) + axes 3, 4
 *   - Square ([])        : Horizontal Slash swipe (ptr 6) + joystick button 2
 *   - Triangle (/\)      : Vertical Heavy Slash swipe (ptr 6) + joystick button 3
 *   - Cross (X)          : Dodge button (ptr 6) + joystick button 0
 *   - Circle (O)         : Shoot button (ptr 6) + joystick button 1
 *   - L Trigger          : Punch / Haymaker button (ptr 6) + joystick button 4
 *   - R Trigger          : Hold Block button (ptr 6) + joystick button 5
 *   - START              : Pause (KEYCODE_BACK=4 -> KeyCode.Escape + joystick button 7)
 *   - SELECT             : Inventory / Spirit Cards tap + joystick button 6
 *   - Front Touchscreen  : Direct multi-touch (ptrs 0..3) for menus, QTEs & 1H/2H gestures
 *   - L + R + SELECT     : Toggle In-Game Trainer menu (Combat / Gear / World / QoL & HUD)
 */
#include "reimpl/input_vita.h"
#include "reimpl/egl_shim.h"
#include "reimpl/test_harness.h"
#include "reimpl/trainer_vita.h"
#include "jni/unity_jni.h"
#include "reimpl/logger.h"

#include <math.h>
#include <string.h>
#include <psp2/ctrl.h>
#include <psp2/touch.h>
#include <psp2/kernel/processmgr.h>

typedef __attribute__((pcs("aapcs"))) void (*native_touch_fn)(JNIEnv *, jobject, jint, jfloat, jfloat, jint, jlong, jint);
typedef void (*native_joy_btn_fn)(JNIEnv *, jobject, jint, jint, jboolean);
typedef __attribute__((pcs("aapcs"))) void (*native_joy_axis_fn)(JNIEnv *, jobject, jint, jint, jfloat);
typedef void (*native_key_fn)(JNIEnv *, jobject, jint, jint, jboolean, int, jint);

/* Android MotionEvent actions */
#define ME_DOWN 0
#define ME_UP   1
#define ME_MOVE 2
#define ME_SRC_TOUCH 0x1002

/* Virtual touch geometry for 960x544 2-Hand HUD (verified on Vita3K) */
#define VPAD_ANCHOR_X 170.0f
#define VPAD_ANCHOR_Y 380.0f
#define VPAD_RADIUS   115.0f

#define CAM_ANCHOR_X  720.0f
#define CAM_ANCHOR_Y  240.0f
#define CAM_SPEED_X   15.0f
#define CAM_SPEED_Y   10.0f

/* Exact 960x544 2-Hand Combat HUD button centers (pixel-verified on Vita3K Run #41) */
#define HUD_DODGE_X   908.0f
#define HUD_DODGE_Y   494.0f
#define HUD_BLOCK_X    52.0f
#define HUD_BLOCK_Y   494.0f
#define HUD_PUNCH_X   808.0f
#define HUD_PUNCH_Y   494.0f
#define HUD_SHOOT_X   908.0f
#define HUD_SHOOT_Y   394.0f
#define HUD_INV_X     112.0f
#define HUD_INV_Y     134.0f

static uint32_t g_prev_buttons = 0;
static int      g_prev_hud_chord = 0;

/* Real front-touch active bounds queried via sceTouchGetPanelInfo (fallback: 0..1920 x 0..1088) */
static float    g_touch_min_x = 0.0f;
static float    g_touch_min_y = 0.0f;
static float    g_touch_span_x = 1920.0f;
static float    g_touch_span_y = 1088.0f;

/* Pointers 0..3: front touchscreen / replay touch */
static int      g_touch_active[4] = {0};
static float    g_touch_x[4] = {0}, g_touch_y[4] = {0};

/* Pointer 4: Left Stick / D-Pad -> VPadControl */
static int      g_lstick_down = 0;
static float    g_lstick_x = VPAD_ANCHOR_X, g_lstick_y = VPAD_ANCHOR_Y;

/* Pointer 5: Right Stick -> Camera Look */
static int      g_rstick_down = 0;
static float    g_rstick_x = CAM_ANCHOR_X, g_rstick_y = CAM_ANCHOR_Y;

/* Pointer 6: Face/Shoulder combat gestures & HUD button taps */
typedef enum { ACT_NONE = 0, ACT_SWIPE, ACT_TAP, ACT_HOLD_BLOCK } VirtActKind;
static VirtActKind g_vact_kind = ACT_NONE;
static int         g_vact_step = 0;
static int         g_vact_total = 0;
static float       g_vact_x0 = 0, g_vact_y0 = 0, g_vact_x1 = 0, g_vact_y1 = 0;
static float       g_vact_cur_x = 0, g_vact_cur_y = 0;
static int         g_slash_flip = 0;

static float stick_norm(uint8_t raw) {
    float v = ((float)raw - 128.0f) / 127.0f;
    if (fabsf(v) < 0.16f) return 0.0f;
    if (v > 1.0f) v = 1.0f;
    if (v < -1.0f) v = -1.0f;
    return v;
}

void input_vita_init(void) {
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
    SceTouchPanelInfo pinfo;
    memset(&pinfo, 0, sizeof(pinfo));
    if (sceTouchGetPanelInfo(SCE_TOUCH_PORT_FRONT, &pinfo) >= 0 &&
        pinfo.maxAaX > pinfo.minAaX && pinfo.maxAaY > pinfo.minAaY) {
        g_touch_min_x  = (float)pinfo.minAaX;
        g_touch_min_y  = (float)pinfo.minAaY;
        g_touch_span_x = (float)(pinfo.maxAaX - pinfo.minAaX);
        g_touch_span_y = (float)(pinfo.maxAaY - pinfo.minAaY);
    } else {
        g_touch_min_x  = 0.0f;
        g_touch_min_y  = 0.0f;
        g_touch_span_x = 1920.0f;
        g_touch_span_y = 1088.0f;
    }
    g_prev_buttons = 0;
    g_prev_hud_chord = 0;
    memset(g_touch_active, 0, sizeof(g_touch_active));
    g_lstick_down = 0;
    g_rstick_down = 0;
    g_vact_kind = ACT_NONE;
    g_vact_step = 0;
    g_vact_total = 0;
    LOGI("[INPUT] Hybrid PS Vita Dual-Analog + Button Bridge + Front Touchscreen initialized (touch=%.0fx%.0f)",
         g_touch_span_x, g_touch_span_y);
}

static void start_virt_swipe(native_touch_fn fn_touch, jobject player, jlong now_ms,
                             float x0, float y0, float x1, float y1, int frames) {
    if (g_vact_kind != ACT_NONE) {
        fn_touch(&jni, player, 6, g_vact_cur_x, g_vact_cur_y, ME_UP, now_ms, ME_SRC_TOUCH);
    }
    g_vact_kind  = ACT_SWIPE;
    g_vact_step  = 0;
    g_vact_total = frames;
    g_vact_x0 = x0; g_vact_y0 = y0;
    g_vact_x1 = x1; g_vact_y1 = y1;
    g_vact_cur_x = x0; g_vact_cur_y = y0;
    fn_touch(&jni, player, 6, x0, y0, ME_DOWN, now_ms, ME_SRC_TOUCH);
}

static void start_virt_tap(native_touch_fn fn_touch, jobject player, jlong now_ms,
                           float x, float y, int frames) {
    if (g_vact_kind != ACT_NONE) {
        fn_touch(&jni, player, 6, g_vact_cur_x, g_vact_cur_y, ME_UP, now_ms, ME_SRC_TOUCH);
    }
    g_vact_kind  = ACT_TAP;
    g_vact_step  = 0;
    g_vact_total = frames;
    g_vact_x0 = g_vact_x1 = g_vact_cur_x = x;
    g_vact_y0 = g_vact_y1 = g_vact_cur_y = y;
    fn_touch(&jni, player, 6, x, y, ME_DOWN, now_ms, ME_SRC_TOUCH);
}

void input_vita_poll_and_inject(jobject player) {
    native_touch_fn    fn_touch   = (native_touch_fn)unity_jni_get_native("nativeTouch");
    native_joy_btn_fn  fn_joy_btn = (native_joy_btn_fn)unity_jni_get_native("nativeJoyButtonState");
    native_joy_axis_fn fn_joy_ax  = (native_joy_axis_fn)unity_jni_get_native("nativeSetJoystickPosition");
    native_key_fn      fn_key     = (native_key_fn)unity_jni_get_native("nativeKeyState");

    SceCtrlData pad;
    memset(&pad, 0, sizeof(pad));
    pad.lx = pad.ly = pad.rx = pad.ry = 128;
    sceCtrlPeekBufferPositive(0, &pad, 1);

    /* When PS Vita system overlay / LiveArea / dialog intercepts input, neutralize
     * physical buttons, sticks & touch so system interactions never leak into gameplay. */
    int intercepted = (pad.buttons & SCE_CTRL_INTERCEPTED) != 0;
    if (intercepted) {
        pad.buttons = 0;
        pad.lx = pad.ly = pad.rx = pad.ry = 128;
    }

    SceTouchData td;
    memset(&td, 0, sizeof(td));
    if (!intercepted) {
        sceTouchPeek(SCE_TOUCH_PORT_FRONT, &td, 1);
    }

    ReplayOverride ov;
    test_harness_get_override(&ov);

    uint32_t buttons = ov.active ? ov.buttons : pad.buttons;
    uint8_t lx_u = ov.active ? ov.lx : pad.lx;
    uint8_t ly_u = ov.active ? ov.ly : pad.ly;
    uint8_t rx_u = ov.active ? ov.rx : pad.rx;
    uint8_t ry_u = ov.active ? ov.ry : pad.ry;

    /* Loader shortcut: L + R + SELECT toggles In-Game Trainer menu */
    uint32_t raw_buttons = buttons;
    int trainer_chord = ((buttons & (SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER | SCE_CTRL_SELECT)) ==
                         (SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER | SCE_CTRL_SELECT));
    if (trainer_chord && !g_prev_hud_chord) {
        trainer_vita_toggle();
    }
    g_prev_hud_chord = trainer_chord;
    if (trainer_chord) buttons &= ~(SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER | SCE_CTRL_SELECT);

    /* While Trainer overlay is open, route physical inputs to Trainer and block gameplay injection */
    if (trainer_vita_is_open()) {
        trainer_vita_handle_buttons(raw_buttons);
        if (fn_joy_ax) {
            fn_joy_ax(&jni, player, 1, 0, 0.0f);
            fn_joy_ax(&jni, player, 1, 1, 0.0f);
            fn_joy_ax(&jni, player, 1, 3, 0.0f);
            fn_joy_ax(&jni, player, 1, 4, 0.0f);
        }
        if (fn_touch) {
            jlong now_ms = (jlong)(sceKernelGetProcessTimeWide() / 1000ULL);
            for (int i = 0; i < 4; i++) {
                if (g_touch_active[i]) {
                    fn_touch(&jni, player, i, g_touch_x[i], g_touch_y[i], ME_UP, now_ms, ME_SRC_TOUCH);
                    g_touch_active[i] = 0;
                }
            }
            if (g_lstick_down) {
                fn_touch(&jni, player, 4, g_lstick_x, g_lstick_y, ME_UP, now_ms, ME_SRC_TOUCH);
                g_lstick_down = 0;
            }
            if (g_rstick_down) {
                fn_touch(&jni, player, 5, g_rstick_x, g_rstick_y, ME_UP, now_ms, ME_SRC_TOUCH);
                g_rstick_down = 0;
            }
            if (g_vact_kind != ACT_NONE) {
                fn_touch(&jni, player, 6, g_vact_cur_x, g_vact_cur_y, ME_UP, now_ms, ME_SRC_TOUCH);
                g_vact_kind = ACT_NONE;
            }
        }
        g_prev_buttons = raw_buttons;
        return;
    }

    /* Joystick axes (devId=1, matching Bladeslinger mainData InputManager):
     *   axis 0 = Horizontal (Left Stick X)
     *   axis 1 = Vertical   (Left Stick Y, mainData inv=1 so UP=-1 -> +1 forward)
     *   axis 3 = Camera X   (Right Stick X)
     *   axis 4 = Camera Y   (Right Stick Y) */
    float lx = stick_norm(lx_u);
    float ly = stick_norm(ly_u);
    if (buttons & SCE_CTRL_LEFT)  lx = -1.0f;
    if (buttons & SCE_CTRL_RIGHT) lx =  1.0f;
    if (buttons & SCE_CTRL_UP)    ly = -1.0f;
    if (buttons & SCE_CTRL_DOWN)  ly =  1.0f;
    float rx = stick_norm(rx_u);
    float ry = stick_norm(ry_u);

    if (fn_joy_ax) {
        fn_joy_ax(&jni, player, 1, 0, lx);
        fn_joy_ax(&jni, player, 1, 1, ly);
        fn_joy_ax(&jni, player, 1, 3, rx);
        fn_joy_ax(&jni, player, 1, 4, ry);
    }

    /* Native joystick buttons + Android keycodes */
    static const struct { uint32_t mask; int joy_idx; int keycode; } kMap[] = {
        { SCE_CTRL_CROSS,    0, 96  }, /* Dodge (joystick button 0 / BUTTON_A) */
        { SCE_CTRL_CIRCLE,   1, 97  }, /* Shoot (joystick button 1 / BUTTON_B) */
        { SCE_CTRL_SQUARE,   2, 99  }, /* Horizontal Attack (joystick button 2 / BUTTON_X) */
        { SCE_CTRL_TRIANGLE, 3, 100 }, /* Vertical Attack (joystick button 3 / BUTTON_Y) */
        { SCE_CTRL_LTRIGGER, 4, 102 }, /* Punch / Haymaker (joystick button 4 / L1) */
        { SCE_CTRL_RTRIGGER, 5, 103 }, /* Block (joystick button 5 / R1) */
        { SCE_CTRL_START,    7, 4   }, /* Pause (joystick button 7 / KEYCODE_BACK -> Escape) */
        { SCE_CTRL_SELECT,   6, 82  }, /* Inventory / Menu (joystick button 6 / KEYCODE_MENU) */
    };

    uint32_t changed  = buttons ^ g_prev_buttons;
    uint32_t pressed  = changed & buttons;
    uint32_t released = changed & ~buttons;

    for (size_t i = 0; i < sizeof(kMap) / sizeof(kMap[0]); i++) {
        if (changed & kMap[i].mask) {
            jboolean down = (buttons & kMap[i].mask) ? JNI_TRUE : JNI_FALSE;
            if (fn_joy_btn) fn_joy_btn(&jni, player, 1, kMap[i].joy_idx, down);
            if (fn_key)     fn_key(&jni, player, kMap[i].keycode, 0, down, 0, 1);
        }
    }
    g_prev_buttons = buttons;

    if (!fn_touch) return;
    jlong now_ms = (jlong)(sceKernelGetProcessTimeWide() / 1000ULL);

    /* 1. Front touchscreen / replay touch injection (pointers 0..3) */
    int cur_active[4] = {0};
    float cur_x[4] = {0}, cur_y[4] = {0};
    if (ov.active) {
        if (ov.has_touch) {
            cur_active[0] = 1;
            cur_x[0] = ov.tx;
            cur_y[0] = ov.ty;
        }
    } else {
        int n = (td.reportNum > 4) ? 4 : (int)td.reportNum;
        for (int i = 0; i < n; i++) {
            float nx = ((float)td.report[i].x - g_touch_min_x) / g_touch_span_x;
            float ny = ((float)td.report[i].y - g_touch_min_y) / g_touch_span_y;
            if (nx < 0.0f) nx = 0.0f;
            if (nx > 1.0f) nx = 1.0f;
            if (ny < 0.0f) ny = 0.0f;
            if (ny > 1.0f) ny = 1.0f;
            cur_active[i] = 1;
            cur_x[i] = nx * 960.0f;
            cur_y[i] = ny * 544.0f;
        }
    }
    for (int i = 0; i < 4; i++) {
        if (cur_active[i] && !g_touch_active[i]) {
            fn_touch(&jni, player, i, cur_x[i], cur_y[i], ME_DOWN, now_ms, ME_SRC_TOUCH);
            g_touch_x[i] = cur_x[i]; g_touch_y[i] = cur_y[i];
        } else if (cur_active[i] && g_touch_active[i]) {
            fn_touch(&jni, player, i, cur_x[i], cur_y[i], ME_MOVE, now_ms, ME_SRC_TOUCH);
            g_touch_x[i] = cur_x[i]; g_touch_y[i] = cur_y[i];
        } else if (!cur_active[i] && g_touch_active[i]) {
            fn_touch(&jni, player, i, g_touch_x[i], g_touch_y[i], ME_UP, now_ms, ME_SRC_TOUCH);
        }
        g_touch_active[i] = cur_active[i];
    }

    /* 2. Pointer 4: Left Stick / D-Pad -> Virtual Left VPadControl drag.
     * IMPORTANT: Send ME_DOWN alone on the first frame so Unity sees TouchPhase.Began
     * and invokes VPadControl.StartTouch(); send ME_MOVE starting on the next frame. */
    int l_moving = (lx != 0.0f || ly != 0.0f);
    if (l_moving) {
        if (!g_lstick_down) {
            g_lstick_x = VPAD_ANCHOR_X;
            g_lstick_y = VPAD_ANCHOR_Y;
            fn_touch(&jni, player, 4, g_lstick_x, g_lstick_y, ME_DOWN, now_ms, ME_SRC_TOUCH);
            g_lstick_down = 1;
        } else {
            g_lstick_x = VPAD_ANCHOR_X + lx * VPAD_RADIUS;
            g_lstick_y = VPAD_ANCHOR_Y + ly * VPAD_RADIUS;
            fn_touch(&jni, player, 4, g_lstick_x, g_lstick_y, ME_MOVE, now_ms, ME_SRC_TOUCH);
        }
    } else if (g_lstick_down) {
        fn_touch(&jni, player, 4, g_lstick_x, g_lstick_y, ME_UP, now_ms, ME_SRC_TOUCH);
        g_lstick_down = 0;
    }

    /* 3. Pointer 5: Right Stick -> Virtual Right-Half Camera Look drag.
     * Send ME_DOWN alone on frame 0 so Unity registers TouchPhase.Began cleanly;
     * negate X so pushing Right Stick RIGHT orbits camera RIGHT (natural twin-stick feel). */
    int r_moving = (rx != 0.0f || ry != 0.0f);
    if (r_moving) {
        if (!g_rstick_down) {
            g_rstick_x = CAM_ANCHOR_X;
            g_rstick_y = CAM_ANCHOR_Y;
            fn_touch(&jni, player, 5, g_rstick_x, g_rstick_y, ME_DOWN, now_ms, ME_SRC_TOUCH);
            g_rstick_down = 1;
        } else {
            g_rstick_x -= rx * CAM_SPEED_X;
            g_rstick_y += ry * CAM_SPEED_Y;
            if (g_rstick_x < 520.0f || g_rstick_x > 910.0f ||
                g_rstick_y < 95.0f  || g_rstick_y > 370.0f) {
                fn_touch(&jni, player, 5, g_rstick_x, g_rstick_y, ME_UP, now_ms, ME_SRC_TOUCH);
                g_rstick_down = 0; /* Re-anchors cleanly with ME_DOWN on next frame */
            } else {
                fn_touch(&jni, player, 5, g_rstick_x, g_rstick_y, ME_MOVE, now_ms, ME_SRC_TOUCH);
            }
        }
    } else if (g_rstick_down) {
        fn_touch(&jni, player, 5, g_rstick_x, g_rstick_y, ME_UP, now_ms, ME_SRC_TOUCH);
        g_rstick_down = 0;
    }

    /* 4. Pointer 6: Physical Face/Shoulder Combat Actions -> Gestures & 2-Hand HUD Buttons */
    int vact_started = 0;
    if (pressed & SCE_CTRL_SQUARE) {
        /* Horizontal Blade Slash (alternates L->R / R->L for combo chaining) */
        g_slash_flip ^= 1;
        if (g_slash_flip) {
            start_virt_swipe(fn_touch, player, now_ms, 560.0f, 255.0f, 790.0f, 255.0f, 6);
        } else {
            start_virt_swipe(fn_touch, player, now_ms, 790.0f, 255.0f, 560.0f, 255.0f, 6);
        }
        vact_started = 1;
    } else if (pressed & SCE_CTRL_TRIANGLE) {
        /* Vertical Heavy Slash */
        start_virt_swipe(fn_touch, player, now_ms, 675.0f, 150.0f, 675.0f, 365.0f, 6);
        vact_started = 1;
    } else if (pressed & SCE_CTRL_CROSS) {
        /* Dodge */
        start_virt_tap(fn_touch, player, now_ms, HUD_DODGE_X, HUD_DODGE_Y, 4);
        vact_started = 1;
    } else if (pressed & SCE_CTRL_CIRCLE) {
        /* Shoot (Gunblade) */
        start_virt_tap(fn_touch, player, now_ms, HUD_SHOOT_X, HUD_SHOOT_Y, 4);
        vact_started = 1;
    } else if (pressed & SCE_CTRL_LTRIGGER) {
        /* Punch / Haymaker */
        start_virt_tap(fn_touch, player, now_ms, HUD_PUNCH_X, HUD_PUNCH_Y, 4);
        vact_started = 1;
    } else if (pressed & SCE_CTRL_RTRIGGER) {
        /* Hold Block while R Trigger is held */
        if (g_vact_kind != ACT_NONE) {
            fn_touch(&jni, player, 6, g_vact_cur_x, g_vact_cur_y, ME_UP, now_ms, ME_SRC_TOUCH);
        }
        g_vact_kind  = ACT_HOLD_BLOCK;
        g_vact_cur_x = HUD_BLOCK_X;
        g_vact_cur_y = HUD_BLOCK_Y;
        fn_touch(&jni, player, 6, g_vact_cur_x, g_vact_cur_y, ME_DOWN, now_ms, ME_SRC_TOUCH);
        vact_started = 1;
    } else if (pressed & SCE_CTRL_SELECT) {
        /* Inventory / Spirit Cards */
        start_virt_tap(fn_touch, player, now_ms, HUD_INV_X, HUD_INV_Y, 4);
        vact_started = 1;
    }

    if (!vact_started && g_vact_kind == ACT_HOLD_BLOCK) {
        if (released & SCE_CTRL_RTRIGGER || !(buttons & SCE_CTRL_RTRIGGER)) {
            fn_touch(&jni, player, 6, g_vact_cur_x, g_vact_cur_y, ME_UP, now_ms, ME_SRC_TOUCH);
            g_vact_kind = ACT_NONE;
        } else {
            fn_touch(&jni, player, 6, g_vact_cur_x, g_vact_cur_y, ME_MOVE, now_ms, ME_SRC_TOUCH);
        }
    } else if (!vact_started && g_vact_kind == ACT_SWIPE) {
        g_vact_step++;
        float t = (g_vact_total > 0) ? ((float)g_vact_step / (float)g_vact_total) : 1.0f;
        if (t > 1.0f) t = 1.0f;
        g_vact_cur_x = g_vact_x0 + (g_vact_x1 - g_vact_x0) * t;
        g_vact_cur_y = g_vact_y0 + (g_vact_y1 - g_vact_y0) * t;
        if (g_vact_step >= g_vact_total) {
            fn_touch(&jni, player, 6, g_vact_cur_x, g_vact_cur_y, ME_UP, now_ms, ME_SRC_TOUCH);
            g_vact_kind = ACT_NONE;
        } else {
            fn_touch(&jni, player, 6, g_vact_cur_x, g_vact_cur_y, ME_MOVE, now_ms, ME_SRC_TOUCH);
        }
    } else if (!vact_started && g_vact_kind == ACT_TAP) {
        g_vact_step++;
        if (g_vact_step >= g_vact_total) {
            fn_touch(&jni, player, 6, g_vact_cur_x, g_vact_cur_y, ME_UP, now_ms, ME_SRC_TOUCH);
            g_vact_kind = ACT_NONE;
        } else {
            fn_touch(&jni, player, 6, g_vact_cur_x, g_vact_cur_y, ME_MOVE, now_ms, ME_SRC_TOUCH);
        }
    }
}
