#ifndef BLADESLINGER_UNITY_JNI_H
#define BLADESLINGER_UNITY_JNI_H

#include <FalsoJNI.h>

#ifdef __cplusplus
extern "C" {
#endif

void    unity_jni_init(void);
void   *unity_jni_get_native(const char *name);
jobject unity_jni_get_unity_player(void);
jobject unity_jni_get_context(void);
jobject unity_jni_get_fmod_device(void);
int     unity_jni_consume_video_pulse(void);

#ifdef __cplusplus
}
#endif

#endif // BLADESLINGER_UNITY_JNI_H
