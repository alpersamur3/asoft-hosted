// SPDX-License-Identifier: MIT
// log.c on the build host: xh_display_power_parse on the guest kernel's real display power lines and on lines that
// must not count, then xh_log_raw handing power lines to xh_console_line_hook (whole lines, after the lock, lines
// split over several calls, the last one of a call), with the log going to a temporary file.
#define _GNU_SOURCE
#include "xnuhost.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failures, checks;
#define CHECK(cond) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static int parse(const char *s) { return xh_display_power_parse(s, strlen(s)); }

static char seen[16][600];
static size_t nseen;
static void hook(const char *line, size_t length)
{
  // the hook may log: the log's lock must be free here
  LOGI("hook got %zu bytes", length);
  if (nseen < 16) { memcpy(seen[nseen], line, length); seen[nseen][length] = 0; nseen++; }
}

static void feed(const char *s) { xh_log_raw(s, strlen(s)); }

int main(void)
{
  // the lines of the S25 runs (2026-11-21, a2 and k1)
  CHECK(parse("request_power_change fId 17 second_external 0 powerstate 1 fdisplaytype 0") == 1);
  CHECK(parse("request_power_change fId 17 second_external 0 powerstate 0 fdisplaytype 0") == 0);
  CHECK(parse("request_power_change fId 17 second_external 0 powerstate 0") == 0);        // cut at the line's end
  // run r4 (2026-11-21): the line's first letter lost where two kernel messages met; more of it lost, or text before it
  CHECK(parse("equest_power_change fId 17 second_external 0 powerstate 1 fdisplaytype 0") == 1);
  CHECK(parse("est_power_change fId 17 second_external 0 powerstate 0 fdisplaytype 0") == 0);
  CHECK(parse("While not abnormal for request_power_change fId 17 second_external 0 powerstate 1 fdisplaytype 0") == 1);
  CHECK(parse("power_change fId 17 second_external 0 powerstate 1") == 1);
  // a foldable's inner panel: the same line with its own id
  CHECK(parse("request_power_change fId 18 second_external 0 powerstate 1 fdisplaytype 0") == 1);
  { const char *in = "request_power_change fId 18 second_external 0 powerstate 1", *cover = "request_power_change fId 17 second_external 0 powerstate 1";
    CHECK(xh_display_power_panel(in, strlen(in)) == 1 && xh_display_power_panel(cover, strlen(cover)) == 0 && xh_display_power_panel("fId 18 ", 7) == 0); }
  CHECK(parse("_change fId 17 second_external 0 powerstate 1") == -1);                     // too little left to be sure
  // not the main display, not a power line, not a state
  CHECK(parse("request_power_change fId 18 second_external 1 powerstate 0 fdisplaytype 1") == -1);
  CHECK(parse("oneios-display: frame 2 blank") == -1);
  CHECK(parse("request_power_change fId 17 second_external 0 powerstate 2 fdisplaytype 0") == -1);
  CHECK(parse("request_power_change fId 17 second_external 0 powerstate 10 fdisplaytype 0") == -1);
  CHECK(parse("request_power_change fId 17 second_external 0") == -1);
  CHECK(parse("request_power_change fId 17 second_external 0 powerstate ") == -1);
  CHECK(parse("powerstate 1 second_external 0") == -1);
  CHECK(xh_display_power_parse("request_power_change fId 17 second_external 0 powerstate 1", 57) == -1);   // cut before the digit
  CHECK(xh_display_power_parse("request_power_change fId 17 second_external 0 powerstate 1", 58) == 1);

  char path[] = "/tmp/test_console_power.XXXXXX";
  int fd = mkstemp(path);
  CHECK(fd >= 0);
  close(fd);
  xh_log_open(path, XH_LOG_INFO);

  // no hook: nothing is handed over
  feed("request_power_change fId 17 second_external 0 powerstate 0 fdisplaytype 0\n");
  CHECK(nseen == 0);

  xh_console_line_hook = hook;
  feed("oneios-display: frame 1 blank\n");
  CHECK(nseen == 0);
  // one line split over three calls, with a carriage return the log drops
  feed("request_power_change fId 17 sec");
  CHECK(nseen == 0);
  feed("ond_external 0 powerstate 0 fd");
  feed("isplaytype 0\r\nnext line without its end");
  CHECK(nseen == 1);
  CHECK(nseen >= 1 && !strcmp(seen[0], "request_power_change fId 17 second_external 0 powerstate 0 fdisplaytype 0"));
  CHECK(nseen >= 1 && xh_display_power_parse(seen[0], strlen(seen[0])) == 0);
  // two power lines in one call: the last one
  feed("\nrequest_power_change fId 17 second_external 0 powerstate 0 fdisplaytype 0\n"
       "request_power_change fId 17 second_external 0 powerstate 1 fdisplaytype 0\n");
  CHECK(nseen == 2);
  CHECK(nseen >= 2 && xh_display_power_parse(seen[1], strlen(seen[1])) == 1);

  // the log has every console line and the hook's own lines (so the hook ran with the lock free)
  FILE *f = fopen(path, "r");
  char buf[8192];
  size_t n = f ? fread(buf, 1, sizeof buf - 1, f) : 0;
  if (f) fclose(f);
  buf[n] = 0;
  CHECK(strstr(buf, "guest     oneios-display: frame 1 blank") != NULL);
  CHECK(strstr(buf, "guest     next line without its end") != NULL);
  char want[64];
  snprintf(want, sizeof want, "hook got %zu bytes", strlen("request_power_change fId 17 second_external 0 powerstate 0 fdisplaytype 0"));
  CHECK(strstr(buf, want) != NULL);
  unlink(path);

  printf("test_console_power: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
