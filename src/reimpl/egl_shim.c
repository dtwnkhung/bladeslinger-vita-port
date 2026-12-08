/*
 * egl_shim.c — GLES 2.0/1.1 -> vitaGL shim for Bladeslinger (Unity 3.5.7f6).
 *
 * Key features:
 *   - Hardware ATC_RGB4 (0x8C92) -> DXT1 & ATC_RGBA8 (0x87EE) -> DXT5 transcoding (4x-8x VRAM savings)
 *   - Sub-4x4 mip tail RGBA8888 fallback + ARM NEON 2x2 downscale for >1024px uncompressed textures
 *   - Shader cache in ux0:data/bladeslinger/shader_cache/ + GLSL ES 1.00 error diagnostics
 *   - Shadow-map depth-only FBO guard + 2-second [PERF] FPS/frame-time/RAM/VRAM telemetry
 */
#include "reimpl/egl_shim.h"
#include "reimpl/atc_decode.h"
#include "reimpl/dynlib.h"
#include "reimpl/mono_gc_vita.h"
#include "reimpl/vita_overlay.h"
#include "reimpl/trainer_vita.h"
#include "reimpl/test_harness.h"
#include "reimpl/logger.h"

#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <psp2/display.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <vitaGL.h>

#define DISP_W 960
#define DISP_H 544

static int      g_vgl_inited   = 0;
static volatile int g_show_hud = 0;
static volatile int g_fps_cap  = 60; /* 60 = native vsync (1 vblank), 30 = solid 30 FPS (2 vblanks) */
static int      g_last_vcount  = 0;
static int      g_last_vc_valid = 0;

/* Telemetry counters */
static uint32_t g_frame_count       = 0;
static uint32_t g_draws_this_frame  = 0;
static uint32_t g_tris_this_frame   = 0;
static uint32_t g_fbo_sw_this_frame = 0;
static uint32_t g_win_frames        = 0;
static uint64_t g_win_start_us      = 0;
static uint64_t g_last_swap_us      = 0;
static uint64_t g_win_max_frame_us  = 0;
static uint32_t g_win_draws_sum     = 0;
static uint64_t g_win_tris_sum      = 0;
static uint32_t g_win_fbo_sw_sum    = 0;
static float    g_last_fps          = 0.0f;
static float    g_last_avg_ms       = 0.0f;
static float    g_last_max_ms       = 0.0f;
static uint32_t g_last_free_ram_mb  = 0;
static uint32_t g_last_free_vram_mb = 0;
static uint32_t g_last_mono_mb      = 0;
static uint32_t g_last_draws        = 0;

static uint32_t g_shaders_compiled  = 0;
static uint32_t g_shaders_failed    = 0;
static uint32_t g_programs_linked   = 0;
static uint32_t g_programs_failed   = 0;
static int32_t  g_live_programs     = 0;
static uint32_t g_rebase_ebo_bytes  = 0;
static uint32_t g_atc_dxt1_count    = 0;
static uint32_t g_atc_dxt5_count    = 0;
static uint32_t g_atc_rgba_count    = 0;
static uint32_t g_rebased_draws     = 0;
static uint32_t g_tex_upload_kb     = 0;

/* Track bound FBO & attachments to guard depth-only shadow-map FBOs */
static GLuint g_cur_fbo = 0;
static uint8_t g_cur_fbo_valid = 0;
static GLuint g_dummy_color_tex = 0;

/* --------------------------------------------------------------------------
 * Expanded GLES 2.0 State Filter (deduplicates redundant GL -> vitaGL/GXM
 * state changes; invalidated after vita_overlay draws and resource deletes).
 * -------------------------------------------------------------------------- */
#define SF_MAX_TEX_UNITS 16
#define SF_CAP_COUNT      6

static uint8_t   g_sf_prog_valid = 0;
static GLuint    g_sf_prog = 0;
static uint8_t   g_sf_active_tex_valid = 0;
static uint32_t  g_sf_active_tex_unit = 0;
static uint8_t   g_sf_tex2d_valid[SF_MAX_TEX_UNITS];
static GLuint    g_sf_tex2d[SF_MAX_TEX_UNITS];
static uint8_t   g_sf_texcube_valid[SF_MAX_TEX_UNITS];
static GLuint    g_sf_texcube[SF_MAX_TEX_UNITS];
static uint8_t   g_sf_cap_valid[SF_CAP_COUNT];
static uint8_t   g_sf_cap_val[SF_CAP_COUNT];
static uint8_t   g_sf_depth_mask_valid = 0;
static GLboolean g_sf_depth_mask = GL_TRUE;
static uint8_t   g_sf_depth_func_valid = 0;
static GLenum    g_sf_depth_func = GL_LESS;
static uint8_t   g_sf_blend_valid = 0;
static GLenum    g_sf_blend_sr = GL_ONE, g_sf_blend_dr = GL_ZERO;
static GLenum    g_sf_blend_sa = GL_ONE, g_sf_blend_da = GL_ZERO;
static uint8_t   g_sf_cmask_valid = 0;
static GLboolean g_sf_cmask_r = GL_TRUE, g_sf_cmask_g = GL_TRUE;
static GLboolean g_sf_cmask_b = GL_TRUE, g_sf_cmask_a = GL_TRUE;
static uint8_t   g_sf_cull_valid = 0;
static GLenum    g_sf_cull_mode = GL_BACK;
static uint8_t   g_sf_front_valid = 0;
static GLenum    g_sf_front_mode = GL_CCW;
static uint8_t   g_sf_vp_valid = 0;
static GLint     g_sf_vp[4] = {0, 0, 0, 0};
static uint8_t   g_sf_scis_valid = 0;
static GLint     g_sf_scis[4] = {0, 0, 0, 0};
static uint8_t   g_bound_vbo_valid = 0;
static uint8_t   g_bound_ebo_valid = 0;
static uint32_t  g_attrib_en_valid_mask = 0;
static uint32_t  g_sf_total = 0;
static uint32_t  g_sf_skipped = 0;

void egl_shim_invalidate_gl_state(void) {
    g_sf_prog_valid = 0;
    g_sf_active_tex_valid = 0;
    memset(g_sf_tex2d_valid, 0, sizeof(g_sf_tex2d_valid));
    memset(g_sf_texcube_valid, 0, sizeof(g_sf_texcube_valid));
    memset(g_sf_cap_valid, 0, sizeof(g_sf_cap_valid));
    g_sf_depth_mask_valid = 0;
    g_sf_depth_func_valid = 0;
    g_sf_blend_valid = 0;
    g_sf_cmask_valid = 0;
    g_sf_cull_valid = 0;
    g_sf_front_valid = 0;
    g_sf_vp_valid = 0;
    g_sf_scis_valid = 0;
    g_cur_fbo_valid = 0;
    g_bound_vbo_valid = 0;
    g_bound_ebo_valid = 0;
    g_attrib_en_valid_mask = 0;
}

static inline int sf_cap_slot(GLenum cap) {
    switch (cap) {
        case GL_BLEND:               return 0;
        case GL_DEPTH_TEST:          return 1;
        case GL_CULL_FACE:           return 2;
        case GL_SCISSOR_TEST:        return 3;
        case GL_POLYGON_OFFSET_FILL: return 4;
        case 0x0BD0: /* GL_DITHER */ return 5;
        default:                     return -1;
    }
}

void egl_shim_set_fps_cap(int fps) {
    g_fps_cap = (fps == 30) ? 30 : 60;
    g_last_vc_valid = 0;
    LOGI("[VGL] FPS cap set to %d FPS", g_fps_cap);
}

int egl_shim_get_fps_cap(void) {
    return g_fps_cap;
}

void egl_shim_toggle_hud(void) {
    g_show_hud = !g_show_hud;
    LOGI("[HUD] Performance overlay %s", g_show_hud ? "ON" : "OFF");
}

int egl_shim_get_hud(void) {
    return g_show_hud;
}

void egl_shim_ensure_vgl_init(void) {
    if (g_vgl_inited) return;
    g_vgl_inited = 1;

    vglSetSemanticBindingMode(VGL_MODE_POSTPONED);
    vglSetShaderCachePath(DATA_PATH "shader_cache");
    /* Use FP16 fast precision & fast int ALU on SGX543MP4+ USSE2 while keeping SHARK_OPT_SAFE stability */
    vglSetupRuntimeShaderCompiler(SHARK_OPT_SAFE, GL_TRUE, GL_TRUE, GL_TRUE);
    vglSetParamBufferSize(8u * 1024u * 1024u);
    vglSetCircularPoolSize(8u * 1024u * 1024u);
    vglInitWithCustomSizes(
        0x100000,               /* legacy pool 1 MB */
        DISP_W, DISP_H,
        28u * 1024u * 1024u,    /* RAM pool 28 MB (right-sized for Low preset, +8 MB LPDDR headroom) */
        64u * 1024u * 1024u,    /* CDRAM pool 64 MB (fbo=0, DXT1/DXT5 half-res, +16 MB CDRAM headroom) */
        12u * 1024u * 1024u,    /* PHYCONT pool 12 MB (+4 MB PHYCONT headroom) */
        0,
        SCE_GXM_MULTISAMPLE_NONE
    );
    vglWaitVblankStart(GL_TRUE);
    glHint(GL_TEXTURE_COMPRESSION_HINT, GL_NICEST);
    vita_overlay_set_viewport(DISP_W, DISP_H);
    egl_shim_invalidate_gl_state();

    /* Optional runtime FPS cap override via ux0:data/bladeslinger/fps_cap.txt (30 or 60) */
    FILE *fc = fopen(DATA_PATH "fps_cap.txt", "rb");
    if (fc) {
        int val = 60;
        if (fscanf(fc, "%d", &val) == 1 && val == 30) {
            g_fps_cap = 30;
        }
        fclose(fc);
    }

    g_win_start_us = sceKernelGetProcessTimeWide();
    g_last_swap_us = g_win_start_us;
    LOGI("[VGL] vitaGL initialized (%dx%d, vsync=ON, fps_cap=%d, raw renderer=\"%s\")",
         DISP_W, DISP_H, g_fps_cap, (const char *)glGetString(GL_RENDERER));
}

