#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <errno.h>
typedef void *vfs_context_t;
static char *strnstr(const char *s, const char *find, size_t n) { size_t m = strlen(find); for (size_t i = 0; i + m <= n && s[i]; i++) if (!strncmp(s + i, find, m)) return (char *)s + i; return 0; }
static const char *arg; static char last_target[200]; static int unlink_err, sym_err, calls;
int PE_parse_boot_argn(const char *n, void *buf, int len) { if (!arg) return 0; strncpy(buf, arg, len - 1); ((char*)buf)[len-1]=0; return 1; }
vfs_context_t vfs_context_current(void) { return 0; }
int oneios_kern_unlink(const char *p, vfs_context_t c) { calls++; return unlink_err; }
int oneios_kern_symlink(const char *t, const char *p, vfs_context_t c) { calls++; strcpy(last_target, t); return sym_err; }
#include "fn.c"
static void run(const char *a, int ue, int se) { arg = a; unlink_err = ue; sym_err = se; calls = 0; last_target[0]=0; printf("[%s] ", a ? a : "(none)"); asoft_timezone(); printf("   calls=%d target=%s\n", calls, last_target); }
int main(void) {
  run(0, 0, 0); run("Europe/Istanbul", 0, 0); run("America/Argentina/Buenos_Aires", 0, 0); run("Etc/GMT+3", ENOENT, 0); run("UTC", 0, 0);
  run("../etc/passwd", 0, 0); run("/abs", 0, 0); run("a//b", 0, 0); run("GMT+03:00", 0, 0); run("Europe/", 0, 0); run("Europe/Istanbul", EBUSY, 0); run("Europe/Istanbul", 0, EEXIST);
  return 0; }
