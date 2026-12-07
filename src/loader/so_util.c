/*
 * so_util.c — Android ELF32 .so loader for PS Vita (kubridge RWX MemBlock).
 * Includes preimage-checked Linux ARM kuser helper replacements for libunity.so
 * (P001-P047) and raw svc #0 cacheflush replacement for libmono.so (P048).
 */
#include "loader/so_util.h"
#include "reimpl/mono_gc_vita.h"
#include "reimpl/logger.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/sysmem.h>
#include <kubridge.h>
#include <vitaGL.h>

#define PAGE_SIZE_4K 0x1000u
#define ALIGN_DOWN(x, a) ((x) & ~((a) - 1u))
#define ALIGN_UP(x, a)   (((x) + ((a) - 1u)) & ~((a) - 1u))
#define PATCH_SZ         0x10000u

static so_module *g_head = NULL;
static so_module *g_tail = NULL;

static uint32_t elf_hash(const char *name) {
    uint32_t h = 0, g;
    while (*name) {
        h = (h << 4) + (unsigned char)*name++;
        g = h & 0xf0000000u;
        if (g) h ^= g >> 24;
        h &= ~g;
    }
    return h;
}

static so_hook hook_thumb(uintptr_t addr, uintptr_t dst) {
    so_hook h = {0};
    if (!addr) return h;
    h.thumb_addr = addr;
    addr &= ~1u;
    if (addr & 2u) {
        *(uint16_t *)addr = 0xbf00;
        addr += 2u;
    }
    h.addr = addr;
    h.patch_instr[0] = 0xf000f8dfu;
    h.patch_instr[1] = dst;
    sceClibMemcpy(&h.orig_instr, (void *)addr, sizeof(h.orig_instr));
    sceClibMemcpy((void *)addr, h.patch_instr, sizeof(h.patch_instr));
    kuKernelFlushCaches((void *)addr, sizeof(h.patch_instr));
    return h;
}

static so_hook hook_arm(uintptr_t addr, uintptr_t dst) {
    so_hook h = {0};
    if (!addr) return h;
    h.addr = addr;
    h.patch_instr[0] = 0xe51ff004u; // LDR PC, [PC, #-4]
    h.patch_instr[1] = dst;
    sceClibMemcpy(&h.orig_instr, (void *)addr, sizeof(h.orig_instr));
    sceClibMemcpy((void *)addr, h.patch_instr, sizeof(h.patch_instr));
    kuKernelFlushCaches((void *)addr, sizeof(h.patch_instr));
    return h;
}

so_hook hook_addr(uintptr_t addr, uintptr_t dst) {
    return (addr & 1u) ? hook_thumb(addr, dst) : hook_arm(addr, dst);
}

void so_flush_caches(const so_module *mod) {
    if (!mod || !mod->text_base || !mod->text_size) return;
    if (mod->reserve_base && mod->reserve_size)
        kuKernelFlushCaches((void *)mod->reserve_base, mod->reserve_size);
    else
        kuKernelFlushCaches((void *)mod->text_base, mod->text_size);
}

static int so_read_exact(SceUID fd, SceOff off, void *dst, size_t len) {
    if (len == 0) return 0;
    if (sceIoLseek(fd, off, SCE_SEEK_SET) != off) return -1;
    size_t got = 0;
    while (got < len) {
        SceSize chunk = (SceSize)((len - got) > (4u * 1024u * 1024u) ? (4u * 1024u * 1024u) : (len - got));
        int rd = sceIoRead(fd, (uint8_t *)dst + got, chunk);
        if (rd <= 0) return -2;
        got += (size_t)rd;
    }
    return 0;
}