void egl_shim_boot_progress(float progress, const char *title, const char *subtitle) {
    egl_shim_ensure_vgl_init();
    vita_overlay_draw_boot_progress(progress, title, subtitle);
}

void egl_shim_swap_buffers(void) {
    if (g_show_hud) {
        vita_overlay_draw_hud(g_last_fps, g_last_avg_ms, g_last_max_ms,
                              g_last_free_ram_mb, g_last_free_vram_mb,
                              g_last_mono_mb, g_last_draws);
    }
    trainer_vita_draw_overlay();

    /* Solid 30 FPS cap (VitaKotor2 2-VBlank pattern): ensure at least 2 hardware 60 Hz
     * vblanks elapse between presents (exact 30.0 FPS / 33.33 ms, zero busy-wait CPU burn,
     * and zero wait whenever a heavy frame already spanned >= 2 vblanks). */
    if (g_fps_cap == 30 && g_last_vc_valid) {
        for (int tries = 0; tries < 2; tries++) {
            int delta = sceDisplayGetVcount() - g_last_vcount;
            if (delta >= 2 || delta < 0) break;
            sceDisplayWaitVblankStart();
        }
    }

    uint32_t draws_cur = g_draws_this_frame;
    uint32_t tris_cur  = g_tris_this_frame;
    uint32_t fbo_cur   = g_fbo_sw_this_frame;
    g_last_draws = draws_cur;
    g_draws_this_frame = 0;
    g_tris_this_frame  = 0;
    g_fbo_sw_this_frame = 0;
    g_frame_count++;

    test_harness_on_frame_presented(g_frame_count, g_last_fps, g_last_avg_ms,
                                    (float)((sceKernelGetProcessTimeWide() > g_last_swap_us)
                                            ? (sceKernelGetProcessTimeWide() - g_last_swap_us) : 0ULL) / 1000.0f);
    vglSwapBuffers(GL_FALSE);

    uint64_t now = sceKernelGetProcessTimeWide();
    g_last_vcount = sceDisplayGetVcount();
    g_last_vc_valid = 1;
    uint64_t dt = (now > g_last_swap_us) ? (now - g_last_swap_us) : 0ULL;
    g_last_swap_us = now;

    if (dt > g_win_max_frame_us) g_win_max_frame_us = dt;
    g_win_frames++;
    g_win_draws_sum += draws_cur;
    g_win_tris_sum  += tris_cur;
    g_win_fbo_sw_sum += fbo_cur;

    uint64_t win_us = (now > g_win_start_us) ? (now - g_win_start_us) : 0ULL;
    if (win_us >= 2000000ULL && g_win_frames > 0) {
        float secs = (float)win_us / 1000000.0f;
        g_last_fps    = (float)g_win_frames / secs;
        g_last_avg_ms = ((float)win_us / 1000.0f) / (float)g_win_frames;
        g_last_max_ms = (float)g_win_max_frame_us / 1000.0f;
        uint32_t avg_draws = g_win_draws_sum / g_win_frames;
        uint32_t avg_tris  = (uint32_t)(g_win_tris_sum / g_win_frames);
        uint32_t avg_fbo   = g_win_fbo_sw_sum / g_win_frames;
        uint32_t sf_pct    = g_sf_total ? (uint32_t)((uint64_t)g_sf_skipped * 100ULL / (uint64_t)g_sf_total) : 0u;

        SceKernelFreeMemorySizeInfo mi;
        memset(&mi, 0, sizeof(mi));
        mi.size = sizeof(mi);
        sceKernelGetFreeMemorySize(&mi);
        g_last_free_ram_mb  = (uint32_t)(mi.size_user / (1024u * 1024u));
        g_last_free_vram_mb = (uint32_t)(mi.size_cdram / (1024u * 1024u));
        uint32_t mt = 0, mu = 0, mp = 0;
        mono_gc_vita_get_stats(&mt, &mu, &mp);
        g_last_mono_mb = mu;

        struct mallinfo mheap = mallinfo();
        uint32_t heap_mb = (uint32_t)((size_t)mheap.uordblks / (1024u * 1024u));
        LOGI("[PERF] frame=%u fps=%.1f avg=%.1fms max=%.1fms draws=%u tris=%u fbo=%u sf=%u%% lpddr=%uMB vram=%uMB heap=%uMB mono=%u/%uMB(pk=%u) sh=%u/%u lp=%d rb_kb=%u tex_mb=%u atc=%u/%u/%u rb=%u",
             (unsigned)g_frame_count, g_last_fps, g_last_avg_ms, g_last_max_ms,
             (unsigned)avg_draws, (unsigned)avg_tris, (unsigned)avg_fbo, (unsigned)sf_pct,
             (unsigned)g_last_free_ram_mb, (unsigned)g_last_free_vram_mb, (unsigned)heap_mb,
             (unsigned)mu, (unsigned)mt, (unsigned)mp,
             (unsigned)g_shaders_compiled, (unsigned)g_programs_linked, (int)g_live_programs,
             (unsigned)(g_rebase_ebo_bytes / 1024u), (unsigned)(g_tex_upload_kb / 1024u),
             (unsigned)g_atc_dxt1_count, (unsigned)g_atc_dxt5_count, (unsigned)g_atc_rgba_count,
             (unsigned)g_rebased_draws);

        g_win_start_us     = now;
        g_win_frames       = 0;
        g_win_max_frame_us = 0;
        g_win_draws_sum    = 0;
        g_win_tris_sum     = 0;
        g_win_fbo_sw_sum   = 0;
        g_sf_total         = 0;
        g_sf_skipped       = 0;
    }
}

/* --------------------------------------------------------------------------
 * GLES 2.0 / 1.1 State Filter Wrappers
 * -------------------------------------------------------------------------- */
void bs_glUseProgram(GLuint program) {
    g_sf_total++;
    if (g_sf_prog_valid && g_sf_prog == program) { g_sf_skipped++; return; }
    g_sf_prog_valid = 1;
    g_sf_prog = program;
    glUseProgram(program);
}

void bs_glActiveTexture(GLenum texture) {
    g_sf_total++;
    uint32_t unit = (uint32_t)(texture - GL_TEXTURE0);
    if (unit < SF_MAX_TEX_UNITS) {
        if (g_sf_active_tex_valid && g_sf_active_tex_unit == unit) { g_sf_skipped++; return; }
        g_sf_active_tex_valid = 1;
        g_sf_active_tex_unit = unit;
    } else {
        g_sf_active_tex_valid = 0;
    }
    glActiveTexture(texture);
}

void bs_glBindTexture(GLenum target, GLuint texture) {
    g_sf_total++;
    uint32_t unit = g_sf_active_tex_valid ? g_sf_active_tex_unit : 0u;
    if (g_sf_active_tex_valid && unit < SF_MAX_TEX_UNITS) {
        if (target == GL_TEXTURE_2D) {
            if (g_sf_tex2d_valid[unit] && g_sf_tex2d[unit] == texture) { g_sf_skipped++; return; }
            g_sf_tex2d_valid[unit] = 1;
            g_sf_tex2d[unit] = texture;
        } else if (target == GL_TEXTURE_CUBE_MAP) {
            if (g_sf_texcube_valid[unit] && g_sf_texcube[unit] == texture) { g_sf_skipped++; return; }
            g_sf_texcube_valid[unit] = 1;
            g_sf_texcube[unit] = texture;
        }
    }
    glBindTexture(target, texture);
}

void bs_glEnable(GLenum cap) {
    g_sf_total++;
    int slot = sf_cap_slot(cap);
    if (slot >= 0) {
        if (g_sf_cap_valid[slot] && g_sf_cap_val[slot] == 1) { g_sf_skipped++; return; }
        g_sf_cap_valid[slot] = 1;
        g_sf_cap_val[slot] = 1;
    }
    glEnable(cap);
}

void bs_glDisable(GLenum cap) {
    g_sf_total++;
    int slot = sf_cap_slot(cap);
    if (slot >= 0) {
        if (g_sf_cap_valid[slot] && g_sf_cap_val[slot] == 0) { g_sf_skipped++; return; }
        g_sf_cap_valid[slot] = 1;
        g_sf_cap_val[slot] = 0;
    }
    glDisable(cap);
}

void bs_glDepthMask(GLboolean flag) {
    g_sf_total++;
    GLboolean nf = flag ? GL_TRUE : GL_FALSE;
    if (g_sf_depth_mask_valid && g_sf_depth_mask == nf) { g_sf_skipped++; return; }
    g_sf_depth_mask_valid = 1;
    g_sf_depth_mask = nf;
    glDepthMask(nf);
}

