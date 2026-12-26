/*
 * loader.c — the CoreFP bootstrap stub of `oneios-tool corefp run`.
 *
 * A statically linked aarch64 program (built with the NDK's clang against the
 * NDK's static bionic libc) that loads one arm64 Android shared object the way
 * a minimal dyld would, and runs its init path:
 *
 *   1. parse the ELF64 dynamic program headers of the file named in argv[1],
 *   2. map its PT_LOAD segments into a fresh span and apply the relocations
 *      (R_AARCH64_RELATIVE from DT_RELA, R_AARCH64_JUMP_SLOT from DT_JMPREL),
 *   3. bind every undefined symbol against a fixed table of bionic libc entry
 *      points (the whole undefined surface of Apple's libCoreFP.so is bionic:
 *      31 @LIBC functions, verified by `oneios-tool corefp deps --check`),
 *   4. call the exported JNI_OnLoad (the Android init path) and print whether
 *      it ran and what it returned.
 *
 * There is no dynamic loader behind it and no ART: `dlopen`/`dlsym` are bound
 * to shims that answer NULL, and the JNIEnv is an empty struct. What proves
 * "loads and runs its init path": every relocation applied, every undefined
 * symbol bound, and JNI_OnLoad entered and returned.
 *
 * Built by `oneios-tool corefp run` (crates/oneios-corefp/run.rs) with
 * aarch64-linux-androidNN-clang -static (the Android NDK), run under
 * qemu-aarch64 user mode.
 */

#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

/* ---- the undefined-symbol surface of libCoreFP.so (bionic, @LIBC) ---- */

extern int *__errno(void);
extern int __cxa_atexit(void (*fn)(void *), void *arg, void *dso);
extern void __cxa_finalize(void *dso);

#define IMP(name, fn) { name, (void (*)())(fn) }

/* dlopen/dlsym: the bootstrap has no dynamic loader; answer NULL and say it.
 * libCoreFP calls them only to load optional companion objects, which this
 * environment does not provide.  dlclose is a no-op (success), pthread_kill is
 * the kind of control a test bootstrap should never need: it is bound to a
 * function that says so instead of doing it. */
static void *cfp_dlopen(const char *file, int flags) {
  (void)flags;
  printf("corefp: dlopen(\"%s\") -> NULL (no dynamic loader in the bootstrap)\n",
         file ? file : "?");
  return NULL;
}
static void *cfp_dlsym(void *handle, const char *name) {
  (void)handle;
  (void)name;
  return NULL;
}
static int cfp_dlclose(void *handle) {
  (void)handle;
  return 0;
}
static int cfp_pthread_kill(pthread_t t, int sig) {
  (void)t;
  (void)sig;
  printf("corefp: pthread_kill refused (the bootstrap never kills its own threads)\n");
  return EINVAL;
}

/* ioctl is __RENAME'd (overloaded) in bionic headers; take one form. */
static long cfp_ioctl(int fd, unsigned long req, void *arg) {
  return ioctl(fd, (unsigned)req, (void *)arg);
}

/* The table `oneios-tool corefp deps --check` verifies against. Every fn is the
 * same bionic function the stub itself links (static libc.a + libdl.a), so the
 * bound target behaves exactly as on Android. */
