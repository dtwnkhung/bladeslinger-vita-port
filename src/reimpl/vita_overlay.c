#include "reimpl/vita_overlay.h"
#include "reimpl/logger.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#define OVL_SCREEN_W 960.0f
#define OVL_SCREEN_H 544.0f
#define OVL_MAX_VERTS 16384

typedef struct {
    float   x, y, z, w;
    uint8_t r, g, b, a;
} OvlVert;

static OvlVert g_verts[OVL_MAX_VERTS];
static int     g_nverts = 0;
static GLuint  g_ovl_prog = 0;
static GLuint  g_ovl_vbo  = 0;
static GLint   g_loc_pos  = 0;
static GLint   g_loc_col  = 1;
static int     g_ovl_ready = 0;
static GLsizei g_ovl_vp_w = 960;
static GLsizei g_ovl_vp_h = 544;

static const uint8_t g_font5x7[64][5] = {
    {0x00,0x00,0x00,0x00,0x00},{0x00,0x00,0x5F,0x00,0x00},{0x00,0x07,0x00,0x07,0x00},{0x14,0x7F,0x14,0x7F,0x14},
    {0x24,0x2A,0x7F,0x2A,0x12},{0x23,0x13,0x08,0x64,0x62},{0x36,0x49,0x55,0x22,0x50},{0x00,0x05,0x03,0x00,0x00},
    {0x00,0x1C,0x22,0x41,0x00},{0x00,0x41,0x22,0x1C,0x00},{0x14,0x08,0x3E,0x08,0x14},{0x08,0x08,0x3E,0x08,0x08},
    {0x00,0x50,0x30,0x00,0x00},{0x08,0x08,0x08,0x08,0x08},{0x00,0x60,0x60,0x00,0x00},{0x20,0x10,0x08,0x04,0x02},
    {0x3E,0x51,0x49,0x45,0x3E},{0x00,0x42,0x7F,0x40,0x00},{0x42,0x61,0x51,0x49,0x46},{0x21,0x41,0x45,0x4B,0x31},
    {0x18,0x14,0x12,0x7F,0x10},{0x27,0x45,0x45,0x45,0x39},{0x3C,0x4A,0x49,0x49,0x30},{0x01,0x71,0x09,0x05,0x03},
    {0x36,0x49,0x49,0x49,0x36},{0x06,0x49,0x49,0x29,0x1E},{0x00,0x36,0x36,0x00,0x00},{0x00,0x56,0x36,0x00,0x00},
    {0x08,0x14,0x22,0x41,0x00},{0x14,0x14,0x14,0x14,0x14},{0x00,0x41,0x22,0x14,0x08},{0x02,0x01,0x51,0x09,0x06},
    {0x32,0x49,0x79,0x41,0x3E},{0x7E,0x11,0x11,0x11,0x7E},{0x7F,0x49,0x49,0x49,0x36},{0x3E,0x41,0x41,0x41,0x22},
    {0x7F,0x41,0x41,0x22,0x1C},{0x7F,0x49,0x49,0x49,0x41},{0x7F,0x09,0x09,0x09,0x01},{0x3E,0x41,0x49,0x49,0x7A},
    {0x7F,0x08,0x08,0x08,0x7F},{0x00,0x41,0x7F,0x41,0x00},{0x20,0x40,0x41,0x3F,0x01},{0x7F,0x08,0x14,0x22,0x41},
    {0x7F,0x40,0x40,0x40,0x40},{0x7F,0x02,0x0C,0x02,0x7F},{0x7F,0x04,0x08,0x10,0x7F},{0x3E,0x41,0x41,0x41,0x3E},
    {0x7F,0x09,0x09,0x09,0x06},{0x3E,0x41,0x51,0x21,0x5E},{0x7F,0x09,0x19,0x29,0x46},{0x46,0x49,0x49,0x49,0x31},
    {0x01,0x01,0x7F,0x01,0x01},{0x3F,0x40,0x40,0x40,0x3F},{0x1F,0x20,0x40,0x20,0x1F},{0x3F,0x40,0x38,0x40,0x3F},
    {0x63,0x14,0x08,0x14,0x63},{0x07,0x08,0x70,0x08,0x07},{0x61,0x51,0x49,0x45,0x43},{0x00,0x7F,0x41,0x41,0x00},
    {0x02,0x04,0x08,0x10,0x20},{0x00,0x41,0x41,0x7F,0x00},{0x04,0x02,0x01,0x02,0x04},{0x40,0x40,0x40,0x40,0x40},
};