void bs_glDepthFunc(GLenum func) {
    g_sf_total++;
    if (g_sf_depth_func_valid && g_sf_depth_func == func) { g_sf_skipped++; return; }
    g_sf_depth_func_valid = 1;
    g_sf_depth_func = func;
    glDepthFunc(func);
}

void bs_glBlendFunc(GLenum sfactor, GLenum dfactor) {
    g_sf_total++;
    if (g_sf_blend_valid &&
        g_sf_blend_sr == sfactor && g_sf_blend_dr == dfactor &&
        g_sf_blend_sa == sfactor && g_sf_blend_da == dfactor) {
        g_sf_skipped++;
        return;
    }
    g_sf_blend_valid = 1;
    g_sf_blend_sr = g_sf_blend_sa = sfactor;
    g_sf_blend_dr = g_sf_blend_da = dfactor;
    glBlendFunc(sfactor, dfactor);
}

void bs_glBlendFuncSeparate(GLenum srcRGB, GLenum dstRGB, GLenum srcAlpha, GLenum dstAlpha) {
    g_sf_total++;
    if (g_sf_blend_valid &&
        g_sf_blend_sr == srcRGB && g_sf_blend_dr == dstRGB &&
        g_sf_blend_sa == srcAlpha && g_sf_blend_da == dstAlpha) {
        g_sf_skipped++;
        return;
    }
    g_sf_blend_valid = 1;
    g_sf_blend_sr = srcRGB;
    g_sf_blend_dr = dstRGB;
    g_sf_blend_sa = srcAlpha;
    g_sf_blend_da = dstAlpha;
    glBlendFuncSeparate(srcRGB, dstRGB, srcAlpha, dstAlpha);
}

void bs_glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a) {
    g_sf_total++;
    GLboolean nr = r ? GL_TRUE : GL_FALSE;
    GLboolean ng = g ? GL_TRUE : GL_FALSE;
    GLboolean nb = b ? GL_TRUE : GL_FALSE;
    GLboolean na = a ? GL_TRUE : GL_FALSE;
    if (g_sf_cmask_valid &&
        g_sf_cmask_r == nr && g_sf_cmask_g == ng &&
        g_sf_cmask_b == nb && g_sf_cmask_a == na) {
        g_sf_skipped++;
        return;
    }
    g_sf_cmask_valid = 1;
    g_sf_cmask_r = nr; g_sf_cmask_g = ng; g_sf_cmask_b = nb; g_sf_cmask_a = na;
    glColorMask(nr, ng, nb, na);
}

void bs_glCullFace(GLenum mode) {
    g_sf_total++;
    if (g_sf_cull_valid && g_sf_cull_mode == mode) { g_sf_skipped++; return; }
    g_sf_cull_valid = 1;
    g_sf_cull_mode = mode;
    glCullFace(mode);
}

void bs_glFrontFace(GLenum mode) {
    g_sf_total++;
    if (g_sf_front_valid && g_sf_front_mode == mode) { g_sf_skipped++; return; }
    g_sf_front_valid = 1;
    g_sf_front_mode = mode;
    glFrontFace(mode);
}

void bs_glViewport(GLint x, GLint y, GLsizei width, GLsizei height) {
    g_sf_total++;
    if (g_sf_vp_valid &&
        g_sf_vp[0] == x && g_sf_vp[1] == y &&
        g_sf_vp[2] == (GLint)width && g_sf_vp[3] == (GLint)height) {
        g_sf_skipped++;
        return;
    }
    g_sf_vp_valid = 1;
    g_sf_vp[0] = x; g_sf_vp[1] = y; g_sf_vp[2] = (GLint)width; g_sf_vp[3] = (GLint)height;
    glViewport(x, y, width, height);
}

void bs_glScissor(GLint x, GLint y, GLsizei width, GLsizei height) {
    g_sf_total++;
    if (g_sf_scis_valid &&
        g_sf_scis[0] == x && g_sf_scis[1] == y &&
        g_sf_scis[2] == (GLint)width && g_sf_scis[3] == (GLint)height) {
        g_sf_skipped++;
        return;
    }
    g_sf_scis_valid = 1;
    g_sf_scis[0] = x; g_sf_scis[1] = y; g_sf_scis[2] = (GLint)width; g_sf_scis[3] = (GLint)height;
    glScissor(x, y, width, height);
}

/* --------------------------------------------------------------------------
 * GLES 2.0 / 1.1 Wrappers
 * -------------------------------------------------------------------------- */
const GLubyte *bs_glGetString(GLenum name) {
    switch (name) {
        case GL_VENDOR:
            return (const GLubyte *)"Qualcomm";
        case GL_RENDERER:
            /* Select Bladeslinger's official Low preset in PlatformQualitySettings
             * (Gpu=Adreno205, Cpu=Low): ShaderLOD=100, SAVE_FILLRATE, Blob shadows,
             * Reflections=Off, ScreenFX/DOF/Refraction/Lukemaps=Off, BlingCPU/Fillrate=Off,
             * BlendWeights=1, MaxMeshLOD=1, Aniso=Off, while preserving Fog, WeaponTrails,
             * LightProbes, and native 960x544 Vita resolution. */
            return (const GLubyte *)"Adreno (TM) 205";
        case GL_VERSION:
            return (const GLubyte *)"OpenGL ES 2.0 build 1.8";
        case GL_SHADING_LANGUAGE_VERSION:
            return (const GLubyte *)"OpenGL ES GLSL ES 1.00";
        case GL_EXTENSIONS:
            return (const GLubyte *)
                "GL_AMD_compressed_ATC_texture "
                "GL_OES_compressed_ETC1_RGB8_texture "
                "GL_EXT_texture_compression_dxt1 "
                "GL_EXT_texture_compression_s3tc "
                "GL_OES_framebuffer_object "
                "GL_OES_depth24 "
                "GL_OES_packed_depth_stencil "
                "GL_OES_rgb8_rgba8 "
                "GL_OES_texture_npot "
                "GL_IMG_texture_npot";
        default:
            return glGetString(name);
    }
}

void bs_glGetIntegerv(GLenum pname, GLint *params) {
    if (!params) return;
    switch (pname) {
        case GL_MAX_TEXTURE_SIZE:            *params = 2048; return;
        case GL_MAX_CUBE_MAP_TEXTURE_SIZE:   *params = 1024; return;
        case GL_MAX_RENDERBUFFER_SIZE:       *params = 2048; return;
        case GL_MAX_TEXTURE_IMAGE_UNITS:     *params = 8; return;
        case GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS: *params = 8; return;
        case GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS:   *params = 4; return;
        case GL_MAX_VERTEX_ATTRIBS:          *params = 16; return;
        case GL_MAX_VERTEX_UNIFORM_VECTORS:  *params = 256; return;
        case GL_MAX_FRAGMENT_UNIFORM_VECTORS:*params = 256; return;
        case GL_MAX_VARYING_VECTORS:         *params = 10; return;
        case 0x86A2: /* GL_NUM_COMPRESSED_TEXTURE_FORMATS */
            *params = 4; return;
        case 0x86A3: /* GL_COMPRESSED_TEXTURE_FORMATS */
            params[0] = (GLint)BS_GL_ATC_RGB_AMD;
            params[1] = (GLint)BS_GL_ATC_RGBA_INTERPOLATED_ALPHA_AMD;
            params[2] = (GLint)GL_COMPRESSED_RGB_S3TC_DXT1_EXT;
            params[3] = (GLint)GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
            return;
        case 0x84FE: /* GL_TEXTURE_MAX_ANISOTROPY_EXT */
        case 0x84FF: /* GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT */
            *params = 1; return;
        case 0x8CA6: /* GL_FRAMEBUFFER_BINDING */
            *params = (GLint)g_cur_fbo; return;
        default:
            glGetIntegerv(pname, params);
            return;
    }
}

void bs_glGetFloatv(GLenum pname, GLfloat *params) {
    if (!params) return;
    if (pname == 0x84FE || pname == 0x84FF) { *params = 4.0f; return; }
    glGetFloatv(pname, params);
}