int so_file_load(so_module *mod, const char *filename, uintptr_t preferred_addr) {
    (void)preferred_addr;
    memset(mod, 0, sizeof(so_module));
    mod->reserve_blockid = -1;

    const char *base_name = strrchr(filename, '/');
    snprintf(mod->name_buf, sizeof(mod->name_buf), "%s", base_name ? base_name + 1 : filename);

    SceUID fd = sceIoOpen(filename, SCE_O_RDONLY, 0);
    if (fd < 0) {
        LOGE("so_file_load: failed to open %s (0x%08x)", filename, fd);
        return fd;
    }
    SceOff so_size = sceIoLseek(fd, 0, SCE_SEEK_END);
    if (so_size <= (SceOff)sizeof(Elf32_Ehdr)) {
        sceIoClose(fd);
        LOGE("so_file_load: invalid size %lld for %s", (long long)so_size, filename);
        return -1;
    }

    Elf32_Ehdr ehdr;
    if (so_read_exact(fd, 0, &ehdr, sizeof(ehdr)) < 0) {
        sceIoClose(fd);
        return -2;
    }
    if (memcmp(ehdr.e_ident, ELFMAG, SELFMAG) != 0 || ehdr.e_machine != EM_ARM) {
        sceIoClose(fd);
        LOGE("so_file_load: invalid ARM ELF header in %s", filename);
        return -3;
    }
    if (ehdr.e_phnum == 0 || ehdr.e_phentsize != sizeof(Elf32_Phdr) ||
        (SceOff)ehdr.e_phoff + (SceOff)ehdr.e_phnum * (SceOff)sizeof(Elf32_Phdr) > so_size) {
        sceIoClose(fd);
        LOGE("so_file_load: invalid program headers in %s", filename);
        return -4;
    }

    size_t phdr_sz = (size_t)ehdr.e_phnum * sizeof(Elf32_Phdr);
    Elf32_Phdr *phdr = (Elf32_Phdr *)malloc(phdr_sz);
    if (!phdr || so_read_exact(fd, (SceOff)ehdr.e_phoff, phdr, phdr_sz) < 0) {
        free(phdr);
        sceIoClose(fd);
        return -2;
    }

    uintptr_t min_va = 0xffffffffu;
    uintptr_t max_va = 0;
    for (int i = 0; i < ehdr.e_phnum; i++) {
        if (phdr[i].p_type == PT_LOAD) {
            if (phdr[i].p_vaddr < min_va) min_va = phdr[i].p_vaddr;
            uintptr_t seg_end = phdr[i].p_vaddr + phdr[i].p_memsz;
            if (seg_end > max_va) max_va = seg_end;
        }
    }
    if (min_va >= max_va) {
        free(phdr);
        sceIoClose(fd);
        return -4;
    }

    min_va = ALIGN_DOWN(min_va, PAGE_SIZE_4K);
    max_va = ALIGN_UP(max_va, PAGE_SIZE_4K);
    size_t img_span = max_va - min_va;
    mod->patch_size = PATCH_SZ;
    mod->reserve_size = ALIGN_UP(mod->patch_size + img_span, 0x100000u);

    void *res_ptr = NULL;
    mod->reserve_blockid = sceKernelAllocMemBlock("so_rwx", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, mod->reserve_size, NULL);
    if (mod->reserve_blockid >= 0)
        sceKernelGetMemBlockBase(mod->reserve_blockid, &res_ptr);
    if (mod->reserve_blockid < 0 || !res_ptr) {
        int err = mod->reserve_blockid < 0 ? mod->reserve_blockid : -5;
        if (mod->reserve_blockid >= 0) sceKernelFreeMemBlock(mod->reserve_blockid);
        mod->reserve_blockid = -1;
        free(phdr);
        sceIoClose(fd);
        LOGE("so_file_load: alloc %u B failed: 0x%08x", (unsigned)mod->reserve_size, err);
        return err;
    }

    mod->reserve_base = (uintptr_t)res_ptr;
    mod->patch_base = mod->reserve_base;
    mod->patch_head = mod->patch_base;
    mod->load_addr = mod->reserve_base + mod->patch_size - min_va;

    int rc = kuKernelMemProtect((void *)mod->reserve_base, mod->reserve_size,
                                KU_KERNEL_PROT_READ | KU_KERNEL_PROT_WRITE | KU_KERNEL_PROT_EXEC);
    if (rc < 0) {
        LOGE("so_file_load: kuKernelMemProtect RWX failed: 0x%08x", rc);
        sceKernelFreeMemBlock(mod->reserve_blockid);
        mod->reserve_blockid = -1;
        free(phdr);
        sceIoClose(fd);
        return rc;
    }

    sceClibMemset((void *)(mod->load_addr + min_va), 0, img_span);

    uintptr_t dyn_va = 0;
    size_t dyn_sz = 0;
    for (int i = 0; i < ehdr.e_phnum; i++) {
        if (phdr[i].p_type == PT_LOAD) {
            uintptr_t dst = mod->load_addr + phdr[i].p_vaddr;
            if (phdr[i].p_filesz > 0) {
                if ((SceOff)phdr[i].p_offset + (SceOff)phdr[i].p_filesz > so_size ||
                    so_read_exact(fd, (SceOff)phdr[i].p_offset, (void *)dst, phdr[i].p_filesz) < 0) {
                    sceKernelFreeMemBlock(mod->reserve_blockid);
                    mod->reserve_blockid = -1;
                    free(phdr);
                    sceIoClose(fd);
                    return -2;
                }
            }
            if ((phdr[i].p_flags & PF_X) && mod->text_base == 0) {
                mod->text_base = dst;
                mod->text_size = phdr[i].p_memsz;
            } else if (!(phdr[i].p_flags & PF_X) && mod->n_data < MAX_DATA_SEG) {
                mod->data_base[mod->n_data] = dst;
                mod->data_size[mod->n_data] = phdr[i].p_memsz;
                mod->n_data++;
            }
        } else if (phdr[i].p_type == PT_DYNAMIC) {
            dyn_va = mod->load_addr + phdr[i].p_vaddr;
            dyn_sz = phdr[i].p_memsz;
        } else if (phdr[i].p_type == PT_ARM_EXIDX) {
            mod->exidx_base = mod->load_addr + phdr[i].p_vaddr;
            mod->exidx_size = phdr[i].p_memsz;
        }
    }
    free(phdr);

    if (ehdr.e_shnum > 0 && ehdr.e_shoff > 0 && ehdr.e_shstrndx < ehdr.e_shnum &&
        ehdr.e_shentsize == sizeof(Elf32_Shdr) &&
        (SceOff)ehdr.e_shoff + (SceOff)ehdr.e_shnum * (SceOff)sizeof(Elf32_Shdr) <= so_size) {
        size_t shdr_sz = (size_t)ehdr.e_shnum * sizeof(Elf32_Shdr);
        Elf32_Shdr *shdr = (Elf32_Shdr *)malloc(shdr_sz);
        if (shdr && so_read_exact(fd, (SceOff)ehdr.e_shoff, shdr, shdr_sz) == 0) {
            size_t shstr_sz = shdr[ehdr.e_shstrndx].sh_size;
            SceOff shstr_off = (SceOff)shdr[ehdr.e_shstrndx].sh_offset;
            if (shstr_sz > 0 && shstr_sz <= 1024u * 1024u && shstr_off + (SceOff)shstr_sz <= so_size) {
                char *shstr = (char *)malloc(shstr_sz + 1u);
                if (shstr && so_read_exact(fd, shstr_off, shstr, shstr_sz) == 0) {
                    shstr[shstr_sz] = '\0';
                    for (int i = 0; i < ehdr.e_shnum; i++) {
                        if (shdr[i].sh_name >= shstr_sz) continue;
                        const char *sname = shstr + shdr[i].sh_name;
                        uintptr_t saddr = mod->load_addr + shdr[i].sh_addr;
                        size_t ssize = shdr[i].sh_size;
                        if (strcmp(sname, ".dynamic") == 0) {
                            mod->dynamic = (Elf32_Dyn *)saddr;
                            mod->num_dynamic = (uint32_t)(ssize / sizeof(Elf32_Dyn));
                        } else if (strcmp(sname, ".dynstr") == 0) {
                            mod->dynstr = (char *)saddr;
                        } else if (strcmp(sname, ".dynsym") == 0) {
                            mod->dynsym = (Elf32_Sym *)saddr;
                            mod->num_dynsym = (uint32_t)(ssize / sizeof(Elf32_Sym));
                        } else if (strcmp(sname, ".rel.dyn") == 0) {
                            mod->reldyn = (Elf32_Rel *)saddr;
                            mod->num_reldyn = (uint32_t)(ssize / sizeof(Elf32_Rel));
                        } else if (strcmp(sname, ".rel.plt") == 0) {
                            mod->relplt = (Elf32_Rel *)saddr;
                            mod->num_relplt = (uint32_t)(ssize / sizeof(Elf32_Rel));
                        } else if (strcmp(sname, ".init_array") == 0) {
                            mod->init_array = (void (**)(void))saddr;
                            mod->num_init_array = (uint32_t)(ssize / sizeof(void *));
                        } else if (strcmp(sname, ".hash") == 0) {
                            mod->hash = (uint32_t *)saddr;
                        } else if (strcmp(sname, ".ARM.exidx") == 0) {
                            mod->exidx_base = saddr;
                            mod->exidx_size = ssize;
                        }
                    }
                }
                free(shstr);
            }
        }
        free(shdr);
    }
    sceIoClose(fd);

    if (!mod->dynamic && dyn_va) {
        mod->dynamic = (Elf32_Dyn *)dyn_va;
        uint32_t max_entries = (uint32_t)(dyn_sz / sizeof(Elf32_Dyn));
        uint32_t cnt = 0;
        while (cnt < max_entries && mod->dynamic[cnt].d_tag != DT_NULL) cnt++;
        mod->num_dynamic = cnt;
    }

    if (mod->dynamic) {
        for (uint32_t i = 0; i < mod->num_dynamic; i++) {
            Elf32_Sword tag = mod->dynamic[i].d_tag;
            uintptr_t val = mod->dynamic[i].d_un.d_ptr;
            if (tag == DT_NULL) break;
            switch (tag) {
                case DT_STRTAB:     if (!mod->dynstr) mod->dynstr = (char *)(mod->load_addr + val); break;
                case DT_SYMTAB:     if (!mod->dynsym) mod->dynsym = (Elf32_Sym *)(mod->load_addr + val); break;
                case DT_HASH:       if (!mod->hash) mod->hash = (uint32_t *)(mod->load_addr + val); break;
                case DT_REL:        if (!mod->reldyn) mod->reldyn = (Elf32_Rel *)(mod->load_addr + val); break;
                case DT_RELSZ:      if (!mod->num_reldyn) mod->num_reldyn = (uint32_t)(val / sizeof(Elf32_Rel)); break;
                case DT_JMPREL:     if (!mod->relplt) mod->relplt = (Elf32_Rel *)(mod->load_addr + val); break;
                case DT_PLTRELSZ:   if (!mod->num_relplt) mod->num_relplt = (uint32_t)(val / sizeof(Elf32_Rel)); break;
                case DT_INIT_ARRAY: if (!mod->init_array) mod->init_array = (void (**)(void))(mod->load_addr + val); break;
                case DT_INIT_ARRAYSZ: if (!mod->num_init_array) mod->num_init_array = (uint32_t)(val / sizeof(void *)); break;
                default: break;
            }
        }
        if (!mod->num_dynsym && mod->hash) mod->num_dynsym = mod->hash[1];
        for (uint32_t i = 0; i < mod->num_dynamic; i++) {
            if (mod->dynamic[i].d_tag == DT_SONAME && mod->dynstr) {
                mod->soname = mod->dynstr + mod->dynamic[i].d_un.d_ptr;
                break;
            }
        }
    }
    if (!mod->soname) mod->soname = mod->name_buf;

    if (!mod->dynamic || !mod->dynstr || !mod->dynsym) {
        LOGE("so_file_load: missing dynamic tables in %s", mod->name_buf);
        return -6;
    }

    if (!g_head) g_head = g_tail = mod;
    else { g_tail->next = mod; g_tail = mod; }

    LOGI("Loaded %s @ 0x%08x (span=%u KB, syms=%u, reldyn=%u, relplt=%u, init=%u)",
         mod->soname, (unsigned)mod->load_addr, (unsigned)(img_span / 1024),
         mod->num_dynsym, mod->num_reldyn, mod->num_relplt, mod->num_init_array);
    return 0;
}

