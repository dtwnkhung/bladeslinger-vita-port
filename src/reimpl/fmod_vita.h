#ifndef BLADESLINGER_FMOD_VITA_H
#define BLADESLINGER_FMOD_VITA_H

#include <FalsoJNI.h>

#ifdef __cplusplus
extern "C" {
#endif

void    fmod_vita_start(jobject fmod_device_obj);
void    fmod_vita_stop(void);
void    fmod_vita_close(void);
int     fmod_vita_is_running(void);

jobject fmod_vita_get_buffer_obj(void);
void   *fmod_vita_get_buffer_addr(void);
jlong   fmod_vita_get_buffer_capacity(void);

#ifdef __cplusplus
}
#endif

#endif // BLADESLINGER_FMOD_VITA_H