static int is_glsl_ident(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

/* Sanitize Unity 3.5.7 GLSL ES 1.00 quirks for vitaGL/SceShaccCg:
 *  - Strip #extension directives unsupported by SceShaccCg
 *  - Rename standalone Cg-reserved keywords used as GLSL variable names
 *    (Unity's fixed-function shader generator emits `lowp vec4 texture = ...;`) */
static char *sanitize_glsl_es100(const char *src, size_t len) {
    char *tmp = (char *)malloc(len + 1u);
    if (!tmp) return NULL;
    memcpy(tmp, src, len);
    tmp[len] = '\0';

    /* 1. Strip #extension lines */
    char *p = tmp;
    while ((p = strstr(p, "#extension")) != NULL) {
        char *eol = strchr(p, '\n');
        size_t span = eol ? (size_t)(eol - p) : strlen(p);
        memset(p, ' ', span);
        p += span;
    }

    /* 2. Rename Cg-reserved keywords when used as standalone identifiers */
    static const struct { const char *kw; size_t kw_len; const char *rep; size_t rep_len; } kKw[] = {
        { "texture", 7, "bs_texv", 7 },
        { "sample",  6, "bs_smp",  6 },
        { "output",  6, "bs_out",  6 },
        { "input",   5, "bs_in",   5 },
    };
    for (size_t i = 0; i < len; i++) {
        if (i > 0 && (is_glsl_ident(tmp[i - 1]) || tmp[i - 1] == '.')) continue;
        for (size_t k = 0; k < sizeof(kKw) / sizeof(kKw[0]); k++) {
            size_t kl = kKw[k].kw_len;
            if (i + kl <= len && memcmp(tmp + i, kKw[k].kw, kl) == 0 &&
                (i + kl == len || !is_glsl_ident(tmp[i + kl]))) {
                memcpy(tmp + i, kKw[k].rep, kl);
                i += kl - 1u;
                break;
            }
        }
    }
    return tmp;
}

/* Store sanitized GLSL sources per shader ID so bs_glLinkProgram can strip
 * dead VS-only varyings (unmatched varyings + scalar lowp varyings crash
 * SceShaccCg with "fatal internal error on line -1" and poison subsequent compiles). */
#define MAX_TRACKED_SHADERS 2048
static char  *g_shader_src[MAX_TRACKED_SHADERS];
static GLenum g_shader_type[MAX_TRACKED_SHADERS];

static void strip_unmatched_vs_varyings(GLuint vs, GLuint fs) {
    if (!vs || !fs || vs >= MAX_TRACKED_SHADERS || fs >= MAX_TRACKED_SHADERS) return;
    const char *vsrc = g_shader_src[vs];
    const char *fsrc = g_shader_src[fs];
    if (!vsrc || !fsrc) return;

    size_t vlen = strlen(vsrc);
    char *patched = (char *)malloc(vlen + 1u);
    if (!patched) return;
    memcpy(patched, vsrc, vlen + 1u);

    int changed = 0;
    char *p = patched;
    while (*p) {
        char *line = p;
        char *eol = strchr(p, '\n');
        size_t llen = eol ? (size_t)(eol - line) : strlen(line);
        char *next = eol ? (eol + 1) : (line + llen);

        /* Skip leading whitespace */
        char *s = line;
        while (s < line + llen && (*s == ' ' || *s == '\t')) s++;
        if ((size_t)(line + llen - s) > 8u && memcmp(s, "varying", 7) == 0 &&
            (s[7] == ' ' || s[7] == '\t')) {
            /* Find identifier name right before ';' */
            char *semi = (char *)memchr(s, ';', (size_t)(line + llen - s));
            if (semi && semi > s + 8) {
                char *end = semi;
                while (end > s && (end[-1] == ' ' || end[-1] == '\t')) end--;
                char *beg = end;
                while (beg > s && is_glsl_ident(beg[-1])) beg--;
                size_t nlen = (size_t)(end - beg);
                if (nlen > 0 && nlen < 64) {
                    char vname[64];
                    memcpy(vname, beg, nlen);
                    vname[nlen] = '\0';
                    /* Check if vname appears as an identifier in FS */
                    int in_fs = 0;
                    const char *q = fsrc;
                    while ((q = strstr(q, vname)) != NULL) {
                        int ok_l = (q == fsrc) || !is_glsl_ident(q[-1]);
                        int ok_r = !is_glsl_ident(q[nlen]);
                        if (ok_l && ok_r) { in_fs = 1; break; }
                        q += nlen;
                    }
                    if (!in_fs) {
                        /* Demote dead VS-only varying to a plain global variable */
                        memset(s, ' ', 7);
                        changed = 1;
                    }
                }
            }
        }
        p = next;
    }

    if (changed) {
        const GLchar *ptrs[1] = { patched };
        glShaderSource(vs, 1, ptrs, NULL);
        glCompileShader(vs);
        free(g_shader_src[vs]);
        g_shader_src[vs] = patched;
    } else {
        free(patched);
    }
}

void bs_glShaderSource(GLuint shader, GLsizei count, const GLchar *const *string, const GLint *length) {
    if (!string || count <= 0) return;
    size_t total = 0;
    for (GLsizei i = 0; i < count; i++) {
        if (!string[i]) continue;
        total += (length && length[i] >= 0) ? (size_t)length[i] : strlen(string[i]);
    }
    char *joined = (char *)malloc(total + 1u);
    if (!joined) { glShaderSource(shader, count, string, length); return; }
    size_t off = 0;
    for (GLsizei i = 0; i < count; i++) {
        if (!string[i]) continue;
        size_t l = (length && length[i] >= 0) ? (size_t)length[i] : strlen(string[i]);
        memcpy(joined + off, string[i], l);
        off += l;
    }
    joined[off] = '\0';

    char *clean = sanitize_glsl_es100(joined, off);
    free(joined);
    if (clean) {
        if (shader > 0 && shader < MAX_TRACKED_SHADERS) {
            free(g_shader_src[shader]);
            g_shader_src[shader] = strdup(clean);
            GLint st = 0;
            glGetShaderiv(shader, GL_SHADER_TYPE, &st);
            g_shader_type[shader] = (GLenum)st;
        }
        const GLchar *ptrs[1] = { clean };
        glShaderSource(shader, 1, ptrs, NULL);
        free(clean);
    } else {
        glShaderSource(shader, count, string, length);
    }
}

void bs_glCompileShader(GLuint shader) {
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (ok) {
        g_shaders_compiled++;
    } else {
        g_shaders_failed++;
        char log[512] = {0};
        GLsizei len = 0;
        glGetShaderInfoLog(shader, (GLsizei)sizeof(log) - 1, &len, log);
        if (g_shaders_failed <= 15u) {
            LOGW("[SHADER] Compile FAILED #%u (id=%u): %s", (unsigned)g_shaders_failed, (unsigned)shader, log);
        }
    }
}

/* Deferred glBindAttribLocation table (Unity 3.5.7 binds attribs BEFORE glAttachShader) */
#define MAX_TRACKED_PROGS 1024
#define MAX_ATTR_BINDS    16
typedef struct {
    int    count;
    GLuint vs;
    GLuint fs;
    struct {
        GLuint idx;
        char   name[64];
    } binds[MAX_ATTR_BINDS];
} ProgAttrBinds;
static ProgAttrBinds g_prog_attrs[MAX_TRACKED_PROGS];

GLuint bs_glCreateProgram(void) {
    GLuint p = glCreateProgram();
    if (p) g_live_programs++;
    if (p > 0 && p < MAX_TRACKED_PROGS) {
        g_prog_attrs[p].count = 0;
        g_prog_attrs[p].vs = 0;
        g_prog_attrs[p].fs = 0;
    }
    return p;
}

void bs_glAttachShader(GLuint program, GLuint shader) {
    if (program > 0 && program < MAX_TRACKED_PROGS && shader > 0 && shader < MAX_TRACKED_SHADERS) {
        GLenum st = g_shader_type[shader];
        if (st == 0) {
            GLint q = 0;
            glGetShaderiv(shader, GL_SHADER_TYPE, &q);
            st = (GLenum)q;
            g_shader_type[shader] = st;
        }
        if (st == GL_VERTEX_SHADER) g_prog_attrs[program].vs = shader;
        else if (st == GL_FRAGMENT_SHADER) g_prog_attrs[program].fs = shader;
    }
    glAttachShader(program, shader);
}

void bs_glDeleteProgram(GLuint program) {
    if (program && g_live_programs > 0) g_live_programs--;
    if (program > 0 && program < MAX_TRACKED_PROGS) {
        g_prog_attrs[program].count = 0;
        g_prog_attrs[program].vs = 0;
        g_prog_attrs[program].fs = 0;
    }
    if (g_sf_prog_valid && g_sf_prog == program) g_sf_prog_valid = 0;
    glDeleteProgram(program);
}

void bs_glDeleteShader(GLuint shader) {
    if (shader > 0 && shader < MAX_TRACKED_SHADERS) {
        free(g_shader_src[shader]);
        g_shader_src[shader] = NULL;
        g_shader_type[shader] = 0;
    }
    glDeleteShader(shader);
}

void bs_glDeleteTextures(GLsizei n, const GLuint *textures) {
    if (textures && n > 0) {
        for (GLsizei i = 0; i < n; i++) {
            GLuint t = textures[i];
            if (!t) continue;
            for (int u = 0; u < SF_MAX_TEX_UNITS; u++) {
                if (g_sf_tex2d_valid[u] && g_sf_tex2d[u] == t) g_sf_tex2d_valid[u] = 0;
                if (g_sf_texcube_valid[u] && g_sf_texcube[u] == t) g_sf_texcube_valid[u] = 0;
            }
        }
    }
    glDeleteTextures(n, textures);
}

/* --------------------------------------------------------------------------
 * Static-Batch High-Index EBO & CPU-Index Rebaser:
 * Unity Static Batching packs up to 64K vertices into shared VBO/EBOs and
 * draws sub-meshes with indices like [18000..42000]. Without rebasing down
 * to [0..imax-imin], vitaGL/GXM streams the full [0..imax] VBO prefix on
 * every draw, overflowing the vertex upload ring and dropping/stretching
 * terrain and canyon geometry.
 * -------------------------------------------------------------------------- */
#define MAX_TRACKED_ATTRIBS 16
#define EBO_GEN_SLOTS       512
#define REBASE_CACHE_SLOTS  512
#define REBASE_EBO_BUDGET_B (2u * 1024u * 1024u)

static GLuint    g_bound_vbo = 0;
static GLuint    g_bound_ebo = 0;
static uint32_t  g_attrib_en_mask = 0;
static uint32_t  g_attrib_zero_vbo_mask = 0;
static uint32_t  g_attrib_rebased_dirty = 0;
static GLuint    g_attrib_vbo[MAX_TRACKED_ATTRIBS];
static GLint     g_attrib_size[MAX_TRACKED_ATTRIBS];
static GLenum    g_attrib_type[MAX_TRACKED_ATTRIBS];
static GLboolean g_attrib_norm[MAX_TRACKED_ATTRIBS];
static GLsizei   g_attrib_stride[MAX_TRACKED_ATTRIBS];
static GLsizei   g_attrib_eff_stride[MAX_TRACKED_ATTRIBS];
static uintptr_t g_attrib_off[MAX_TRACKED_ATTRIBS];
static uintptr_t g_attrib_rebased_off[MAX_TRACKED_ATTRIBS];

typedef struct {
    GLuint   ebo;
    uint32_t gen;
    uint8_t  is_streaming;
    uint8_t  seen_high;
    uint8_t  is_dynamic;
} EboGenRec;

typedef struct {
    uint8_t   valid;
    GLuint    ebo;
    uint32_t  gen;
    uintptr_t offset;
    GLsizei   count;
    uint16_t  imin;
    uint16_t  imax;
    GLuint    rebased_ebo;
    uint32_t  bytes;
    uint32_t  last_use;
} EboRebaseRec;

static EboGenRec    g_ebo_gen[EBO_GEN_SLOTS];
static EboRebaseRec g_rebase_cache[REBASE_CACHE_SLOTS];
static uint32_t     g_rebase_lru_tick  = 0;
static uint16_t    *g_rebase_idx_buf   = NULL;
static GLsizei      g_rebase_idx_cap   = 0;

static GLsizei gl_type_bpe(GLenum type) {
    switch (type) {
        case GL_BYTE:
        case GL_UNSIGNED_BYTE:  return 1;
        case GL_SHORT:
        case GL_UNSIGNED_SHORT: return 2;
        default:                return 4;
    }
}

static EboGenRec *ebo_gen_find_or_add(GLuint ebo) {
    if (!ebo) return NULL;
    uint32_t h = (ebo * 2654435761u) & (EBO_GEN_SLOTS - 1u);
    int free_idx = -1;
    for (int p = 0; p < 32; p++) {
        uint32_t idx = (h + (uint32_t)p) & (EBO_GEN_SLOTS - 1u);
        if (g_ebo_gen[idx].ebo == ebo) return &g_ebo_gen[idx];
        if (g_ebo_gen[idx].ebo == 0 && free_idx < 0) free_idx = (int)idx;
    }
    uint32_t slot = (free_idx >= 0) ? (uint32_t)free_idx : h;
    memset(&g_ebo_gen[slot], 0, sizeof(g_ebo_gen[slot]));
    g_ebo_gen[slot].ebo = ebo;
    g_ebo_gen[slot].gen = 1u;
    return &g_ebo_gen[slot];
}

static void ebo_invalidate(GLuint ebo, int deleted, GLenum usage) {
    if (!ebo) return;
    EboGenRec *g = ebo_gen_find_or_add(ebo);
    if (g) {
        if (deleted) {
            g->ebo = 0;
            g->gen = 0;
            g->is_streaming = 0;
            g->seen_high = 0;
            g->is_dynamic = 0;
        } else {
            g->gen++;
            if (g->gen == 0) g->gen = 1;
            if (usage == GL_DYNAMIC_DRAW || usage == GL_STREAM_DRAW || g->gen >= 4u) {
                g->is_streaming = 1;
            }
        }
    }
    for (int i = 0; i < REBASE_CACHE_SLOTS; i++) {
        if (g_rebase_cache[i].valid && g_rebase_cache[i].ebo == ebo) {
            if (g_rebase_cache[i].rebased_ebo) {
                glDeleteBuffers(1, &g_rebase_cache[i].rebased_ebo);
                if (g_rebase_ebo_bytes >= g_rebase_cache[i].bytes) g_rebase_ebo_bytes -= g_rebase_cache[i].bytes;
                else g_rebase_ebo_bytes = 0;
            }
            g_rebase_cache[i].valid = 0;
            g_rebase_cache[i].rebased_ebo = 0;
            g_rebase_cache[i].bytes = 0;
        }
    }
}

static void flush_rebased_attribs(void) {
    uint32_t m = g_attrib_rebased_dirty;
    if (!m) return;
    g_attrib_rebased_dirty = 0;
    GLuint cur_ab = g_bound_vbo;
    for (int a = 0; a < MAX_TRACKED_ATTRIBS && m; a++, m >>= 1) {
        if ((m & 1u) && g_attrib_size[a] > 0) {
            if (g_attrib_vbo[a] != cur_ab) {
                cur_ab = g_attrib_vbo[a];
                glBindBuffer(GL_ARRAY_BUFFER, cur_ab);
            }
            glVertexAttribPointer((GLuint)a, g_attrib_size[a], g_attrib_type[a],
                                  g_attrib_norm[a], g_attrib_stride[a],
                                  (const void *)g_attrib_off[a]);
        }
    }
    if (cur_ab != g_bound_vbo) {
        glBindBuffer(GL_ARRAY_BUFFER, g_bound_vbo);
    }
}

void bs_glBindBuffer(GLenum target, GLuint buffer) {
    g_sf_total++;
    if (target == GL_ARRAY_BUFFER) {
        if (g_bound_vbo_valid && g_bound_vbo == buffer) { g_sf_skipped++; return; }
        g_bound_vbo_valid = 1;
        g_bound_vbo = buffer;
    } else if (target == GL_ELEMENT_ARRAY_BUFFER) {
        if (g_bound_ebo_valid && g_bound_ebo == buffer) { g_sf_skipped++; return; }
        g_bound_ebo_valid = 1;
        g_bound_ebo = buffer;
    }
    glBindBuffer(target, buffer);
}

void bs_glDeleteBuffers(GLsizei n, const GLuint *buffers) {
    if (buffers) {
        for (GLsizei i = 0; i < n; i++) {
            GLuint b = buffers[i];
            ebo_invalidate(b, 1, 0);
            if (b == g_bound_vbo) { g_bound_vbo = 0; g_bound_vbo_valid = 0; }
            if (b == g_bound_ebo) { g_bound_ebo = 0; g_bound_ebo_valid = 0; }
            for (int a = 0; a < MAX_TRACKED_ATTRIBS; a++) {
                if (g_attrib_vbo[a] == b) {
                    g_attrib_vbo[a] = 0;
                    g_attrib_zero_vbo_mask |= (1u << a);
                    g_attrib_rebased_dirty &= ~(1u << a);
                }
            }
        }
    }
    glDeleteBuffers(n, buffers);
}

void bs_glBufferData(GLenum target, GLsizeiptr size, const void *data, GLenum usage) {
    if (target == GL_ELEMENT_ARRAY_BUFFER && g_bound_ebo) {
        ebo_invalidate(g_bound_ebo, 0, usage);
    }
    glBufferData(target, size, data, usage);
}

void bs_glBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const void *data) {
    if (target == GL_ELEMENT_ARRAY_BUFFER && g_bound_ebo) {
        ebo_invalidate(g_bound_ebo, 0, 0);
    }
    glBufferSubData(target, offset, size, data);
}

