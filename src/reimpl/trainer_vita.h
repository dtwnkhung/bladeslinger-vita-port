#ifndef BSLG_TRAINER_VITA_H
#define BSLG_TRAINER_VITA_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Bind Mono embedding API symbols from loaded libmono.so (called once at boot) */
void trainer_vita_bind_mono(void *mono_mod_ptr);

/* Toggle Trainer menu visibility (triggered by L + R + SELECT) */
void trainer_vita_toggle(void);
int  trainer_vita_is_open(void);

/* Feed PS Vita SceCtrlData.buttons while Trainer is open (edge-triggered navigation) */
void trainer_vita_handle_buttons(uint32_t buttons);

/* Execute pending one-shot actions & maintain active toggles on the main Unity/Mono thread */
void trainer_vita_tick(void);

/* Render Trainer menu overlay on top of the game framebuffer (called right before vglSwapBuffers) */
void trainer_vita_draw_overlay(void);

#ifdef __cplusplus
}
#endif

#endif /* BSLG_TRAINER_VITA_H */
