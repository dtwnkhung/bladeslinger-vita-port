#ifndef BLADESLINGER_ATC_DECODE_H
#define BLADESLINGER_ATC_DECODE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Adreno AMD_compressed_ATC_texture enums */
#define BS_GL_ATC_RGB_AMD                     0x8C92u
#define BS_GL_ATC_RGBA_EXPLICIT_ALPHA_AMD     0x8C93u
#define BS_GL_ATC_RGBA_INTERPOLATED_ALPHA_AMD 0x87EEu

/* Fast block transcoding: ATC_RGB4 -> DXT1 (8 B/block) & ATC_RGBA_INTERP -> DXT5 (16 B/block) */
void atc_rgb4_to_dxt1(const uint8_t *src, uint8_t *dst, int width, int height);
void atc_rgba_interp_to_dxt5(const uint8_t *src, uint8_t *dst, int width, int height);
void atc_rgba_explicit_to_dxt3(const uint8_t *src, uint8_t *dst, int width, int height);

/* Full RGBA8888 software decode fallback (used for non-multiple-of-4 mips or diagnostics) */
void atc_decode_rgba8888(const uint8_t *src, uint8_t *dst, int width, int height, uint32_t fmt);

/* ARM NEON 2x2 RGBA8888 box downscale (KB-GPU-001) */
void neon_downscale_2x2_rgba8888(const uint8_t *src, int src_w, int src_h, uint8_t *dst);

#ifdef __cplusplus
}
#endif

#endif // BLADESLINGER_ATC_DECODE_H
