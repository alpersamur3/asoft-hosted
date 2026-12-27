// SPDX-License-Identifier: MIT
// KGSL imports of guest pages by address (IOCTL_KGSL_GPUOBJ_IMPORT, KGSL_USER_MEM_TYPE_ADDR), the way that works on every kernel.
//
// The guest's RAM is a memfd that stays open in this process. KGSL of msm-5.4 and older (kgsl_setup_dmabuf_useraddr) looks the
// VMA's file up in the CALLING thread's descriptor table and, when it finds a descriptor, calls dma_buf_get() on it: a memfd is no
// dma-buf, so the import fails with EINVAL. With no descriptor for that file it returns -ENODEV and KGSL pins the pages the
// ordinary way. msm-5.10 and newer check the VMA's file for being a dma-buf instead, so there the descriptor does no harm.
//
// So an import that the kernel refuses with EINVAL is repeated from a helper thread that unshare(CLONE_FILES)'d, closed every
// descriptor but its own KGSL one and imports from there (the same route Turnip's host-pointer import takes for iOS 26,
// turnip-kgsl-import-thread.diff). KGSL's objects belong to the process (its tgid), so the object id is good on every descriptor
// of the renderer. Every address import of the renderer goes through xh_kgsl_import_ioctl (drm2kgsl/patches/0017).
//
//   ASOFT_KGSL_IMPORT=auto     (default) direct first; the first EINVAL / ENODEV moves every later import to the thread, one log line
//   ASOFT_KGSL_IMPORT=direct   never the thread (what the engine did before)
//   ASOFT_KGSL_IMPORT=thread   always the thread (for trying the route on a kernel that does not need it)
#ifndef XNUHOST_KGSL_IMPORT_H
#define XNUHOST_KGSL_IMPORT_H
#include <stddef.h>

// ioctl(fd, request, arg) for an import: direct, or in the thread (above). 0, or -1 with errno of the failure that matters (the direct
// one when both fail).
int xh_kgsl_import_ioctl(int fd, unsigned long request, void *arg);

// Where the thread opens its own KGSL descriptor (default: $ASOFT_KGSL_NODE, else /dev/kgsl-3d0). Call before the first import.
void xh_kgsl_import_set_node(const char *node);
// One-line messages of the module (a log sink); NULL = silent. Called from any thread, never with a lock of the module held.
void xh_kgsl_import_set_log(void (*sink)(const char *line));
// The thread's set-up: `keep` is a descriptor it keeps open (the engine's log; a regular file, so no import refusal), `init` runs
// in it once its own KGSL descriptor is open (the engine opens its fault signals there). Before the first import; -1 / NULL: none.
void xh_kgsl_import_set_thread_hooks(int keep, void (*init)(void));

// "auto", "direct" or "thread": the mode in force.
const char *xh_kgsl_import_mode_name(void);
// What the imports go through now: "direct", "thread", or "direct" until one has been refused in auto mode.
const char *xh_kgsl_import_route(void);

// The probe the engine's --selftest runs: opens `node`, maps a memfd (its descriptor kept open, as the RAM's is) and tries one
// import of it directly and one from the thread, freeing what it made. `out` gets the parseable text
//   "variant=direct|thread|none|absent direct=ok|<ERRNO> thread=ok|<ERRNO> [node=...] [note=...]"
// (variant: direct when the plain import works, else thread when the thread's does, none when neither; absent: no KGSL node to open).
// Returns 0 for direct or thread, 1 for none, 2 for absent. Does not look at ASOFT_KGSL_IMPORT. Start no other KGSL work meanwhile.
int xh_kgsl_import_probe(const char *node, char *out, size_t size);

#endif