int so_relocate(const so_module *mod) {
    uint32_t total = mod->num_reldyn + mod->num_relplt;
    for (uint32_t i = 0; i < total; i++) {
        const Elf32_Rel *rel = (i < mod->num_reldyn) ? &mod->reldyn[i] : &mod->relplt[i - mod->num_reldyn];
        const Elf32_Sym *sym = &mod->dynsym[ELF32_R_SYM(rel->r_info)];
        uintptr_t *ptr = (uintptr_t *)(mod->load_addr + rel->r_offset);
        int type = ELF32_R_TYPE(rel->r_info);
        switch (type) {
            case R_ARM_ABS32:
                if (sym->st_shndx != SHN_UNDEF) *ptr += mod->load_addr + sym->st_value;
                break;
            case R_ARM_RELATIVE:
                *ptr += mod->load_addr;
                break;
            case R_ARM_GLOB_DAT:
            case R_ARM_JUMP_SLOT:
                if (sym->st_shndx != SHN_UNDEF) *ptr = mod->load_addr + sym->st_value;
                break;
            case R_ARM_NONE:
                break;
            default:
                LOGW("so_relocate(%s): unknown reloc type %d at 0x%x", mod->soname, type, (unsigned)rel->r_offset);
                break;
        }
    }
    return 0;
}