void bs_glEnableVertexAttribArray(GLuint index) {
    g_sf_total++;
    if (index < MAX_TRACKED_ATTRIBS) {
        uint32_t bit = (1u << index);
        if ((g_attrib_en_valid_mask & bit) && (g_attrib_en_mask & bit)) { g_sf_skipped++; return; }
        g_attrib_en_valid_mask |= bit;
        g_attrib_en_mask |= bit;
    }
    glEnableVertexAttribArray(index);
}

void bs_glDisableVertexAttribArray(GLuint index) {
    g_sf_total++;
    if (index < MAX_TRACKED_ATTRIBS) {
        uint32_t bit = (1u << index);
        if ((g_attrib_en_valid_mask & bit) && !(g_attrib_en_mask & bit)) { g_sf_skipped++; return; }
        g_attrib_en_valid_mask |= bit;
        g_attrib_en_mask &= ~bit;
    }
    glDisableVertexAttribArray(index);
}

void bs_glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride, const void *pointer) {
    if (index < MAX_TRACKED_ATTRIBS) {
        g_attrib_vbo[index] = g_bound_vbo;
        if (g_bound_vbo == 0) g_attrib_zero_vbo_mask |= (1u << index);
        else                  g_attrib_zero_vbo_mask &= ~(1u << index);
        g_attrib_rebased_dirty &= ~(1u << index);
        g_attrib_size[index] = size;
        g_attrib_type[index] = type;
        g_attrib_norm[index] = normalized;
        g_attrib_stride[index] = stride;
        g_attrib_eff_stride[index] = stride ? stride : (size * gl_type_bpe(type));
        g_attrib_off[index] = (uintptr_t)pointer;
    }
    glVertexAttribPointer(index, size, type, normalized, stride, pointer);
}

void bs_glTexSubImage2D(GLenum target, GLint level, GLint xoff, GLint yoff, GLsizei w, GLsizei h, GLenum fmt, GLenum type, const void *pixels) {
    if (level > 0 && target >= GL_TEXTURE_CUBE_MAP_POSITIVE_X && target <= GL_TEXTURE_CUBE_MAP_NEGATIVE_Z) return;
    glTexSubImage2D(target, level, xoff, yoff, w, h, fmt, type, pixels);
}

void bs_glCopyTexSubImage2D(GLenum target, GLint level, GLint xoff, GLint yoff, GLint x, GLint y, GLsizei w, GLsizei h) {
    if (level > 0 && target >= GL_TEXTURE_CUBE_MAP_POSITIVE_X && target <= GL_TEXTURE_CUBE_MAP_NEGATIVE_Z) return;
    glCopyTexSubImage2D(target, level, xoff, yoff, x, y, w, h);
}

