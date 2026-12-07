/*
 * atc_decode.c — Fast Adreno ATC (0x8C92 / 0x87EE / 0x8C93) -> Hardware DXT1/DXT5
 * transcoder and RGBA8888 / ARM NEON 2x2 downscale helpers for PS Vita SGX543MP4+.
 */
#include "reimpl/atc_decode.h"
#include <string.h>
#include <arm_neon.h>

static inline uint8_t expand5(uint32_t v) { return (uint8_t)((v << 3) | (v >> 2)); }
static inline uint8_t expand6(uint32_t v) { return (uint8_t)((v << 2) | (v >> 4)); }
static inline uint8_t clamp8(int v) { return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v)); }

static inline uint16_t pack565(uint8_t r, uint8_t g, uint8_t b) {
    return (uint16_t)(((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3));
}

/* Remap 16x2-bit indices using a 4-entry LUT */
static inline uint32_t remap_2bit_indices(uint32_t idx, const uint8_t map[4]) {
    uint32_t out = 0;
    for (int i = 0; i < 16; i++) {
        uint32_t c = (idx >> (i * 2)) & 3u;
        out |= ((uint32_t)map[c]) << (i * 2);
    }
    return out;
}

static void transcode_atc_color_to_dxt1(const uint8_t *src, uint8_t *dst) {
    uint16_t c0 = (uint16_t)(src[0] | ((uint16_t)src[1] << 8));
    uint16_t c1 = (uint16_t)(src[2] | ((uint16_t)src[3] << 8));
    uint32_t idx = (uint32_t)src[4] | ((uint32_t)src[5] << 8) |
                   ((uint32_t)src[6] << 16) | ((uint32_t)src[7] << 24);

    uint32_t r0 = (c0 >> 10) & 31u;
    uint32_t g0 = (c0 >> 5)  & 31u;
    uint32_t b0 =  c0        & 31u;

    uint32_t r1 = (c1 >> 11) & 31u;
    uint32_t g1 = (c1 >> 5)  & 63u;
    uint32_t b1 =  c1        & 31u;

    uint16_t c0_565 = (uint16_t)((r0 << 11) | (((g0 << 1) | (g0 >> 4)) << 5) | b0);
    uint16_t c1_565 = c1;

    if ((c0 & 0x8000u) == 0) {
        /* Mode 0 (interpolated): ATC {0=c0, 1=2/3c0+1/3c1, 2=1/3c0+2/3c1, 3=c1}
         * DXT1 4-color (d0 > d1): {0=d0, 1=d1, 2=2/3d0+1/3d1, 3=1/3d0+2/3d1} */
        uint16_t d0, d1;
        uint32_t didx;
        if (c0_565 > c1_565) {
            static const uint8_t kMapFwd[4] = { 0, 2, 3, 1 };
            d0 = c0_565; d1 = c1_565;
            didx = remap_2bit_indices(idx, kMapFwd);
        } else if (c1_565 > c0_565) {
            static const uint8_t kMapRev[4] = { 1, 3, 2, 0 };
            d0 = c1_565; d1 = c0_565;
            didx = remap_2bit_indices(idx, kMapRev);
        } else {
            d0 = c0_565; d1 = c1_565;
            didx = 0;
        }
        dst[0] = (uint8_t)(d0 & 0xFFu); dst[1] = (uint8_t)(d0 >> 8);
        dst[2] = (uint8_t)(d1 & 0xFFu); dst[3] = (uint8_t)(d1 >> 8);
        dst[4] = (uint8_t)(didx & 0xFFu);
        dst[5] = (uint8_t)((didx >> 8) & 0xFFu);
        dst[6] = (uint8_t)((didx >> 16) & 0xFFu);
        dst[7] = (uint8_t)((didx >> 24) & 0xFFu);
    } else {
        /* Mode 1 (delta/black): col0=0, col1=c0-c1/4, col2=c0, col3=c1 */
        uint8_t pal[4][3];
        uint8_t cr0 = expand5(r0), cg0 = expand5(g0), cb0 = expand5(b0);
        uint8_t cr1 = expand5(r1), cg1 = expand6(g1), cb1 = expand5(b1);
        pal[0][0] = 0; pal[0][1] = 0; pal[0][2] = 0;
        pal[1][0] = clamp8((int)cr0 - ((int)cr1 >> 2));
        pal[1][1] = clamp8((int)cg0 - ((int)cg1 >> 2));
        pal[1][2] = clamp8((int)cb0 - ((int)cb1 >> 2));
        pal[2][0] = cr0; pal[2][1] = cg0; pal[2][2] = cb0;
        pal[3][0] = cr1; pal[3][1] = cg1; pal[3][2] = cb1;

        /* Pick darkest & brightest used palette colors as DXT1 endpoints */
        int min_l = 1e9, max_l = -1;
        int i_min = 0, i_max = 3;
        uint32_t used_mask = 0;
        for (int i = 0; i < 16; i++) used_mask |= (1u << ((idx >> (i * 2)) & 3u));
        for (int k = 0; k < 4; k++) {
            if (!(used_mask & (1u << k))) continue;
            int lum = (int)pal[k][0] * 3 + (int)pal[k][1] * 6 + (int)pal[k][2];
            if (lum < min_l) { min_l = lum; i_min = k; }
            if (lum > max_l) { max_l = lum; i_max = k; }
        }
        uint16_t d0 = pack565(pal[i_max][0], pal[i_max][1], pal[i_max][2]);
        uint16_t d1 = pack565(pal[i_min][0], pal[i_min][1], pal[i_min][2]);
        if (d0 < d1) { uint16_t t = d0; d0 = d1; d1 = t; }

        /* Build 4 DXT1 palette colors and find nearest for each of the 4 ATC colors */
        uint8_t dpal[4][3];
        dpal[0][0] = expand5((d0 >> 11) & 31u);
        dpal[0][1] = expand6((d0 >> 5) & 63u);
        dpal[0][2] = expand5(d0 & 31u);
        dpal[1][0] = expand5((d1 >> 11) & 31u);
        dpal[1][1] = expand6((d1 >> 5) & 63u);
        dpal[1][2] = expand5(d1 & 31u);
        if (d0 > d1) {
            for (int ch = 0; ch < 3; ch++) {
                dpal[2][ch] = (uint8_t)((2 * dpal[0][ch] + dpal[1][ch] + 1) / 3);
                dpal[3][ch] = (uint8_t)((dpal[0][ch] + 2 * dpal[1][ch] + 1) / 3);
            }
        } else {
            for (int ch = 0; ch < 3; ch++) {
                dpal[2][ch] = (uint8_t)((dpal[0][ch] + dpal[1][ch]) >> 1);
                dpal[3][ch] = 0;
            }
        }
        uint8_t map[4];
        for (int k = 0; k < 4; k++) {
            int best = 0, best_err = 1e9;
            for (int j = 0; j < 4; j++) {
                int dr = (int)pal[k][0] - (int)dpal[j][0];
                int dg = (int)pal[k][1] - (int)dpal[j][1];
                int db = (int)pal[k][2] - (int)dpal[j][2];
                int err = dr * dr + dg * dg + db * db;
                if (err < best_err) { best_err = err; best = j; }
            }
            map[k] = (uint8_t)best;
        }
        uint32_t didx = remap_2bit_indices(idx, map);
        dst[0] = (uint8_t)(d0 & 0xFFu); dst[1] = (uint8_t)(d0 >> 8);
        dst[2] = (uint8_t)(d1 & 0xFFu); dst[3] = (uint8_t)(d1 >> 8);
        dst[4] = (uint8_t)(didx & 0xFFu);
        dst[5] = (uint8_t)((didx >> 8) & 0xFFu);
        dst[6] = (uint8_t)((didx >> 16) & 0xFFu);
        dst[7] = (uint8_t)((didx >> 24) & 0xFFu);
    }
}

void atc_rgb4_to_dxt1(const uint8_t *src, uint8_t *dst, int width, int height) {
    int bx = (width + 3) >> 2;
    int by = (height + 3) >> 2;
    int total = bx * by;
    for (int i = 0; i < total; i++) {
        transcode_atc_color_to_dxt1(src + i * 8, dst + i * 8);
    }
}

void atc_rgba_interp_to_dxt5(const uint8_t *src, uint8_t *dst, int width, int height) {
    int bx = (width + 3) >> 2;
    int by = (height + 3) >> 2;
    int total = bx * by;
    for (int i = 0; i < total; i++) {
        const uint8_t *sb = src + i * 16;
        uint8_t *db = dst + i * 16;
        /* ATC interpolated alpha block is byte-for-byte identical to DXT5/BC3 alpha */
        memcpy(db, sb, 8);
        transcode_atc_color_to_dxt1(sb + 8, db + 8);
    }
}

void atc_rgba_explicit_to_dxt3(const uint8_t *src, uint8_t *dst, int width, int height) {
    int bx = (width + 3) >> 2;
    int by = (height + 3) >> 2;
    int total = bx * by;
    for (int i = 0; i < total; i++) {
        const uint8_t *sb = src + i * 16;
        uint8_t *db = dst + i * 16;
        memcpy(db, sb, 8);
        transcode_atc_color_to_dxt1(sb + 8, db + 8);
    }
}

static void decode_atc_color_block(const uint8_t *src, uint8_t out_rgb[16][3]) {
    uint16_t c0 = (uint16_t)(src[0] | ((uint16_t)src[1] << 8));
    uint16_t c1 = (uint16_t)(src[2] | ((uint16_t)src[3] << 8));
    uint32_t idx = (uint32_t)src[4] | ((uint32_t)src[5] << 8) |
                   ((uint32_t)src[6] << 16) | ((uint32_t)src[7] << 24);
    uint8_t r0 = expand5((c0 >> 10) & 31u), g0 = expand5((c0 >> 5) & 31u), b0 = expand5(c0 & 31u);
    uint8_t r1 = expand5((c1 >> 11) & 31u), g1 = expand6((c1 >> 5) & 63u), b1 = expand5(c1 & 31u);
    uint8_t pal[4][3];
    if ((c0 & 0x8000u) == 0) {
        pal[0][0] = r0; pal[0][1] = g0; pal[0][2] = b0;
        pal[1][0] = (uint8_t)((2 * r0 + r1 + 1) / 3);
        pal[1][1] = (uint8_t)((2 * g0 + g1 + 1) / 3);
        pal[1][2] = (uint8_t)((2 * b0 + b1 + 1) / 3);
        pal[2][0] = (uint8_t)((r0 + 2 * r1 + 1) / 3);
        pal[2][1] = (uint8_t)((g0 + 2 * g1 + 1) / 3);
        pal[2][2] = (uint8_t)((b0 + 2 * b1 + 1) / 3);
        pal[3][0] = r1; pal[3][1] = g1; pal[3][2] = b1;
    } else {
        pal[0][0] = 0; pal[0][1] = 0; pal[0][2] = 0;
        pal[1][0] = clamp8((int)r0 - ((int)r1 >> 2));
        pal[1][1] = clamp8((int)g0 - ((int)g1 >> 2));
        pal[1][2] = clamp8((int)b0 - ((int)b1 >> 2));
        pal[2][0] = r0; pal[2][1] = g0; pal[2][2] = b0;
        pal[3][0] = r1; pal[3][1] = g1; pal[3][2] = b1;
    }
    for (int i = 0; i < 16; i++) {
        uint32_t c = (idx >> (i * 2)) & 3u;
        out_rgb[i][0] = pal[c][0];
        out_rgb[i][1] = pal[c][1];
        out_rgb[i][2] = pal[c][2];
    }
}

void atc_decode_rgba8888(const uint8_t *src, uint8_t *dst, int width, int height, uint32_t fmt) {
    int bx = (width + 3) >> 2;
    int by = (height + 3) >> 2;
    int has_alpha = (fmt != BS_GL_ATC_RGB_AMD);
    int bsize = has_alpha ? 16 : 8;

    for (int ty = 0; ty < by; ty++) {
        for (int tx = 0; tx < bx; tx++) {
            const uint8_t *sb = src + (ty * bx + tx) * bsize;
            uint8_t rgb[16][3];
            uint8_t alpha[16];

            if (!has_alpha) {
                decode_atc_color_block(sb, rgb);
                memset(alpha, 255, 16);
            } else if (fmt == BS_GL_ATC_RGBA_EXPLICIT_ALPHA_AMD) {
                for (int i = 0; i < 8; i++) {
                    uint8_t lo = sb[i] & 0x0Fu, hi = sb[i] >> 4;
                    alpha[i * 2]     = (uint8_t)((lo << 4) | lo);
                    alpha[i * 2 + 1] = (uint8_t)((hi << 4) | hi);
                }
                decode_atc_color_block(sb + 8, rgb);
            } else {
                uint8_t a0 = sb[0], a1 = sb[1];
                uint8_t ap[8];
                ap[0] = a0; ap[1] = a1;
                if (a0 > a1) {
                    for (int k = 1; k <= 6; k++) ap[k + 1] = (uint8_t)(((7 - k) * a0 + k * a1 + 3) / 7);
                } else {
                    for (int k = 1; k <= 4; k++) ap[k + 1] = (uint8_t)(((5 - k) * a0 + k * a1 + 2) / 5);
                    ap[6] = 0; ap[7] = 255;
                }
                uint64_t abits = 0;
                for (int k = 0; k < 6; k++) abits |= ((uint64_t)sb[2 + k]) << (k * 8);
                for (int i = 0; i < 16; i++) alpha[i] = ap[(abits >> (i * 3)) & 7u];
                decode_atc_color_block(sb + 8, rgb);
            }

            for (int py = 0; py < 4; py++) {
                int y = ty * 4 + py;
                if (y >= height) continue;
                for (int px = 0; px < 4; px++) {
                    int x = tx * 4 + px;
                    if (x >= width) continue;
                    int pi = py * 4 + px;
                    uint8_t *o = dst + (y * width + x) * 4;
                    o[0] = rgb[pi][0];
                    o[1] = rgb[pi][1];
                    o[2] = rgb[pi][2];
                    o[3] = alpha[pi];
                }
            }
        }
    }
}

void neon_downscale_2x2_rgba8888(const uint8_t *src, int src_w, int src_h, uint8_t *dst) {
    int dw = src_w >> 1;
    int dh = src_h >> 1;
    if (dw <= 0) dw = 1;
    if (dh <= 0) dh = 1;
    for (int y = 0; y < dh; y++) {
        const uint8_t *r0 = src + (y * 2) * src_w * 4;
        const uint8_t *r1 = (y * 2 + 1 < src_h) ? (src + (y * 2 + 1) * src_w * 4) : r0;
        uint8_t *o = dst + y * dw * 4;
        int x = 0;
        for (; x + 4 <= dw; x += 4) {
            uint32x4x2_t a = vld2q_u32((const uint32_t *)(r0 + x * 8));
            uint32x4x2_t b = vld2q_u32((const uint32_t *)(r1 + x * 8));
            uint8x16_t h0 = vrhaddq_u8(vreinterpretq_u8_u32(a.val[0]), vreinterpretq_u8_u32(a.val[1]));
            uint8x16_t h1 = vrhaddq_u8(vreinterpretq_u8_u32(b.val[0]), vreinterpretq_u8_u32(b.val[1]));
            uint8x16_t avg = vrhaddq_u8(h0, h1);
            vst1q_u8(o + x * 4, avg);
        }
        for (; x < dw; x++) {
            const uint8_t *p00 = r0 + (x * 2) * 4;
            const uint8_t *p01 = (x * 2 + 1 < src_w) ? (r0 + (x * 2 + 1) * 4) : p00;
            const uint8_t *p10 = r1 + (x * 2) * 4;
            const uint8_t *p11 = (x * 2 + 1 < src_w) ? (r1 + (x * 2 + 1) * 4) : p10;
            for (int c = 0; c < 4; c++) {
                o[x * 4 + c] = (uint8_t)(((int)p00[c] + p01[c] + p10[c] + p11[c] + 2) >> 2);
            }
        }
    }
}