static const char *k_ovl_vs =
    "attribute highp vec4 a_pos;\n"
    "attribute lowp vec4 a_col;\n"
    "varying lowp vec4 v_col;\n"
    "void main() { gl_Position = a_pos; v_col = a_col; }\n";
static const char *k_ovl_fs =
    "precision mediump float;\n"
    "varying lowp vec4 v_col;\n"
    "void main() { gl_FragColor = v_col; }\n";

void vita_overlay_set_viewport(int w, int h) {
    if (w > 0 && h > 0) { g_ovl_vp_w = (GLsizei)w; g_ovl_vp_h = (GLsizei)h; }
}

void vita_overlay_init(void) {
    if (g_ovl_ready) return;
    GLuint vs = glCreateShader(GL_VERTEX_SHADER);
    GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
    glShaderSource(vs, 1, &k_ovl_vs, NULL); glCompileShader(vs);
    glShaderSource(fs, 1, &k_ovl_fs, NULL); glCompileShader(fs);
    GLuint p = glCreateProgram();
    glAttachShader(p, vs); glAttachShader(p, fs);
    glBindAttribLocation(p, 0, "a_pos");
    glBindAttribLocation(p, 1, "a_col");
    glLinkProgram(p);
    GLint ok = 0; glGetProgramiv(p, GL_LINK_STATUS, &ok);
    glDeleteShader(vs); glDeleteShader(fs);
    if (ok) {
        g_ovl_prog = p;
        g_loc_pos = glGetAttribLocation(p, "a_pos"); if (g_loc_pos < 0) g_loc_pos = 0;
        g_loc_col = glGetAttribLocation(p, "a_col"); if (g_loc_col < 0) g_loc_col = 1;
        glGenBuffers(1, &g_ovl_vbo);
        g_ovl_ready = 1;
    } else {
        glDeleteProgram(p);
    }
}

static inline float px_x(float x) { return (x / OVL_SCREEN_W) * 2.0f - 1.0f; }
static inline float px_y(float y) { return 1.0f - (y / OVL_SCREEN_H) * 2.0f; }

static void ovl_rect(float x, float y, float w, float h, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (g_nverts + 6 > OVL_MAX_VERTS) return;
    float x0 = px_x(x), x1 = px_x(x + w), y0 = px_y(y), y1 = px_y(y + h);
    OvlVert *v = &g_verts[g_nverts];
    v[0] = (OvlVert){ x0, y0, 0, 1, r, g, b, a };
    v[1] = (OvlVert){ x1, y0, 0, 1, r, g, b, a };
    v[2] = (OvlVert){ x1, y1, 0, 1, r, g, b, a };
    v[3] = (OvlVert){ x0, y0, 0, 1, r, g, b, a };
    v[4] = (OvlVert){ x1, y1, 0, 1, r, g, b, a };
    v[5] = (OvlVert){ x0, y1, 0, 1, r, g, b, a };
    g_nverts += 6;
}

static void ovl_text(float x, float y, float sc, const char *s, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (!s) return;
    float cx = x;
    while (*s) {
        int ch = toupper((unsigned char)*s++);
        if (ch >= 32 && ch <= 95) {
            const uint8_t *col = g_font5x7[ch - 32];
            for (int c = 0; c < 5; c++) {
                uint8_t bits = col[c];
                for (int row = 0; row < 7; row++) {
                    if (bits & (1u << row)) ovl_rect(cx + c * sc, y + row * sc, sc, sc, r, g, b, a);
                }
            }
        }
        cx += 6.0f * sc;
    }
}