void bs_glBindAttribLocation(GLuint program, GLuint index, const GLchar *name) {
    if (!program || !name) return;
    if (program < MAX_TRACKED_PROGS) {
        ProgAttrBinds *pa = &g_prog_attrs[program];
        for (int i = 0; i < pa->count; i++) {
            if (strcmp(pa->binds[i].name, name) == 0) {
                pa->binds[i].idx = index;
                return;
            }
        }
        if (pa->count < MAX_ATTR_BINDS) {
            pa->binds[pa->count].idx = index;
            snprintf(pa->binds[pa->count].name, sizeof(pa->binds[0].name), "%s", name);
            pa->count++;
        }
    }
}

void bs_glLinkProgram(GLuint program) {
    if (program > 0 && program < MAX_TRACKED_PROGS) {
        ProgAttrBinds *pa = &g_prog_attrs[program];
        if (pa->vs && pa->fs) {
            strip_unmatched_vs_varyings(pa->vs, pa->fs);
        }
        for (int i = 0; i < pa->count; i++) {
            glBindAttribLocation(program, pa->binds[i].idx, pa->binds[i].name);
        }
    }
    glLinkProgram(program);
    if (g_sf_prog_valid && g_sf_prog == program) g_sf_prog_valid = 0;
    GLint ok = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (ok) {
        g_programs_linked++;
    } else {
        g_programs_failed++;
        char log[512] = {0};
        GLsizei len = 0;
        glGetProgramInfoLog(program, (GLsizei)sizeof(log) - 1, &len, log);
        if (g_programs_failed <= 15u) {
            LOGW("[SHADER] Link FAILED #%u (prog=%u): %s", (unsigned)g_programs_failed, (unsigned)program, log);
        }
    }
}

void bs_glTexParameteri(GLenum target, GLenum pname, GLint param) {
    if (pname == 0x84FE /* GL_TEXTURE_MAX_ANISOTROPY_EXT */) return;
    if (pname == GL_TEXTURE_MIN_FILTER) {
        if (param == GL_LINEAR_MIPMAP_LINEAR || param == GL_LINEAR_MIPMAP_NEAREST) param = GL_LINEAR;
        else if (param == GL_NEAREST_MIPMAP_NEAREST || param == GL_NEAREST_MIPMAP_LINEAR) param = GL_NEAREST;
    }
    glTexParameteri(target, pname, param);
}

BS_SFP void bs_glTexParameterf(GLenum target, GLenum pname, GLfloat param) {
    if (pname == 0x84FE /* GL_TEXTURE_MAX_ANISOTROPY_EXT */) return;
    if (pname == GL_TEXTURE_MIN_FILTER) {
        GLint ip = (GLint)param;
        if (ip == GL_LINEAR_MIPMAP_LINEAR || ip == GL_LINEAR_MIPMAP_NEAREST) param = (GLfloat)GL_LINEAR;
        else if (ip == GL_NEAREST_MIPMAP_NEAREST || ip == GL_NEAREST_MIPMAP_LINEAR) param = (GLfloat)GL_NEAREST;
    }
    glTexParameterf(target, pname, param);
}
BS_SFP void bs_glClearColor(GLclampf r, GLclampf g, GLclampf b, GLclampf a) { glClearColor(r, g, b, a); }
BS_SFP void bs_glClearDepthf(GLclampf d) { glClearDepthf(d); }
BS_SFP void bs_glDepthRangef(GLclampf n, GLclampf f) { glDepthRangef(n, f); }
BS_SFP void bs_glBlendColor(GLclampf r, GLclampf g, GLclampf b, GLclampf a) { (void)r;(void)g;(void)b;(void)a; }
BS_SFP void bs_glLineWidth(GLfloat w) { glLineWidth(w); }
BS_SFP void bs_glPolygonOffset(GLfloat factor, GLfloat units) { glPolygonOffset(factor, units); }
BS_SFP void bs_glSampleCoverage(GLclampf value, GLboolean invert) { (void)value;(void)invert; }
BS_SFP void bs_glUniform1f(GLint loc, GLfloat v0) { glUniform1f(loc, v0); }
BS_SFP void bs_glUniform2f(GLint loc, GLfloat v0, GLfloat v1) { glUniform2f(loc, v0, v1); }
BS_SFP void bs_glUniform3f(GLint loc, GLfloat v0, GLfloat v1, GLfloat v2) { glUniform3f(loc, v0, v1, v2); }
BS_SFP void bs_glUniform4f(GLint loc, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3) { glUniform4f(loc, v0, v1, v2, v3); }
BS_SFP void bs_glVertexAttrib1f(GLuint idx, GLfloat v0) { glVertexAttrib1f(idx, v0); }
BS_SFP void bs_glVertexAttrib2f(GLuint idx, GLfloat v0, GLfloat v1) { glVertexAttrib2f(idx, v0, v1); }
BS_SFP void bs_glVertexAttrib3f(GLuint idx, GLfloat v0, GLfloat v1, GLfloat v2) { glVertexAttrib3f(idx, v0, v1, v2); }
BS_SFP void bs_glVertexAttrib4f(GLuint idx, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3) { glVertexAttrib4f(idx, v0, v1, v2, v3); }
BS_SFP void bs_glAlphaFunc(GLenum func, GLclampf ref) { glAlphaFunc(func, ref); }
BS_SFP void bs_glColor4f(GLfloat r, GLfloat g, GLfloat b, GLfloat a) { glColor4f(r, g, b, a); }
BS_SFP void bs_glFogf(GLenum pname, GLfloat param) { glFogf(pname, param); }
BS_SFP void bs_glMaterialf(GLenum face, GLenum pname, GLfloat param) { (void)face;(void)pname;(void)param; }
BS_SFP void bs_glTexEnvf(GLenum target, GLenum pname, GLfloat param) { glTexEnvf(target, pname, param); }

void bs_glCompressedTexImage2D(GLenum target, GLint level, GLenum internalformat,
                               GLsizei width, GLsizei height, GLint border,
                               GLsizei imageSize, const void *data) {
    /* vitaGL allocates only level 0 for compressed textures and does not support
     * cubemap/compressed mipmap reallocations cleanly (causes sceClibMspace corruption
     * on scene transitions). Upload full-res level 0 only & clamp MIN_FILTER to GL_LINEAR. */
    if (level > 0) return;
    if (internalformat == BS_GL_ATC_RGB_AMD ||
        internalformat == BS_GL_ATC_RGBA_INTERPOLATED_ALPHA_AMD ||
        internalformat == BS_GL_ATC_RGBA_EXPLICIT_ALPHA_AMD) {
        if (!data || width <= 0 || height <= 0) return;

        /* Hardware DXT1/DXT5 transcode when 4x4-aligned (fast, 4x-8x less VRAM) */
        int aligned4 = (width >= 4 && height >= 4 && (width & 3) == 0 && (height & 3) == 0);
        if (aligned4 && internalformat == BS_GL_ATC_RGB_AMD) {
            size_t out_sz = (size_t)((width + 3) >> 2) * (size_t)((height + 3) >> 2) * 8u;
            uint8_t *tmp = (uint8_t *)malloc(out_sz);
            if (tmp) {
                atc_rgb4_to_dxt1((const uint8_t *)data, tmp, width, height);
                glCompressedTexImage2D(target, level, GL_COMPRESSED_RGB_S3TC_DXT1_EXT,
                                       width, height, border, (GLsizei)out_sz, tmp);
                free(tmp);
                g_atc_dxt1_count++;
                g_tex_upload_kb += (uint32_t)((out_sz + 1023u) >> 10);
                return;
            }
        } else if (aligned4 && internalformat == BS_GL_ATC_RGBA_INTERPOLATED_ALPHA_AMD) {
            size_t out_sz = (size_t)((width + 3) >> 2) * (size_t)((height + 3) >> 2) * 16u;
            uint8_t *tmp = (uint8_t *)malloc(out_sz);
            if (tmp) {
                atc_rgba_interp_to_dxt5((const uint8_t *)data, tmp, width, height);
                glCompressedTexImage2D(target, level, GL_COMPRESSED_RGBA_S3TC_DXT5_EXT,
                                       width, height, border, (GLsizei)out_sz, tmp);
                free(tmp);
                g_atc_dxt5_count++;
                g_tex_upload_kb += (uint32_t)((out_sz + 1023u) >> 10);
                return;
            }
        }

        /* Fallback: decode level-0 sub-4x4 or explicit-alpha ATC to RGBA8888 */
        if (level > 0) return;
        uint8_t *rgba = (uint8_t *)malloc((size_t)width * (size_t)height * 4u);
        if (rgba) {
            atc_decode_rgba8888((const uint8_t *)data, rgba, width, height, (uint32_t)internalformat);
            glTexImage2D(target, level, GL_RGBA, width, height, border, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
            free(rgba);
            g_atc_rgba_count++;
            g_tex_upload_kb += (uint32_t)(((size_t)width * (size_t)height * 4u + 1023u) >> 10);
        }
        return;
    }
    if (level > 0 && (width < 4 || height < 4)) return;
    glCompressedTexImage2D(target, level, internalformat, width, height, border, imageSize, data);
}

void bs_glTexImage2D(GLenum target, GLint level, GLint internalformat,
                     GLsizei width, GLsizei height, GLint border,
                     GLenum format, GLenum type, const void *pixels) {
    /* vitaGL cubemap storage only supports level 0; uploading mip levels > 0
     * overwrites past the allocated face slab and corrupts sceClibMspace. */
    if (level > 0 && target >= GL_TEXTURE_CUBE_MAP_POSITIVE_X && target <= GL_TEXTURE_CUBE_MAP_NEGATIVE_Z) {
        return;
    }
    if (level > 0) return;
    /* KB-GPU-001: NEON 2x2 downscale for large non-FBO uncompressed RGBA8888 textures (>= 1100px) */
    if (pixels != NULL && target == GL_TEXTURE_2D && level == 0 &&
        format == GL_RGBA && type == GL_UNSIGNED_BYTE &&
        (width >= 1100 || height >= 1100) && (width % 2 == 0) && (height % 2 == 0)) {
        int dw = width >> 1, dh = height >> 1;
        uint8_t *down = (uint8_t *)malloc((size_t)dw * (size_t)dh * 4u);
        if (down) {
            neon_downscale_2x2_rgba8888((const uint8_t *)pixels, width, height, down);
            glTexImage2D(target, level, GL_RGBA, dw, dh, border, GL_RGBA, GL_UNSIGNED_BYTE, down);
            free(down);
            return;
        }
    }
    glTexImage2D(target, level, internalformat, width, height, border, format, type, pixels);
}

static void draw_elements_rebased_exec(GLenum mode, GLsizei count, uint16_t imin,
                                       GLuint rebased_ebo, const uint16_t *cpu_idx) {
    GLuint cur_ab = g_bound_vbo;
    uint32_t m = g_attrib_en_mask;
    for (int a = 0; a < MAX_TRACKED_ATTRIBS && m; a++, m >>= 1) {
        if (m & 1u) {
            uintptr_t new_off = g_attrib_off[a] + (uintptr_t)imin * (uintptr_t)g_attrib_eff_stride[a];
            if ((g_attrib_rebased_dirty & (1u << a)) && g_attrib_rebased_off[a] == new_off) continue;
            if (g_attrib_vbo[a] != cur_ab) {
                cur_ab = g_attrib_vbo[a];
                glBindBuffer(GL_ARRAY_BUFFER, cur_ab);
            }
            glVertexAttribPointer((GLuint)a, g_attrib_size[a], g_attrib_type[a],
                                  g_attrib_norm[a], g_attrib_stride[a], (const void *)new_off);
            g_attrib_rebased_off[a] = new_off;
        }
    }
    g_attrib_rebased_dirty |= g_attrib_en_mask;
    if (cur_ab != g_bound_vbo) {
        glBindBuffer(GL_ARRAY_BUFFER, g_bound_vbo);
    }
    if (rebased_ebo) {
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, rebased_ebo);
        glDrawElements(mode, count, GL_UNSIGNED_SHORT, (const void *)0);
    } else {
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
        glDrawElements(mode, count, GL_UNSIGNED_SHORT, cpu_idx);
    }
    g_rebased_draws++;
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_bound_ebo);
}