static uintptr_t so_resolve_link(const so_module *mod, const char *symbol) {
    for (uint32_t i = 0; i < mod->num_dynamic; i++) {
        if (mod->dynamic[i].d_tag == DT_NEEDED) {
            const char *needed = mod->dynstr + mod->dynamic[i].d_un.d_ptr;
            for (so_module *curr = g_head; curr; curr = curr->next) {
                if (curr != mod && curr->soname && strcmp(curr->soname, needed) == 0) {
                    uintptr_t link = so_symbol(curr, symbol);
                    if (link) return link;
                }
            }
        }
    }
    return 0;
}

__attribute__((noreturn)) void reloc_err(uintptr_t got0) {
    for (so_module *curr = g_head; curr; curr = curr->next) {
        if (got0 >= curr->reserve_base && got0 < curr->reserve_base + curr->reserve_size) {
            uint32_t total = curr->num_reldyn + curr->num_relplt;
            for (uint32_t i = 0; i < total; i++) {
                const Elf32_Rel *rel = (i < curr->num_reldyn) ? &curr->reldyn[i] : &curr->relplt[i - curr->num_reldyn];
                const Elf32_Sym *sym = &curr->dynsym[ELF32_R_SYM(rel->r_info)];
                uintptr_t ptr = curr->load_addr + rel->r_offset;
                if (ELF32_R_TYPE(rel->r_info) == R_ARM_JUMP_SLOT && got0 == ptr) {
                    LOGE("FATAL: called unresolved symbol \"%s\" in %s (got=0x%08x)",
                         curr->dynstr + sym->st_name, curr->soname, (unsigned)got0);
                    bs_log_flush();
                    sceClibAbort();
                    __builtin_unreachable();
                }
            }
        }
    }
    LOGE("FATAL: called unknown unresolved symbol (got=0x%08x)", (unsigned)got0);
    bs_log_flush();
    sceClibAbort();
    __builtin_unreachable();
}

