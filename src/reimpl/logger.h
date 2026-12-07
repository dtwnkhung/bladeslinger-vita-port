#ifndef BLADESLINGER_LOGGER_H
#define BLADESLINGER_LOGGER_H

#include <stdarg.h>

#ifdef __cplusplus
extern "C" {
#endif

void bs_log_init(const char *path);
void bs_log_flush(void);
void bs_log_close(void);
void bs_log_vprintf(const char *tag, const char *fmt, va_list ap);
void bs_log_printf(const char *tag, const char *fmt, ...);

#define LOGI(fmt, ...) bs_log_printf("INFO", fmt, ##__VA_ARGS__)
#define LOGW(fmt, ...) bs_log_printf("WARN", fmt, ##__VA_ARGS__)
#define LOGE(fmt, ...) bs_log_printf("ERR ", fmt, ##__VA_ARGS__)
#define LOGD(fmt, ...) bs_log_printf("DBG ", fmt, ##__VA_ARGS__)

#ifdef __cplusplus
}
#endif

#endif // BLADESLINGER_LOGGER_H