void bs_glDrawElements(GLenum mode, GLsizei count, GLenum type, const void *indices) {
    g_draws_this_frame++;
    if (mode == GL_TRIANGLES && count >= 3) g_tris_this_frame += (uint32_t)(count / 3);
    else if ((mode == GL_TRIANGLE_STRIP || mode == GL_TRIANGLE_FAN) && count >= 3) g_tris_this_frame += (uint32_t)(count - 2);

    /* Path A: Static-batched VBO with client-side CPU index buffer (EBO == 0, VBO != 0).
     * Unity 3.5.7 dynamically stitches frustum-culled static-batch index runs into a CPU scratch
     * buffer while referencing high indices (up to 65K) in a 64K-vertex static VBO. */
    if (g_bound_ebo == 0 && indices != NULL && type == GL_UNSIGNED_SHORT &&
        count > 0 && count <= 65536 && (g_attrib_en_mask & 1u) != 0 &&
        (g_attrib_en_mask & g_attrib_zero_vbo_mask) == 0) {
        const uint16_t *idxp = (const uint16_t *)indices;
        uint16_t imin = 0xFFFFu;
        for (GLsizei i = 0; i < count; i++) {
            uint16_t v = idxp[i];
            if (v < imin) imin = v;
        }
        if (imin >= 64) {
            if (count > g_rebase_idx_cap) {
                uint16_t *nb = (uint16_t *)realloc(g_rebase_idx_buf, (size_t)count * sizeof(uint16_t));
                if (nb) { g_rebase_idx_buf = nb; g_rebase_idx_cap = count; }
            }
            if (g_rebase_idx_buf && count <= g_rebase_idx_cap) {
                for (GLsizei i = 0; i < count; i++) g_rebase_idx_buf[i] = (uint16_t)(idxp[i] - imin);
                draw_elements_rebased_exec(mode, count, imin, 0, g_rebase_idx_buf);
                return;
            }
        }
    }

    if (g_bound_ebo != 0 && type == GL_UNSIGNED_SHORT &&
        count > 0 && count <= 65536 && (g_attrib_en_mask & 1u) != 0 &&
        (g_attrib_en_mask & g_attrib_zero_vbo_mask) == 0) {
        EboGenRec *grec = ebo_gen_find_or_add(g_bound_ebo);
        if (!(grec && grec->is_dynamic)) {
            uintptr_t off = (uintptr_t)indices;
            uint32_t gen = grec ? grec->gen : 1u;
            uint32_t tick = ++g_rebase_lru_tick;

            uint32_t h = (g_bound_ebo * 2654435761u ^ (uint32_t)(off * 40503u) ^ ((uint32_t)count * 2246822519u))
                         & (REBASE_CACHE_SLOTS - 1u);
            int lru_slot = (int)h;
            uint32_t lru_min = 0xFFFFFFFFu;
            for (int p = 0; p < 16; p++) {
                int s = (int)((h + (uint32_t)p) & (REBASE_CACHE_SLOTS - 1u));
                EboRebaseRec *e = &g_rebase_cache[s];
                if (e->valid && e->ebo == g_bound_ebo && e->gen == gen &&
                    e->offset == off && e->count == count) {
                    e->last_use = tick;
                    if (e->imin < 64) {
                        flush_rebased_attribs();
                        glDrawElements(mode, count, type, indices);
                        return;
                    }
                    if (e->rebased_ebo != 0) {
                        draw_elements_rebased_exec(mode, count, e->imin, e->rebased_ebo, NULL);
                        return;
                    }
                    break;
                }
                if (!e->valid) { lru_slot = s; lru_min = 0; }
                else if (e->last_use < lru_min) { lru_min = e->last_use; lru_slot = s; }
            }

            const uint16_t *idxp = (const uint16_t *)glMapBufferRange(
                GL_ELEMENT_ARRAY_BUFFER, (GLintptr)off,
                (GLsizeiptr)count * (GLsizeiptr)sizeof(uint16_t), GL_MAP_READ_BIT);
            if (idxp) {
                uint16_t imin = 0xFFFFu, imax = 0u;
                for (GLsizei i = 0; i < count; i++) {
                    uint16_t v = idxp[i];
                    if (v < imin) imin = v;
                    if (v > imax) imax = v;
                }
                if (grec && grec->is_streaming) {
                    if (imin < 64) {
                        if (!grec->seen_high) grec->is_dynamic = 1;
                        glUnmapBuffer(GL_ELEMENT_ARRAY_BUFFER);
                        goto plain_draw;
                    }
                    grec->seen_high = 1;
                    if (count > g_rebase_idx_cap) {
                        uint16_t *nb = (uint16_t *)realloc(g_rebase_idx_buf, (size_t)count * sizeof(uint16_t));
                        if (nb) { g_rebase_idx_buf = nb; g_rebase_idx_cap = count; }
                    }
                    if (g_rebase_idx_buf && count <= g_rebase_idx_cap) {
                        for (GLsizei i = 0; i < count; i++) g_rebase_idx_buf[i] = (uint16_t)(idxp[i] - imin);
                        glUnmapBuffer(GL_ELEMENT_ARRAY_BUFFER);
                        draw_elements_rebased_exec(mode, count, imin, 0, g_rebase_idx_buf);
                        return;
                    }
                    glUnmapBuffer(GL_ELEMENT_ARRAY_BUFFER);
                    goto plain_draw;
                }
                if (imin >= 64 && grec) { grec->seen_high = 1; grec->is_dynamic = 0; }
                EboRebaseRec *dst = &g_rebase_cache[lru_slot];
                if (dst->valid && dst->rebased_ebo) {
                    glDeleteBuffers(1, &dst->rebased_ebo);
                    if (g_rebase_ebo_bytes >= dst->bytes) g_rebase_ebo_bytes -= dst->bytes;
                    else g_rebase_ebo_bytes = 0;
                    dst->rebased_ebo = 0; dst->bytes = 0;
                }
                dst->valid = 1; dst->ebo = g_bound_ebo; dst->gen = gen;
                dst->offset = off; dst->count = count;
                dst->imin = imin; dst->imax = imax; dst->last_use = tick;
                if (imin >= 64) {
                    if (count > g_rebase_idx_cap) {
                        uint16_t *nb = (uint16_t *)realloc(g_rebase_idx_buf, (size_t)count * sizeof(uint16_t));
                        if (nb) { g_rebase_idx_buf = nb; g_rebase_idx_cap = count; }
                    }
                    if (g_rebase_idx_buf && count <= g_rebase_idx_cap) {
                        for (GLsizei i = 0; i < count; i++) g_rebase_idx_buf[i] = (uint16_t)(idxp[i] - imin);
                        glUnmapBuffer(GL_ELEMENT_ARRAY_BUFFER);
                        uint32_t bsz = (uint32_t)count * (uint32_t)sizeof(uint16_t);
                        GLuint rb = 0;
                        if (g_rebase_ebo_bytes + bsz <= REBASE_EBO_BUDGET_B) {
                            glGenBuffers(1, &rb);
                            if (rb) {
                                glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, rb);
                                glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)bsz, g_rebase_idx_buf, GL_STATIC_DRAW);
                                glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_bound_ebo);
                                dst->rebased_ebo = rb; dst->bytes = bsz;
                                g_rebase_ebo_bytes += bsz;
                            }
                        }
                        draw_elements_rebased_exec(mode, count, imin, rb, g_rebase_idx_buf);
                        return;
                    }
                }
                glUnmapBuffer(GL_ELEMENT_ARRAY_BUFFER);
            }
        }
    }