__attribute__((naked)) static void plt0_stub(void) {
    __asm__ volatile(
        "mov r0, r12\n"
        "b reloc_err\n"
    );
}

int so_resolve(const so_module *mod, const so_default_dynlib *default_dynlib,
               int size_default_dynlib, int default_dynlib_only) {
    int n_default = size_default_dynlib / (int)sizeof(so_default_dynlib);
    uint32_t total = mod->num_reldyn + mod->num_relplt;
    int unresolved = 0;

    for (uint32_t i = 0; i < total; i++) {
        const Elf32_Rel *rel = (i < mod->num_reldyn) ? &mod->reldyn[i] : &mod->relplt[i - mod->num_reldyn];
        const Elf32_Sym *sym = &mod->dynsym[ELF32_R_SYM(rel->r_info)];
        uintptr_t *ptr = (uintptr_t *)(mod->load_addr + rel->r_offset);
        int type = ELF32_R_TYPE(rel->r_info);

        if (type != R_ARM_ABS32 && type != R_ARM_GLOB_DAT && type != R_ARM_JUMP_SLOT) continue;
        if (sym->st_shndx != SHN_UNDEF) continue;

        const char *name = mod->dynstr + sym->st_name;
        int resolved = 0;

        /* Check default_dynlib overrides FIRST for explicit hooks (e.g., mono_jit_init_version) */
        for (int j = 0; j < n_default; j++) {
            if (strcmp(name, default_dynlib[j].symbol) == 0) {
                if (type == R_ARM_ABS32) *ptr += default_dynlib[j].func;
                else *ptr = default_dynlib[j].func;
                resolved = 1;
                break;
            }
        }

        if (!resolved && !default_dynlib_only) {
            uintptr_t link = so_resolve_link(mod, name);
            if (link) {
                if (type == R_ARM_ABS32) *ptr += link;
                else *ptr = link;
                resolved = 1;
            }
        }

        if (!resolved) {
            void *glp = vglGetProcAddress(name);
            if (glp) {
                *ptr = (uintptr_t)glp;
                resolved = 1;
            }
        }

        if (!resolved) {
            unresolved++;
            if (type == R_ARM_JUMP_SLOT) {
                LOGW("Unresolved JUMP_SLOT in %s: %s", mod->soname, name);
                *ptr = (uintptr_t)&plt0_stub;
            } else if (ELF32_ST_BIND(sym->st_info) == STB_WEAK) {
                *ptr = 0;
            } else {
                LOGW("Unresolved DATA/ABS in %s: %s (type=%d)", mod->soname, name, type);
            }
        }
    }

    LOGI("so_resolve(%s): done (unresolved=%d)", mod->soname, unresolved);
    return unresolved;
}

