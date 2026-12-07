#ifndef BLADESLINGER_INPUT_VITA_H
#define BLADESLINGER_INPUT_VITA_H

#include <FalsoJNI.h>

#ifdef __cplusplus
extern "C" {
#endif

void input_vita_init(void);
void input_vita_poll_and_inject(jobject unity_player);

#ifdef __cplusplus
}
#endif

#endif // BLADESLINGER_INPUT_VITA_H