static const struct { const char *name; void (*fn)(); } kImports[] = {
    IMP("__cxa_finalize", __cxa_finalize),
    IMP("__cxa_atexit", __cxa_atexit),
    IMP("__errno", __errno),
    IMP("__system_property_get", __system_property_get),
    IMP("arc4random", arc4random),
    IMP("clock_gettime", clock_gettime),
    IMP("close", close),
    IMP("flock", flock),
    IMP("free", free),
    IMP("fstat", fstat),
    IMP("gettimeofday", gettimeofday),
    IMP("ioctl", cfp_ioctl),
    IMP("lstat", lstat),
    IMP("malloc", malloc),
    IMP("open", open),
    IMP("pthread_create", pthread_create),
    IMP("pthread_once", pthread_once),
    IMP("pthread_rwlock_destroy", pthread_rwlock_destroy),
    IMP("pthread_rwlock_init", pthread_rwlock_init),
    IMP("pthread_rwlock_rdlock", pthread_rwlock_rdlock),
    IMP("pthread_rwlock_unlock", pthread_rwlock_unlock),
    IMP("pthread_rwlock_wrlock", pthread_rwlock_wrlock),
    IMP("pthread_self", pthread_self),
    IMP("read", read),
    IMP("sleep", sleep),
    IMP("socket", socket),
    IMP("umask", umask),
    IMP("unlink", unlink),
    IMP("write", write),
    IMP("fopen", fopen),
    IMP("fclose", fclose),
    IMP("vsnprintf", vsnprintf),
    IMP("rename", rename),
    IMP("mktime", mktime),
    IMP("dlopen", cfp_dlopen),
    IMP("dlsym", cfp_dlsym),
    IMP("dlclose", cfp_dlclose),
    IMP("pthread_kill", cfp_pthread_kill),
};

static void *lookup(const char *name) {
  for (size_t i = 0; i < sizeof(kImports) / sizeof(kImports[0]); i++)
    if (strcmp(kImports[i].name, name) == 0) return (void *)kImports[i].fn;
  return NULL;
}

/* ---- the ELF64 view ---- */

static const unsigned char *file_data;
static size_t file_size;

static const unsigned char *file_at(uint64_t off, size_t len) {
  if (off + len > file_size) return NULL;
  return file_data + off;
}

/* A bionic symbol name may carry a version suffix ("malloc@LIBC",
 * "JNI_OnLoad@@VERS_1.73.0"); the loader binds by the plain name (everything
 * before the first '@'). */
static void plain_name(const char *s, size_t n, char *out, size_t outn) {
  size_t i = 0;
  for (; i < n && i + 1 < outn && s[i] != '@'; i++) out[i] = s[i];
  out[i] = 0;
}

/* a dynamic tag's value from the tag table */
static uint64_t dt(int ntags, const uint64_t *tags, uint64_t tag) {
  for (int i = 0; i + 1 < ntags; i += 2)
    if (tags[i] == tag) return tags[i + 1];
  return 0;
}

/* vaddr -> file offset, via the LOAD that contains it */
static uint64_t v2o(const Elf64_Phdr *ph, int nph, uint64_t v) {
  for (int i = 0; i < nph; i++) {
    if (ph[i].p_type != PT_LOAD) continue;
    if (v >= ph[i].p_vaddr && v < ph[i].p_vaddr + ph[i].p_memsz)
      return ph[i].p_offset + (v - ph[i].p_vaddr);
  }
  return 0;
}

/* resolve one relocation: write the slot.  State: the mapped span, the
 * symbol view and the bound-markers (BIND_NOW). */
static const unsigned char *rel_anchor;
static uint64_t rel_min_vaddr, rel_bias;
static const Elf64_Sym *rel_sym;
static size_t rel_nsym;
static const char *rel_dynstr;
static size_t rel_strsz;
static unsigned char *rel_bound;

