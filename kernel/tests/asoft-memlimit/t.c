#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#define MAXCOMLEN 16
typedef int pid_t;
typedef struct proc *proc_t;
static int proc_getpid(proc_t p) { (void)p; return 42; }
static int boot_arg_present; static char boot_arg_text[400];
static int PE_parse_boot_argn(const char *n, void *buf, int len) { (void)n; if (!boot_arg_present) return 0; strncpy(buf, boot_arg_text, len); return 1; }
#include "region.c"
#include "raise.c"
static void show(const char *arg) {
  asoft_memlimit_entry_t e[ASOFT_MEMLIMIT_ENTRIES]; memset(e, 0, sizeof e);
  unsigned n = asoft_memlimit_parse(arg, e, ASOFT_MEMLIMIT_ENTRIES);
  printf("<%s> -> %u:", arg, n); for (unsigned i = 0; i < n; i++) printf(" %s=%d", e[i].name, e[i].mb); printf("\n");
}
static void raise_t(int32_t v, int32_t mb) { int32_t l = v; asoft_memlimit_raise(0, "backboardd", "active", &l, mb); printf("limit %d floor %d -> %d\n", v, mb, l); }
int main(void) {
  show("backboardd:900"); show("backboardd:900,ClockFace:400"); show(""); show("x"); show("a:"); show(":5"); show("a:b"); show("a:0");
  show("a:65536"); show("a:65537"); show("a:99999999999999999999"); show("averyveryverylongprocessname:5"); show("a:5,,b:6"); show("a:5,bad,b:6");
  show("a:1,b:2,c:3,d:4,e:5,f:6,g:7,h:8,i:9");
  char big[260]; memset(big, 'z', 259); big[259] = 0; show(big);
  raise_t(300, 900); raise_t(1000, 900); raise_t(900, 900); raise_t(-1, 900); raise_t(0, 900); raise_t(1, 900);
  return 0;
}