static void ovl_flush(void) {
    if (!g_ovl_ready || g_nverts <= 0) { g_nverts = 0; return; }
    GLint prev_prog = 0, prev_vbo = 0, prev_fbo = 0;
    GLint prev_vp[4] = {0, 0, 960, 544};
    GLboolean prev_blend = glIsEnabled(GL_BLEND);
    GLboolean prev_depth = glIsEnabled(GL_DEPTH_TEST);
    GLboolean prev_cull  = glIsEnabled(GL_CULL_FACE);
    GLboolean prev_scis  = glIsEnabled(GL_SCISSOR_TEST);
    glGetIntegerv(GL_CURRENT_PROGRAM, &prev_prog);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &prev_vbo);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fbo);
    glGetIntegerv(GL_VIEWPORT, prev_vp);

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, g_ovl_vp_w, g_ovl_vp_h);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_SCISSOR_TEST);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

    glUseProgram(g_ovl_prog);
    glBindBuffer(GL_ARRAY_BUFFER, g_ovl_vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(g_nverts * (int)sizeof(OvlVert)), g_verts, GL_DYNAMIC_DRAW);
    glEnableVertexAttribArray((GLuint)g_loc_pos);
    glEnableVertexAttribArray((GLuint)g_loc_col);
    glVertexAttribPointer((GLuint)g_loc_pos, 4, GL_FLOAT, GL_FALSE, sizeof(OvlVert), (const void *)0);
    glVertexAttribPointer((GLuint)g_loc_col, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(OvlVert), (const void *)16);
    glDrawArrays(GL_TRIANGLES, 0, g_nverts);

    glBindBuffer(GL_ARRAY_BUFFER, (GLuint)prev_vbo);
    glUseProgram((GLuint)prev_prog);
    glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prev_fbo);
    glViewport(prev_vp[0], prev_vp[1], prev_vp[2], prev_vp[3]);
    if (prev_depth) glEnable(GL_DEPTH_TEST);
    if (prev_cull)  glEnable(GL_CULL_FACE);
    if (prev_scis)  glEnable(GL_SCISSOR_TEST);
    if (!prev_blend) glDisable(GL_BLEND);
    g_nverts = 0;
}

void vita_overlay_draw_boot_progress(float progress, const char *title, const char *subtitle) {
    vita_overlay_init();
    if (!g_ovl_ready) return;
    if (progress < 0.0f) progress = 0.0f;
    if (progress > 1.0f) progress = 1.0f;
    glClearColor(0.06f, 0.04f, 0.03f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    g_nverts = 0;
    ovl_text(290.0f, 165.0f, 4.0f, "BLADESLINGER", 240, 175, 70, 255);
    ovl_text(355.0f, 210.0f, 2.0f, "PS VITA PORT BSLG00001", 180, 150, 120, 255);
    if (title)    ovl_text(180.0f, 280.0f, 2.0f, title, 235, 235, 235, 255);
    if (subtitle) ovl_text(180.0f, 305.0f, 1.5f, subtitle, 180, 180, 180, 255);
    ovl_rect(180.0f, 340.0f, 600.0f, 22.0f, 55, 42, 34, 255);
    ovl_rect(183.0f, 343.0f, 594.0f * progress, 16.0f, 230, 130, 40, 255);
    ovl_flush();
    vglSwapBuffers(GL_FALSE);
}

void vita_overlay_draw_hud(float fps, float avg_ms, float max_ms,
                           uint32_t free_lpddr_mb, uint32_t free_cdram_mb,
                           uint32_t mono_used_mb, uint32_t draws) {
    if (!g_ovl_ready) vita_overlay_init();
    if (!g_ovl_ready) return;
    char l1[96], l2[96];
    snprintf(l1, sizeof(l1), "FPS %.1f AVG %.1fMS MAX %.1fMS DRW %u", fps, avg_ms, max_ms, (unsigned)draws);
    snprintf(l2, sizeof(l2), "RAM %uMB VRAM %uMB MONO %uMB",
             (unsigned)free_lpddr_mb, (unsigned)free_cdram_mb, (unsigned)mono_used_mb);
    g_nverts = 0;
    ovl_rect(8.0f, 8.0f, 430.0f, 44.0f, 0, 0, 0, 180);
    ovl_text(14.0f, 14.0f, 1.5f, l1, 100, 255, 140, 255);
    ovl_text(14.0f, 32.0f, 1.5f, l2, 230, 210, 110, 255);
    ovl_flush();
}