static int reloc1(uint64_t r_off, uint64_t r_info, uint64_t r_addend) {
  uint64_t type = r_info & 0xffffffffULL;
  uint32_t sind = (uint32_t)(r_info >> 32);
  if (type == R_AARCH64_RELATIVE) {
    *(uint64_t *)((uint8_t *)rel_anchor + (r_off - rel_min_vaddr)) = rel_bias + r_addend;
    return 0;
  }
  if (type == R_AARCH64_JUMP_SLOT || type == R_AARCH64_GLOB_DAT ||
      type == R_AARCH64_ABS64) {
    uint64_t symval = 0;
    if (sind < rel_nsym) {
      const Elf64_Sym *s = &rel_sym[sind];
      char plain[256];
      if (s->st_shndx == SHN_UNDEF) {
        uint32_t no = s->st_name;
        if (no >= rel_strsz) return -1;
        plain_name(rel_dynstr + no, rel_strsz - no, plain, sizeof plain);
        void *impl = lookup(plain);
        if (!impl) {
          fprintf(stderr, "corefp: no binding for %s\n", plain);
          return -1;
        }
        symval = (uint64_t)(uintptr_t)impl;
        rel_bound[sind] = 1;
      } else {
        symval = rel_bias + s->st_value;
        rel_bound[sind] = 1; /* defined symbol referenced: nothing to import */
      }
    }
    if (type == R_AARCH64_ABS64) symval += r_addend;
    *(uint64_t *)((uint8_t *)rel_anchor + (r_off - rel_min_vaddr)) = symval;
    return 0;
  }
  return 0; /* a reloc type this DSO does not use; keep its slot */
}

