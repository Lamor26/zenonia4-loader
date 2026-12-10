// Loads the game's arm64 Android shared object into memory and links it.
#define _GNU_SOURCE
#include "z4.h"
#include <elf.h>
#include <link.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

struct so_module {
    uint8_t *base; size_t span;
    const Elf64_Phdr *phdr; int phnum;
    const Elf64_Sym *symtab; const char *strtab; const uint32_t *hash;
    Elf64_Addr init_array; size_t init_count;
};

static so_module *g_mod;

static size_t page_up(size_t v) { return (v + 0xffff) & ~(size_t)0xffff; }

static void relocate(so_module *m, const Elf64_Rela *r, size_t count) {
    for (size_t i = 0; i < count; i++, r++) {
        uint64_t *where = (uint64_t *)(m->base + r->r_offset);
        uint32_t type = ELF64_R_TYPE(r->r_info), si = ELF64_R_SYM(r->r_info);
        uint64_t s = 0;
        if (si) {
            const Elf64_Sym *sym = &m->symtab[si];
            const char *name = m->strtab + sym->st_name;
            if (sym->st_shndx != SHN_UNDEF) s = (uint64_t)(m->base + sym->st_value);
            else {
                s = (uint64_t)so_resolve_import(name);
                if (!s) { LOGF("elf: unresolved import %s", name); exit(1); }
            }
        }
        switch (type) {
        case R_AARCH64_RELATIVE: *where = (uint64_t)m->base + r->r_addend; break;
        case R_AARCH64_GLOB_DAT:
        case R_AARCH64_JUMP_SLOT:
        case R_AARCH64_ABS64: *where = s + r->r_addend; break;
        default: LOGF("elf: unsupported relocation %u", type); exit(1);
        }
    }
}

so_module *so_load(const void *image, size_t size) {
    const Elf64_Ehdr *eh = image;
    if (size < sizeof(*eh) || memcmp(eh->e_ident, ELFMAG, SELFMAG) || eh->e_machine != EM_AARCH64) return NULL;
    const Elf64_Phdr *ph = (const Elf64_Phdr *)((const uint8_t *)image + eh->e_phoff);
    size_t span = 0;
    for (int i = 0; i < eh->e_phnum; i++)
        if (ph[i].p_type == PT_LOAD && ph[i].p_vaddr + ph[i].p_memsz > span) span = ph[i].p_vaddr + ph[i].p_memsz;
    so_module *m = calloc(1, sizeof(*m));
    m->span = page_up(span);
    m->base = mmap(NULL, m->span, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m->base == MAP_FAILED) return NULL;
    const Elf64_Dyn *dyn = NULL;
    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type == PT_LOAD) memcpy(m->base + ph[i].p_vaddr, (const uint8_t *)image + ph[i].p_offset, ph[i].p_filesz);
        if (ph[i].p_type == PT_DYNAMIC) dyn = (const Elf64_Dyn *)(m->base + ph[i].p_vaddr);
    }
    m->phdr = (const Elf64_Phdr *)(m->base + eh->e_phoff);
    m->phnum = eh->e_phnum;
    const Elf64_Rela *rela = NULL, *jmprel = NULL; size_t relasz = 0, jmpsz = 0;
    for (const Elf64_Dyn *d = dyn; d && d->d_tag != DT_NULL; d++) {
        switch (d->d_tag) {
        case DT_SYMTAB: m->symtab = (const Elf64_Sym *)(m->base + d->d_un.d_ptr); break;
        case DT_STRTAB: m->strtab = (const char *)(m->base + d->d_un.d_ptr); break;
        case DT_HASH: m->hash = (const uint32_t *)(m->base + d->d_un.d_ptr); break;
        case DT_RELA: rela = (const Elf64_Rela *)(m->base + d->d_un.d_ptr); break;
        case DT_RELASZ: relasz = d->d_un.d_val; break;
        case DT_JMPREL: jmprel = (const Elf64_Rela *)(m->base + d->d_un.d_ptr); break;
        case DT_PLTRELSZ: jmpsz = d->d_un.d_val; break;
        case DT_INIT_ARRAY: m->init_array = d->d_un.d_ptr; break;
        case DT_INIT_ARRAYSZ: m->init_count = d->d_un.d_val / 8; break;
        }
    }
    g_mod = m;
    if (rela) relocate(m, rela, relasz / sizeof(Elf64_Rela));
    if (jmprel) relocate(m, jmprel, jmpsz / sizeof(Elf64_Rela));
    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD) continue;
        uintptr_t a = (uintptr_t)m->base + (ph[i].p_vaddr & ~0xfffUL);
        size_t l = ph[i].p_vaddr + ph[i].p_memsz - (ph[i].p_vaddr & ~0xfffUL);
        int prot = PROT_READ | ((ph[i].p_flags & PF_W) ? PROT_WRITE : 0) | ((ph[i].p_flags & PF_X) ? PROT_EXEC : 0);
        mprotect((void *)a, (l + 0xfff) & ~0xfffUL, prot);
    }
    __builtin___clear_cache((char *)m->base, (char *)m->base + m->span);
    return m;
}

void so_run_init(so_module *m) {
    for (size_t i = 0; i < m->init_count; i++) {
        void (*fn)(void) = *(void (**)(void))(m->base + m->init_array + i * 8);
        if (fn && (uintptr_t)fn != (uintptr_t)-1) fn();
    }
}

static uint32_t elf_hash(const char *s) {
    uint32_t h = 0, g;
    while (*s) { h = (h << 4) + (uint8_t)*s++; if ((g = h & 0xf0000000)) h ^= g >> 24; h &= ~g; }
    return h;
}

void *so_sym(so_module *m, const char *name) {
    uint32_t nb = m->hash[0];
    const uint32_t *bucket = m->hash + 2, *chain = bucket + nb;
    for (uint32_t i = bucket[elf_hash(name) % nb]; i; i = chain[i]) {
        const Elf64_Sym *s = &m->symtab[i];
        if (s->st_shndx != SHN_UNDEF && !strcmp(m->strtab + s->st_name, name)) return m->base + s->st_value;
    }
    return NULL;
}

// The C++ unwinder in the game looks up its own EH frames through dl_iterate_phdr.
int so_dl_iterate_phdr(int (*cb)(struct dl_phdr_info *, size_t, void *), void *data) {
    if (g_mod) {
        struct dl_phdr_info info = { (Elf64_Addr)g_mod->base, "libgameDSO.so", g_mod->phdr, (Elf64_Half)g_mod->phnum };
        int r = cb(&info, sizeof(info), data);
        if (r) return r;
    }
    return dl_iterate_phdr(cb, data);
}
