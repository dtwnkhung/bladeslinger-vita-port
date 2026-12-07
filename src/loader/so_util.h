#ifndef BLADESLINGER_SO_UTIL_H
#define BLADESLINGER_SO_UTIL_H

#include <stddef.h>
#include <stdint.h>
#include <psp2common/types.h>
#include "elf.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MAX_DATA_SEG 4

typedef struct so_module {
    struct so_module *next;

    SceUID reserve_blockid;
    uintptr_t reserve_base;
    size_t reserve_size;

    uintptr_t patch_base, patch_head;
    size_t patch_size;

    uintptr_t text_base;
    size_t text_size;

    uintptr_t load_addr;
    uintptr_t data_base[MAX_DATA_SEG];
    size_t data_size[MAX_DATA_SEG];
    int n_data;

    uintptr_t exidx_base;
    size_t exidx_size;

    Elf32_Dyn *dynamic;
    Elf32_Sym *dynsym;
    Elf32_Rel *reldyn;
    Elf32_Rel *relplt;

    void (**init_array)(void);
    uint32_t *hash;

    uint32_t num_dynamic;
    uint32_t num_dynsym;
    uint32_t num_reldyn;
    uint32_t num_relplt;
    uint32_t num_init_array;

    char *soname;
    char *dynstr;
    char name_buf[64];
} so_module;

typedef struct {
    uintptr_t addr;
    uintptr_t thumb_addr;
    uint32_t orig_instr[2];
    uint32_t patch_instr[2];
} so_hook;

typedef struct {
    const char *symbol;
    uintptr_t func;
} so_default_dynlib;

int so_file_load(so_module *mod, const char *filename, uintptr_t preferred_addr);
int so_relocate(const so_module *mod);
int so_resolve(const so_module *mod, const so_default_dynlib *default_dynlib,
               int size_default_dynlib, int default_dynlib_only);
void so_flush_caches(const so_module *mod);
void so_initialize(const so_module *mod);
uintptr_t so_symbol(const so_module *mod, const char *symbol);
so_module *so_find_module(const char *name);
so_module *so_find_module_by_addr(uintptr_t addr);
so_hook hook_addr(uintptr_t addr, uintptr_t dst);

/* Preimage-checked Bladeslinger binary patches (see PATCHES.md) */
int so_apply_kuser_patches_unity(const so_module *mod);
int so_apply_mono_patches(const so_module *mod);

#ifdef __cplusplus
}
#endif

#endif // BLADESLINGER_SO_UTIL_H
