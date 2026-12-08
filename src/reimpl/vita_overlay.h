#ifndef BLADESLINGER_VITA_OVERLAY_H
#define BLADESLINGER_VITA_OVERLAY_H

#include <vitaGL.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void vita_overlay_set_viewport(int w, int h);
void vita_overlay_init(void);
void vita_overlay_draw_boot_progress(float progress, const char *title, const char *subtitle);
void vita_overlay_draw_fatal_error(const char *headline, const char *line1,
                                   const char *line2, const char *line3);
void vita_overlay_draw_hud(float fps, float avg_ms, float max_ms,
                           uint32_t free_lpddr_mb, uint32_t free_cdram_mb,
                           uint32_t mono_used_mb, uint32_t draws);
void vita_overlay_draw_trainer(const char **tab_names, int tab_count, int active_tab,
                               const char **item_labels, const char **item_vals,
                               const int *item_on, int item_count,
                               int selected_idx, const char *status_msg);

#ifdef __cplusplus
}
#endif

#endif // BLADESLINGER_VITA_OVERLAY_H
