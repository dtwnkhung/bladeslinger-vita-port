#ifndef BLADESLINGER_TEST_HARNESS_H
#define BLADESLINGER_TEST_HARNESS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int      active;
    int      has_touch;
    float    tx, ty;
    int      touch_count;
    float    tx2, ty2;
    uint32_t buttons;
    uint8_t  lx, ly, rx, ry;
} ReplayOverride;

void test_harness_init(void);
void test_harness_bind_mono(void *mono_mod);
void test_harness_pre_render(uint32_t frame_idx);
void test_harness_on_log(const char *msg);
void test_harness_get_override(ReplayOverride *out);
void test_harness_on_frame_presented(uint32_t frame_idx, float fps, float avg_ms, float max_ms);
int  test_harness_should_quit(void);

#ifdef __cplusplus
}
#endif

#endif // BLADESLINGER_TEST_HARNESS_H
