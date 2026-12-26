/* Rebinding symbol pointer slots of a loaded image (liba7 and the GL engine): nothing else is patched. */
#ifndef A7_REBIND_H
#define A7_REBIND_H
#include <string.h>
#include <stdint.h>
#include <mach/mach.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>

struct a7_image {
    const struct mach_header_64 *mh;
    intptr_t slide;
    const struct symtab_command *symtab;
    const struct dysymtab_command *dysym;
    uintptr_t linkedit;                    /* address of file offset 0 of __LINKEDIT's file */
};

static inline int a7_parse(const struct mach_header *h, intptr_t slide, struct a7_image *im)
{
    memset(im, 0, sizeof(*im));
    if (!h || h->magic != MH_MAGIC_64) return 0;
    im->mh = (const void *)h; im->slide = slide;
    const uint8_t *p = (const uint8_t *)(im->mh + 1);
    for (uint32_t i = 0; i < im->mh->ncmds; i++) {
        const struct load_command *c = (const void *)p;
        if (c->cmd == LC_SYMTAB) im->symtab = (const void *)c;
        else if (c->cmd == LC_DYSYMTAB) im->dysym = (const void *)c;
        else if (c->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *s = (const void *)c;
            if (!strcmp(s->segname, "__LINKEDIT")) im->linkedit = (uintptr_t)(s->vmaddr - s->fileoff + slide);
        }
        p += c->cmdsize;
    }
    return 1;
}

/* an exported symbol of an image, from its symbol table */
static inline void *a7_lookup(const struct a7_image *im, const char *name)
{
    if (!im->symtab || !im->linkedit) return NULL;
    const struct nlist_64 *nl = (const void *)(im->linkedit + im->symtab->symoff);
    const char *str = (const char *)(im->linkedit + im->symtab->stroff);
    for (uint32_t i = 0; i < im->symtab->nsyms; i++)
        if ((nl[i].n_type & N_TYPE) == N_SECT && (nl[i].n_type & N_EXT) && !strcmp(str + nl[i].n_un.n_strx, name))
            return (void *)(uintptr_t)(nl[i].n_value + im->slide);
    return NULL;
}

struct a7_swap { const char *name; const void *orig; void *repl; };

static inline void a7_write_slot(void **slot, void *value)
{
    vm_address_t a = (vm_address_t)slot;
    vm_size_t len = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t obj = 0;
    if (vm_region_64(mach_task_self(), &a, &len, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &cnt, &obj) ||
        !(info.protection & VM_PROT_WRITE)) {
        kern_return_t kr = vm_protect(mach_task_self(), (vm_address_t)slot, sizeof(*slot), 0,
                                      VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
        if (kr) return;
    }
    __atomic_store_n(slot, value, __ATOMIC_RELEASE);
}

static inline void a7_rebind(const struct a7_image *im, const struct a7_swap *sw, unsigned n)
{
    const uint8_t *p = (const uint8_t *)(im->mh + 1);
    for (uint32_t i = 0; i < im->mh->ncmds; i++) {
        const struct load_command *c = (const void *)p;
        p += c->cmdsize;
        if (c->cmd != LC_SEGMENT_64) continue;
        const struct segment_command_64 *sg = (const void *)c;
        if (strncmp(sg->segname, "__DATA", 6)) continue;
        const struct section_64 *s = (const void *)(sg + 1);
        for (uint32_t j = 0; j < sg->nsects; j++, s++) {
            uint32_t t = s->flags & SECTION_TYPE;
            if (t != S_LAZY_SYMBOL_POINTERS && t != S_NON_LAZY_SYMBOL_POINTERS) continue;
            void **slot = (void **)(uintptr_t)(s->addr + im->slide);
            const uint32_t *ind = im->dysym && im->linkedit
                ? (const uint32_t *)(im->linkedit + im->dysym->indirectsymoff) + s->reserved1 : NULL;
            for (uint64_t k = 0; k < s->size / 8; k++) {
                const char *name = NULL;
                if (ind && im->symtab) {
                    uint32_t x = ind[k];
                    if (!(x & (INDIRECT_SYMBOL_LOCAL | INDIRECT_SYMBOL_ABS)) && x < im->symtab->nsyms) {
                        const struct nlist_64 *nl = (const void *)(im->linkedit + im->symtab->symoff);
                        name = (const char *)(im->linkedit + im->symtab->stroff) + nl[x].n_un.n_strx;
                    }
                }
                for (unsigned q = 0; q < n; q++) {
                    if (slot[k] == sw[q].repl) break;
                    if ((sw[q].orig && slot[k] == sw[q].orig) || (name && !strcmp(name, sw[q].name))) {
                        a7_write_slot(&slot[k], sw[q].repl);
                        break;
                    }
                }
            }
        }
    }
}

static inline int a7_ends(const char *s, const char *tail)
{
    size_t a = strlen(s), b = strlen(tail);
    return a >= b && !strcmp(s + a - b, tail);
}
#endif