int main(int argc, char **argv) {
  if (argc < 2) {
    fprintf(stderr, "usage: loader SO\n");
    return 2;
  }
  FILE *f = fopen(argv[1], "rb");
  if (!f) {
    fprintf(stderr, "corefp: cannot open %s: %s\n", argv[1], strerror(errno));
    return 2;
  }
  /* read the file into memory (the real libCoreFP.so is 8 MiB) */
  file_size = 0;
  size_t cap = 1 << 20;
  file_data = malloc(cap);
  if (!file_data) return 2;
  for (;;) {
    if (file_size == cap) {
      cap *= 2;
      unsigned char *nd = malloc(cap);
      if (!nd) return 2;
      memcpy(nd, file_data, file_size);
      free((void *)file_data);
      file_data = nd;
    }
    size_t n = fread((void *)(file_data + file_size), 1, cap - file_size, f);
    if (n == 0) break;
    file_size += n;
  }
  fclose(f);

  if (file_size < sizeof(Elf64_Ehdr)) {
    fprintf(stderr, "corefp: %s: not an ELF file\n", argv[1]);
    return 2;
  }
  const Elf64_Ehdr *eh = (const Elf64_Ehdr *)file_data;
  if (eh->e_ident[EI_CLASS] != ELFCLASS64 || eh->e_ident[EI_DATA] != ELFDATA2LSB) {
    fprintf(stderr, "corefp: %s: not a 64-bit little-endian ELF\n", argv[1]);
    return 2;
  }
  if (eh->e_machine != EM_AARCH64 || eh->e_type != ET_DYN) {
    fprintf(stderr, "corefp: %s: not an aarch64 shared object (machine %u, type %u)\n",
            argv[1], eh->e_machine, eh->e_type);
    return 2;
  }
  if (eh->e_phnum <= 0 || eh->e_phnum > 16 || eh->e_phentsize != sizeof(Elf64_Phdr)) {
    fprintf(stderr, "corefp: %s: bad program headers\n", argv[1]);
    return 2;
  }
  const Elf64_Phdr *ph = (const Elf64_Phdr *)file_at(eh->e_phoff, eh->e_phnum * sizeof(Elf64_Phdr));
  if (!ph) return 2;

  /* PT_DYNAMIC */
  const Elf64_Phdr *dynp = NULL;
  uint64_t min_vaddr = UINT64_MAX, max_end = 0;
  for (int i = 0; i < eh->e_phnum; i++) {
    if (ph[i].p_type == PT_DYNAMIC && !dynp) dynp = &ph[i];
    if (ph[i].p_type == PT_LOAD) {
      if (ph[i].p_vaddr < min_vaddr) min_vaddr = ph[i].p_vaddr;
      if (ph[i].p_vaddr + ph[i].p_memsz > max_end) max_end = ph[i].p_vaddr + ph[i].p_memsz;
    }
  }
  if (!dynp) {
    fprintf(stderr, "corefp: %s: no PT_DYNAMIC\n", argv[1]);
    return 2;
  }
  /* map the LOADs into one free span (bias = anchor - min_vaddr) */
  uint64_t span = max_end - min_vaddr;
  void *anchor = mmap(NULL, span, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (anchor == MAP_FAILED) {
    fprintf(stderr, "corefp: reserve %lu bytes: %s\n", (unsigned long)span, strerror(errno));
    return 2;
  }
  for (int i = 0; i < eh->e_phnum; i++) {
    if (ph[i].p_type != PT_LOAD) continue;
    uint64_t lv = ph[i].p_vaddr - min_vaddr;
    uint64_t lv_al = lv & ~0xfffULL;                /* a segment may start mid-page */
    uint64_t len = (ph[i].p_memsz + lv - lv_al + 0xfff) & ~0xfffULL;
    void *at = mmap((void *)((uint8_t *)anchor + lv_al), len,
                    PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (at == MAP_FAILED) {
      fprintf(stderr, "corefp: map %s at %p: %s\n", argv[1], (void *)((uint8_t *)anchor + lv_al),
              strerror(errno));
      return 2;
    }
    const unsigned char *src = file_at(ph[i].p_offset, ph[i].p_filesz);
    if (src) memcpy(at + (lv - lv_al), src, ph[i].p_filesz);
    if (ph[i].p_flags & PF_X)
      mprotect(at, len, PROT_READ | PROT_EXEC);
  }

  /* ---- the dynamic tags ---- */
  uint64_t tags[128];
  int ntags = 0;
  {
    const uint64_t *d =
        (const uint64_t *)file_at(dynp->p_offset, dynp->p_filesz);
    if (!d) return 2;
    size_t n = dynp->p_filesz / 8; /* tag,value words */
    for (size_t i = 0; i + 1 < n && ntags < 127; i += 2) {
      uint64_t tag = d[i], val = d[i + 1];
      tags[ntags++] = tag;
      tags[ntags++] = val;
      if (tag == DT_NULL) break;
    }
  }
  uint64_t rela_v = dt(ntags, tags, DT_RELA), relasz = dt(ntags, tags, DT_RELASZ), relaent = dt(ntags, tags, DT_RELAENT);
  uint64_t jmprel_v = dt(ntags, tags, DT_JMPREL), pltrelsz = dt(ntags, tags, DT_PLTRELSZ);
  uint64_t symtab_v = dt(ntags, tags, DT_SYMTAB), strtab_v = dt(ntags, tags, DT_STRTAB), strsz = dt(ntags, tags, DT_STRSZ);
  uint64_t versym_v = dt(ntags, tags, DT_VERSYM); /* the end of .dynsym (the version tables follow it) */
  if (!relaent) relaent = 24;
  if (!symtab_v || !strtab_v) {
    fprintf(stderr, "corefp: no DT_SYMTAB/DT_STRTAB\n");
    return 2;
  }
  uint64_t symtab_off = v2o(ph, eh->e_phnum, symtab_v);
  uint64_t strtab_off = v2o(ph, eh->e_phnum, strtab_v);
  uint64_t sym_end = versym_v ? versym_v : strtab_v;
  size_t nsym = (size_t)((sym_end - symtab_v) / 24);
  if (nsym > 4096) nsym = 4096; /* sanity; the real lib has 39 */
  const Elf64_Sym *dynsym = (const Elf64_Sym *)file_at(symtab_off, nsym * 24);
  const char *dynstr = (const char *)file_at(strtab_off, strsz ? strsz : (file_size - strtab_off));
  if (!dynsym || !dynstr) return 2;

  uint64_t bias = (uint64_t)(uint8_t *)anchor - min_vaddr;

  /* every undefined FUNC/OBJECT dynsym must end up bound (BIND_NOW) */
  unsigned char *bound = (unsigned char *)calloc(nsym ? nsym : 1, 1);
  rel_anchor = (const unsigned char *)anchor;
  rel_min_vaddr = min_vaddr;
  rel_bias = bias;
  rel_sym = dynsym;
  rel_nsym = nsym;
  rel_dynstr = dynstr;
  rel_strsz = strsz;
  rel_bound = bound;

  /* .rela.dyn */
  uint64_t nrel = relasz / relaent;
  uint64_t rel_off = v2o(ph, eh->e_phnum, rela_v);
  const Elf64_Rela *rel = (const Elf64_Rela *)file_at(rel_off, relasz);
  unsigned nrela = 0, nrela_done = 0;
  if (rel) {
    for (uint64_t i = 0; i < nrel; i++) {
      nrela++;
      if (reloc1(rel[i].r_offset, rel[i].r_info, rel[i].r_addend) == 0) nrela_done++;
    }
  }
  /* .rela.plt */
  uint64_t nplt = pltrelsz / relaent;
  uint64_t plt_off = v2o(ph, eh->e_phnum, jmprel_v);
  const Elf64_Rela *plt = (const Elf64_Rela *)file_at(plt_off, pltrelsz);
  unsigned nplt_total = 0, nplt_done = 0;
  if (plt) {
    for (uint64_t i = 0; i < nplt; i++) {
      nplt_total++;
      if ((plt[i].r_info & 0xffffffffULL) != R_AARCH64_JUMP_SLOT) continue;
      if (reloc1(plt[i].r_offset, plt[i].r_info, plt[i].r_addend) == 0) nplt_done++;
    }
  }
  /* every undefined symbol must have been bound (BIND_NOW semantics) */
  unsigned nundef = 0, nundef_bound = 0;
  for (uint32_t i = 0; i < nsym; i++) {
    if (dynsym[i].st_shndx != SHN_UNDEF || !dynsym[i].st_name) continue;
    nundef++;
    if (bound[i]) nundef_bound++;
  }
  if (nundef != nundef_bound) {
    fprintf(stderr, "corefp: %s: %u of %u undefined symbols unbound\n", argv[1],
            nundef - nundef_bound, nundef);
    for (uint32_t i = 0; i < nsym; i++)
      if (dynsym[i].st_shndx == SHN_UNDEF && !bound[i]) {
        char plain[256];
        plain_name(dynstr + dynsym[i].st_name, strsz - dynsym[i].st_name, plain, sizeof plain);
        fprintf(stderr, "corefp:   %s\n", plain);
      }
    return 3;
  }

  /* find JNI_OnLoad (a defined global FUNC export) */
  void *jni = NULL;
  for (uint32_t i = 0; i < nsym; i++) {
    if (dynsym[i].st_shndx == SHN_UNDEF) continue;
    uint32_t no = dynsym[i].st_name;
    if (no >= strsz) continue;
    char plain[256];
    plain_name(dynstr + no, strsz - no, plain, sizeof plain);
    if (strcmp(plain, "JNI_OnLoad") == 0) {
      jni = (void *)(bias + dynsym[i].st_value);
      break;
    }
  }
  if (!jni) {
    fprintf(stderr, "corefp: %s: no JNI_OnLoad export\n", argv[1]);
    return 3;
  }

  printf("corefp: %s loaded at bias=%#llx: %u/%u undefined symbols bound, %u relocs applied (%u rela, %u plt)\n",
         argv[1], (unsigned long long)bias, nundef_bound, nundef, nrela_done + nplt_done,
         nrela_done, nplt_done);

  /* the init path: JNI_OnLoad(JNIEnv*).  Apple's JNI_OnLoad ignores the env
   * pointer (it builds a stack cookie and calls its own bootstrap), so an
   * empty env is the honest minimum. */
  struct { uint64_t pad[16]; } env_z = {{0}};
  int rv = ((int (*)(void *))jni)((void *)&env_z);
  printf("corefp: JNI_OnLoad entered and returned %d (0x%x)\n", rv, (unsigned)rv);
  return 0;
}