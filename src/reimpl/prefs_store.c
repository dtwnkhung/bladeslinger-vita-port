#include "reimpl/prefs_store.h"
#include "reimpl/logger.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define PREFS_PATH DATA_PATH "files/playerprefs.ini"
#define MAX_PREFS  512

typedef struct {
    int  used;
    char type; // 'i', 'f', 's'
    char key[128];
    char val[256];
} PrefEntry;

static PrefEntry g_prefs[MAX_PREFS];
static int g_prefs_loaded = 0;

static int find_entry(const char *key) {
    if (!key) return -1;
    for (int i = 0; i < MAX_PREFS; i++) {
        if (g_prefs[i].used && strcmp(g_prefs[i].key, key) == 0) return i;
    }
    return -1;
}

static int alloc_entry(const char *key) {
    int idx = find_entry(key);
    if (idx >= 0) return idx;
    for (int i = 0; i < MAX_PREFS; i++) {
        if (!g_prefs[i].used) {
            g_prefs[i].used = 1;
            snprintf(g_prefs[i].key, sizeof(g_prefs[i].key), "%.127s", key);
            return i;
        }
    }
    return -1;
}

void prefs_store_load(void) {
    if (g_prefs_loaded) return;
    g_prefs_loaded = 1;
    FILE *f = fopen(PREFS_PATH, "rb");
    if (!f) return;
    char line[512];
    int count = 0;
    while (fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        if (len < 3 || line[1] != '|') continue;
        char type = line[0];
        char *eq = strchr(line + 2, '=');
        if (!eq) continue;
        *eq = '\0';
        int idx = alloc_entry(line + 2);
        if (idx >= 0) {
            g_prefs[idx].type = type;
            snprintf(g_prefs[idx].val, sizeof(g_prefs[idx].val), "%s", eq + 1);
            count++;
        }
    }
    fclose(f);
    LOGI("[SAVE] Loaded %d PlayerPrefs entries from %s", count, PREFS_PATH);
}

void prefs_store_save(void) {
    mkdir(DATA_PATH "files", 0777);
    FILE *f = fopen(PREFS_PATH, "wb");
    if (!f) {
        LOGW("[SAVE] Failed to open %s for writing", PREFS_PATH);
        return;
    }
    int count = 0;
    for (int i = 0; i < MAX_PREFS; i++) {
        if (g_prefs[i].used) {
            fprintf(f, "%c|%s=%s\n", g_prefs[i].type, g_prefs[i].key, g_prefs[i].val);
            count++;
        }
    }
    fclose(f);
    LOGI("[SAVE] Persisted %d PlayerPrefs entries", count);
}

int prefs_store_contains(const char *key) {
    prefs_store_load();
    return find_entry(key) >= 0;
}

void prefs_store_remove(const char *key) {
    prefs_store_load();
    int idx = find_entry(key);
    if (idx >= 0) g_prefs[idx].used = 0;
}

void prefs_store_clear(void) {
    memset(g_prefs, 0, sizeof(g_prefs));
    g_prefs_loaded = 1;
}

int prefs_store_get_int(const char *key, int def_val) {
    prefs_store_load();
    int idx = find_entry(key);
    return (idx >= 0) ? atoi(g_prefs[idx].val) : def_val;
}

float prefs_store_get_float(const char *key, float def_val) {
    prefs_store_load();
    int idx = find_entry(key);
    return (idx >= 0) ? (float)atof(g_prefs[idx].val) : def_val;
}

const char *prefs_store_get_string(const char *key, const char *def_val) {
    prefs_store_load();
    int idx = find_entry(key);
    return (idx >= 0) ? g_prefs[idx].val : (def_val ? def_val : "");
}

void prefs_store_set_int(const char *key, int val) {
    prefs_store_load();
    int idx = alloc_entry(key);
    if (idx < 0) return;
    g_prefs[idx].type = 'i';
    snprintf(g_prefs[idx].val, sizeof(g_prefs[idx].val), "%d", val);
}

void prefs_store_set_float(const char *key, float val) {
    prefs_store_load();
    int idx = alloc_entry(key);
    if (idx < 0) return;
    g_prefs[idx].type = 'f';
    snprintf(g_prefs[idx].val, sizeof(g_prefs[idx].val), "%.6g", val);
}

void prefs_store_set_string(const char *key, const char *val) {
    prefs_store_load();
    int idx = alloc_entry(key);
    if (idx < 0) return;
    g_prefs[idx].type = 's';
    snprintf(g_prefs[idx].val, sizeof(g_prefs[idx].val), "%s", val ? val : "");
}
