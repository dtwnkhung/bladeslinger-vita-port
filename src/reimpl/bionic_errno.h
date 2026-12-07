#ifndef BLADESLINGER_BIONIC_ERRNO_H
#define BLADESLINGER_BIONIC_ERRNO_H

#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

extern const char *_bionic_ctype_;
extern const short *_bionic_tolower_tab_;
extern const short *_bionic_toupper_tab_;
extern FILE _bionic_sF[3];

int *bionic_errno(void);
int *bionic_h_errno(void);
char *bionic_strerror(int errnum);

#ifdef __cplusplus
}
#endif

#endif // BLADESLINGER_BIONIC_ERRNO_H