void so_initialize(const so_module *mod) {
    LOGI("so_initialize(%s): running %u ctors", mod->soname, mod->num_init_array);
    for (uint32_t i = 0; i < mod->num_init_array; i++) {
        uintptr_t fn = (uintptr_t)mod->init_array[i];
        if (fn && fn != (uintptr_t)-1) {
            mod->init_array[i]();
        }
    }
}

uintptr_t so_symbol(const so_module *mod, const char *symbol) {
    if (!mod || !symbol) return 0;
    if (mod->hash) {
        uint32_t nbucket = mod->hash[0];
        const uint32_t *bucket = &mod->hash[2];
        const uint32_t *chain = &bucket[nbucket];
        uint32_t h = elf_hash(symbol);
        for (uint32_t i = bucket[h % nbucket]; i != 0; i = chain[i]) {
            if (strcmp(mod->dynstr + mod->dynsym[i].st_name, symbol) == 0) {
                if (mod->dynsym[i].st_shndx == SHN_UNDEF) return 0;
                return mod->load_addr + mod->dynsym[i].st_value;
            }
        }
        return 0;
    }
    for (uint32_t i = 0; i < mod->num_dynsym; i++) {
        if (mod->dynsym[i].st_shndx != SHN_UNDEF &&
            strcmp(mod->dynstr + mod->dynsym[i].st_name, symbol) == 0) {
            return mod->load_addr + mod->dynsym[i].st_value;
        }
    }
    return 0;
}

so_module *so_find_module(const char *name) {
    if (!name) return NULL;
    const char *base = strrchr(name, '/');
    const char *needle = base ? base + 1 : name;
    for (so_module *curr = g_head; curr; curr = curr->next) {
        if (curr->soname && strcmp(curr->soname, needle) == 0) return curr;
        if (strcmp(curr->name_buf, needle) == 0) return curr;
    }
    return NULL;
}

so_module *so_find_module_by_addr(uintptr_t addr) {
    for (so_module *curr = g_head; curr; curr = curr->next) {
        if (addr >= curr->reserve_base && addr < curr->reserve_base + curr->reserve_size) {
            return curr;
        }
    }
    return NULL;
}

/* --------------------------------------------------------------------------
 * P001-P047: Linux ARM kuser helper replacements for libunity.so
 * -------------------------------------------------------------------------- */
__attribute__((naked, target("arm"))) static void bs_kuser_memory_barrier(void) {
    __asm__ volatile(
        "dmb ish\n"
        "bx  lr\n"
    );
}

__attribute__((naked, target("arm"))) static void bs_kuser_cmpxchg(void) {
    __asm__ volatile(
        "dmb   ish\n"
        "1:\n"
        "ldrex r3, [r2]\n"
        "cmp   r3, r0\n"
        "bne   2f\n"
        "strex r3, r1, [r2]\n"
        "teq   r3, #0\n"
        "bne   1b\n"
        "dmb   ish\n"
        "mov   r0, #0\n"
        "cmp   r0, #0\n"
        "bx    lr\n"
        "2:\n"
        "clrex\n"
        "mov   r0, #1\n"
        "cmp   r0, #2\n"
        "bx    lr\n"
    );
}

static int patch_u32_checked(uintptr_t addr, uint32_t expected, uint32_t replacement, const char *label) {
    uint32_t *p = (uint32_t *)addr;
    if (*p != expected) {
        LOGE("[PATCH] %s preimage mismatch @ 0x%08x: got 0x%08x expected 0x%08x",
             label, (unsigned)addr, (unsigned)*p, (unsigned)expected);
        return -1;
    }
    *p = replacement;
    return 0;
}

