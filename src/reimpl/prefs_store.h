#ifndef BLADESLINGER_PREFS_STORE_H
#define BLADESLINGER_PREFS_STORE_H

#ifdef __cplusplus
extern "C" {
#endif

void prefs_store_load(void);
void prefs_store_save(void);
int  prefs_store_contains(const char *key);
void prefs_store_remove(const char *key);
void prefs_store_clear(void);

int         prefs_store_get_int(const char *key, int def_val);
float       prefs_store_get_float(const char *key, float def_val);
const char *prefs_store_get_string(const char *key, const char *def_val);

void prefs_store_set_int(const char *key, int val);
void prefs_store_set_float(const char *key, float val);
void prefs_store_set_string(const char *key, const char *val);

#ifdef __cplusplus
}
#endif

#endif // BLADESLINGER_PREFS_STORE_H