plain_draw:
    flush_rebased_attribs();
    glDrawElements(mode, count, type, indices);
}

void bs_glDrawArrays(GLenum mode, GLint first, GLsizei count) {
    g_draws_this_frame++;
    if (mode == GL_TRIANGLES && count >= 3) g_tris_this_frame += (uint32_t)(count / 3);
    else if ((mode == GL_TRIANGLE_STRIP || mode == GL_TRIANGLE_FAN) && count >= 3) g_tris_this_frame += (uint32_t)(count - 2);
    flush_rebased_attribs();
    /* Guard vitaGL's 0xC000 (49,152) internal index-buffer ceiling for non-indexed draws */
    if (mode == GL_TRIANGLES && count > 49152) {
        GLint pos = first;
        GLsizei rem = count;
        while (rem > 0) {
            GLsizei chunk = (rem > 49152) ? 49152 : rem;
            glDrawArrays(GL_TRIANGLES, pos, chunk);
            pos += chunk;
            rem -= chunk;
        }
        return;
    }
    glDrawArrays(mode, first, count);
}

/* Virtual FBO table: maps arbitrary guest FBO IDs (both pointer handles from
 * glGenFramebuffers and legacy small integer IDs such as 0x271) onto real
 * vitaGL FBOs so offscreen RenderTextures never corrupt screen 0 or dereference
 * non-pointer integers inside vitaGL. */
#define MAX_VIRT_FBOS 64
static struct {
    int    in_use;
    GLuint guest_id;
    GLuint real_fbo;
} g_vfbo[MAX_VIRT_FBOS];
static GLuint g_cur_real_fbo = 0;

static GLuint vfbo_lookup_or_create(GLuint guest_id, void *caller_lr) {
    if (guest_id == 0) return 0;
    for (int i = 0; i < MAX_VIRT_FBOS; i++) {
        if (g_vfbo[i].in_use && g_vfbo[i].guest_id == guest_id) {
            return g_vfbo[i].real_fbo;
        }
    }
    /* If already a genuine vitaGL pointer, pass through directly */
    if (guest_id >= 0x100000u) return guest_id;
    /* Otherwise lazily allocate a real vitaGL FBO for this guest ID */
    for (int i = 0; i < MAX_VIRT_FBOS; i++) {
        if (!g_vfbo[i].in_use) {
            GLuint real_fb = 0;
            glGenFramebuffers(1, &real_fb);
            if (!real_fb) return 0;
            g_vfbo[i].in_use   = 1;
            g_vfbo[i].guest_id = guest_id;
            g_vfbo[i].real_fbo = real_fb;
            LOGI("[FBO] Mapped guest FBO 0x%x -> real vitaGL FBO 0x%x (lr=%p)",
                 (unsigned)guest_id, (unsigned)real_fb, caller_lr);
            return real_fb;
        }
    }
    return 0;
}

void bs_glGenFramebuffers(GLsizei n, GLuint *ids) {
    glGenFramebuffers(n, ids);
    static int s_gen_logged = 0;
    if (ids && n > 0 && s_gen_logged < 8) {
        s_gen_logged++;
        LOGI("[FBO] glGenFramebuffers(n=%d) -> id[0]=0x%x", (int)n, (unsigned)ids[0]);
    }
}

void bs_glDeleteFramebuffers(GLsizei n, const GLuint *ids) {
    if (!ids || n <= 0) return;
    for (GLsizei k = 0; k < n; k++) {
        GLuint gid = ids[k];
        if (!gid) continue;
        int found = 0;
        for (int i = 0; i < MAX_VIRT_FBOS; i++) {
            if (g_vfbo[i].in_use && g_vfbo[i].guest_id == gid) {
                GLuint rfb = g_vfbo[i].real_fbo;
                g_vfbo[i].in_use = 0;
                if (g_cur_fbo == gid) { g_cur_fbo = 0; g_cur_real_fbo = 0; }
                glDeleteFramebuffers(1, &rfb);
                found = 1;
                break;
            }
        }
        if (!found && gid >= 0x100000u) {
            if (g_cur_fbo == gid) { g_cur_fbo = 0; g_cur_real_fbo = 0; }
            glDeleteFramebuffers(1, &gid);
        }
    }
}

void bs_glBindFramebuffer(GLenum target, GLuint fb) {
    g_sf_total++;
    if (g_cur_fbo_valid && fb == g_cur_fbo) { g_sf_skipped++; return; }
    if (fb != g_cur_fbo) g_fbo_sw_this_frame++;
    g_cur_fbo_valid = 1;
    g_cur_fbo = fb;
    g_cur_real_fbo = vfbo_lookup_or_create(fb, __builtin_return_address(0));
    glBindFramebuffer(target, g_cur_real_fbo);
}

void bs_glFramebufferTexture2D(GLenum target, GLenum attachment, GLenum textarget, GLuint tex, GLint level) {
    if (g_cur_real_fbo == 0) return;
    glFramebufferTexture2D(target, attachment, textarget, tex, level);
}

void bs_glRenderbufferStorage(GLenum target, GLenum internalformat, GLsizei width, GLsizei height) {
    if (internalformat == 0x81A5 || internalformat == 0x81A6 || internalformat == 0x88F0) {
        internalformat = GL_DEPTH_COMPONENT16;
    }
    glRenderbufferStorage(target, internalformat, width, height);
}

void bs_glFramebufferRenderbuffer(GLenum target, GLenum attachment, GLenum rbtarget, GLuint rb) {
    if (g_cur_real_fbo == 0) return;
    glFramebufferRenderbuffer(target, attachment, rbtarget, rb);
}

GLenum bs_glCheckFramebufferStatus(GLenum target) {
    GLenum st = glCheckFramebufferStatus(target);
    if (st != GL_FRAMEBUFFER_COMPLETE && g_cur_fbo != 0) {
        /* Guard depth-only shadow-map FBOs: attach a small shared color texture if missing */
        if (!g_dummy_color_tex) {
            glGenTextures(1, &g_dummy_color_tex);
            GLint prev_tex = 0;
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
            glBindTexture(GL_TEXTURE_2D, g_dummy_color_tex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
            glBindTexture(GL_TEXTURE_2D, (GLuint)prev_tex);
        }
        glFramebufferTexture2D(target, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_dummy_color_tex, 0);
        st = glCheckFramebufferStatus(target);
    }
    return st;
}

void bs_glPixelStorei(GLenum pname, GLint param) {
    /* vitaGL does not support all GL_UNPACK_ALIGNMENT values; safe pass-through */
    (void)pname; (void)param;
}

void bs_glGenerateMipmap(GLenum target) { (void)target; }
void *bs_glMapBufferOES(GLenum target, GLenum access) { (void)target;(void)access; return NULL; }
GLboolean bs_glUnmapBufferOES(GLenum target) { (void)target; return GL_FALSE; }
void bs_glGetFramebufferAttachmentParameterivOES(GLenum t, GLenum a, GLenum p, GLint *params) {
    (void)t;(void)a;(void)p; if (params) *params = 0;
}
void bs_glGetShaderSource(GLuint s, GLsizei b, GLsizei *l, GLchar *src) {
    (void)s;(void)b; if (l) *l = 0; if (src && b > 0) src[0] = '\0';
}
void bs_glGetUniformfv(GLuint p, GLint loc, GLfloat *params) { (void)p;(void)loc; if (params) *params = 0.0f; }
void bs_glGetUniformiv(GLuint p, GLint loc, GLint *params)   { (void)p;(void)loc; if (params) *params = 0; }
void bs_glGetVertexAttribiv(GLuint i, GLenum p, GLint *params) { (void)i;(void)p; if (params) *params = 0; }
void bs_glGetVertexAttribPointerv(GLuint i, GLenum p, void **ptr) { (void)i;(void)p; if (ptr) *ptr = NULL; }
void bs_glFogx(GLenum pname, GLint param) { glFogf(pname, (GLfloat)param / 65536.0f); }
BS_SFP void bs_glLightf(GLenum light, GLenum pname, GLfloat param) { (void)light;(void)pname;(void)param; }
BS_SFP void bs_glLightModelf(GLenum pname, GLfloat param) { (void)pname;(void)param; }

void *bs_eglGetProcAddress(const char *procname) {
    if (!procname) return NULL;
    uintptr_t local = dynlib_lookup(procname);
    if (local) return (void *)local;
    return vglGetProcAddress(procname);
}