int so_apply_kuser_patches_unity(const so_module *mod) {
    if (!mod || !mod->load_addr) return -1;

    static const uint32_t k_dmb_vas[4] = {
        0x005f2c4cu, 0x005f2d5cu, 0x005f2d7cu, 0x005f2d9cu
    };
    static const uint32_t k_cmpxchg_vas[43] = {
        0x005f1eecu, 0x005f1f24u, 0x005f1f5cu, 0x005f1f94u, 0x005f1fccu,
        0x005f2004u, 0x005f2068u, 0x005f20ccu, 0x005f2130u, 0x005f2194u,
        0x005f21f8u, 0x005f225cu, 0x005f22b8u, 0x005f2314u, 0x005f2370u,
        0x005f23ccu, 0x005f2428u, 0x005f2484u, 0x005f24bcu, 0x005f24f4u,
        0x005f252cu, 0x005f2564u, 0x005f259cu, 0x005f25d4u, 0x005f2640u,
        0x005f26acu, 0x005f2718u, 0x005f2784u, 0x005f27f0u, 0x005f285cu,
        0x005f28c0u, 0x005f2924u, 0x005f2988u, 0x005f29ecu, 0x005f2a50u,
        0x005f2ab4u, 0x005f2af8u, 0x005f2b68u, 0x005f2bd0u, 0x005f2bfcu,
        0x005f2c84u, 0x005f2ce4u, 0x005f2d3cu
    };

    int failed = 0;
    uint32_t dst_dmb = (uint32_t)(uintptr_t)&bs_kuser_memory_barrier;
    uint32_t dst_cas = (uint32_t)(uintptr_t)&bs_kuser_cmpxchg;

    for (size_t i = 0; i < sizeof(k_dmb_vas) / sizeof(k_dmb_vas[0]); i++) {
        if (patch_u32_checked(mod->load_addr + k_dmb_vas[i], 0xffff0fa0u, dst_dmb, "unity:kuser_dmb") < 0)
            failed++;
    }
    for (size_t i = 0; i < sizeof(k_cmpxchg_vas) / sizeof(k_cmpxchg_vas[0]); i++) {
        if (patch_u32_checked(mod->load_addr + k_cmpxchg_vas[i], 0xffff0fc0u, dst_cas, "unity:kuser_cmpxchg") < 0)
            failed++;
    }
    so_flush_caches(mod);
    LOGI("[PATCH] libunity.so kuser helpers: 4/4 dmb + 43/43 cmpxchg patched (failed=%d)", failed);
    return failed;
}

/* --------------------------------------------------------------------------
 * P048: libmono.so mono_arch_flush_icache (0x00117980, replaces raw svc #0)
 * P051-P064: libmono.so 14 deprecated ARMv6 CP15DMB (mcr p15,0,r3,c7,c10,5 =
 *            0xee073fba) -> ARMv7 native dmb ish (0xf57ff05b)
 * -------------------------------------------------------------------------- */
int so_apply_mono_patches(const so_module *mod) {
    if (!mod || !mod->load_addr) return -1;
    uintptr_t flush_fn = mod->load_addr + 0x00117980u;
    uint32_t pre = *(const uint32_t *)flush_fn;
    if (pre != 0xe92d0890u) {
        LOGE("[PATCH] libmono.so mono_arch_flush_icache preimage mismatch @ 0x%08x: 0x%08x (exp 0xe92d0890)",
             (unsigned)flush_fn, (unsigned)pre);
        return -1;
    }
    hook_addr(flush_fn, (uintptr_t)&bs_mono_flush_icache);
    LOGI("[PATCH] P048 libmono.so mono_arch_flush_icache @ +0x117980 -> bs_mono_flush_icache (%p)",
         (void *)&bs_mono_flush_icache);

    static const uint32_t k_cp15dmb_vas[14] = {
        0x002c9358u, 0x002cc490u, 0x002ce244u, 0x002d0474u, 0x002d05c8u,
        0x002d1e28u, 0x002d2d0cu, 0x002d6f8cu, 0x002d837cu, 0x002da51cu,
        0x002dab60u, 0x002dcd6cu, 0x002deb6cu, 0x002e0528u
    };
    int failed = 0;
    for (size_t i = 0; i < sizeof(k_cp15dmb_vas) / sizeof(k_cp15dmb_vas[0]); i++) {
        if (patch_u32_checked(mod->load_addr + k_cp15dmb_vas[i], 0xee073fbau, 0xf57ff05bu, "mono:cp15dmb->dmb_ish") < 0)
            failed++;
    }
    so_flush_caches(mod);
    LOGI("[PATCH] P051-P064 libmono.so CP15DMB -> dmb ish: 14/14 patched (failed=%d)", failed);
    return failed ? -1 : 0;
}
