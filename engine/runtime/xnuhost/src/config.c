// SPDX-License-Identifier: MIT
// Command line, environment and the image set's optional xnuhost.conf.
#include "xnuhost.h"
#include "bridges/port.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

void xh_config_defaults(xh_config *c)
{
  memset(c, 0, sizeof *c);
  c->session_abi = 1;
  strcpy(c->mode, "takeover");
  // One vCPU per core of the host, up to the 8 the phone has (the bridges give them its cluster types).
  long cores = sysconf(_SC_NPROCESSORS_ONLN);
  c->ncpu = cores < 1 ? 1 : cores > XH_MAX_CPUS ? XH_MAX_CPUS : (unsigned)cores;
  c->ram_bytes = 0;                       // ram=auto
  c->ram_percent = -1;
  c->ram_host_floor = -1;
  c->host_mem_log = -1;
  c->gpu_stitch = -1;
  c->gpu_slice_mode = -1;
  c->gpu_blob_cache = c->gpu_blob_cache_mb = -1;
  c->gpu_chunk = c->gpu_chunk_keep = -1;
  c->view_bench = 0;
  strcpy(c->display, "shm");
  strcpy(c->gpu, "auto");
  c->input = true;
  c->input_socket = false;
  c->touch_sleep = true;
  c->tasks = true;
  c->task_uid = -1;
  c->log_level = XH_LOG_INFO;
  c->bridges = -1;
  c->scale_fixup = -1;
  c->render_fast = -1;
  c->touch_boost = -1;
  c->timebase_hz = -1;
  c->setway_skip = -1;
  c->perf_log = c->spin_host = c->spin_task = c->map_defer = c->map_join = c->cpu_pin = -1;
  c->vcpu_uclamp = -1;
  c->thermal_cap_dwell_ms = -1;
  c->map_trim = -1;
  strcpy(c->bluetooth, "auto");
  strcpy(c->wifi, "auto");
  strcpy(c->baseband, "off");
}

uint64_t xh_parse_size(const char *text, bool *ok)
{
  char *end;
  errno = 0;
  uint64_t v = strtoull(text, &end, 0);
  *ok = end != text && errno == 0;
  switch (*end) {
  case 'k': case 'K': v <<= 10; end++; break;
  case 'm': case 'M': v <<= 20; end++; break;
  case 'g': case 'G': v <<= 30; end++; break;
  }
  if (*end) *ok = false;
  return v;
}

static int copy(char *to, size_t size, const char *from)
{
  if (strlen(from) >= size) return -1;
  strcpy(to, from);
  return 0;
}

static int flag(const char *value, bool *out)
{
  if (!strcmp(value, "1") || !strcmp(value, "yes") || !strcmp(value, "true")) { *out = true; return 0; }
  if (!strcmp(value, "0") || !strcmp(value, "no") || !strcmp(value, "false")) { *out = false; return 0; }
  return -1;
}

// A whole decimal number in [lo, hi].
static bool number(const char *value, int lo, int hi, int *out)
{
  char *end;
  long v = strtol(value, &end, 10);
  if (end == value || *end || v < lo || v > hi) return false;
  *out = (int)v;
  return true;
}

// Hex digits in pairs, 1 to `size` bytes (product-id=: the device tree's 20 bytes are 40 digits); empty = none (length 0).
// Nothing is changed for a value that is not that.
static int hex_bytes(const char *value, uint8_t *out, size_t size, unsigned *length)
{
  size_t n = strlen(value);
  if (n % 2 || n / 2 > size) return -1;
  for (size_t i = 0; i < n; i++)
    if (!isxdigit((unsigned char)value[i])) return -1;
  for (size_t i = 0; i < n / 2; i++) {
    char pair[3] = { value[2 * i], value[2 * i + 1], 0 };
    out[i] = (uint8_t)strtoul(pair, NULL, 16);
  }
  *length = (unsigned)(n / 2);
  return 0;
}

int xh_parse_dns(const char *list, uint32_t out[3])
{
  uint32_t found[3] = { 0, 0, 0 };
  unsigned n = 0;
  const char *p = list;
  for (;;) {
    const char *end = strchr(p, ',');
    size_t length = end ? (size_t)(end - p) : strlen(p);
    char text[16];
    struct in_addr a;
    if (n == 3 || length == 0 || length >= sizeof text) return -1;
    memcpy(text, p, length);
    text[length] = 0;
    if (inet_pton(AF_INET, text, &a) != 1 || a.s_addr == 0) return -1;      // dotted quads only: inet_pton takes no shorthand
    found[n++] = ntohl(a.s_addr);
    if (!end) break;
    p = end + 1;
  }
  memcpy(out, found, sizeof found);
  return 0;
}

int xh_config_set(xh_config *c, const char *key, const char *value)
{
  bool ok = true;
  if (!strcmp(key, "session-abi")) c->session_abi = atoi(value);
  else if (!strcmp(key, "mode")) return copy(c->mode, sizeof c->mode, value);
  else if (!strcmp(key, "runtime")) return copy(c->runtime, sizeof c->runtime, value);
  else if (!strcmp(key, "image")) return copy(c->image, sizeof c->image, value);
  else if (!strcmp(key, "data")) return copy(c->data, sizeof c->data, value);
  else if (!strcmp(key, "session")) return copy(c->session, sizeof c->session, value);
  else if (!strcmp(key, "port")) return copy(c->port, sizeof c->port, value);
  else if (!strcmp(key, "kernel")) return copy(c->kernel, sizeof c->kernel, value);
  else if (!strcmp(key, "identity")) return copy(c->identity, sizeof c->identity, value);
  else if (!strcmp(key, "board")) return copy(c->board, sizeof c->board, value);
  else if (!strcmp(key, "serial")) return copy(c->serial, sizeof c->serial, value);
  else if (!strcmp(key, "product-id")) return hex_bytes(value, c->product_id, sizeof c->product_id, &c->product_id_length);
  else if (!strcmp(key, "boot-args")) return copy(c->boot_args, sizeof c->boot_args, value);
  else if (!strcmp(key, "boot-args-add")) return copy(c->boot_args_add, sizeof c->boot_args_add, value);
  else if (!strcmp(key, "display")) return copy(c->display, sizeof c->display, value);
  else if (!strcmp(key, "gpu")) { ok = !strcmp(value, "auto") || !strcmp(value, "3d") || !strcmp(value, "2d"); if (ok) return copy(c->gpu, sizeof c->gpu, value); }
  else if (!strcmp(key, "gpu-pages")) { ok = !strcmp(value, "auto") || !strcmp(value, "udmabuf") || !strcmp(value, "addr"); if (ok) return copy(c->gpu_pages, sizeof c->gpu_pages, value); }
  else if (!strcmp(key, "view-bench")) { ok = number(value, 0, 86400, &c->view_bench); }
  else if (!strcmp(key, "gpu-chunk")) { int v; ok = number(value, 0, 4096, &v) && (v == 0 || (v >= 4 && !(v & (v - 1)))); if (ok) c->gpu_chunk = v; }
  else if (!strcmp(key, "gpu-chunk-keep")) { int v; ok = number(value, 0, 1048576, &v); if (ok) c->gpu_chunk_keep = v; }
  else if (!strcmp(key, "gpu-blob-cache")) { int v; ok = number(value, 0, 1000000, &v); if (ok) c->gpu_blob_cache = v; }
  else if (!strcmp(key, "gpu-blob-cache-mb")) { int v; ok = number(value, 0, 65536, &v); if (ok) c->gpu_blob_cache_mb = v; }
  else if (!strcmp(key, "gpu-slice-mode")) { int v; ok = number(value, 0, 9, &v); if (ok) c->gpu_slice_mode = v; }
  else if (!strcmp(key, "gpu-fence")) { ok = !strcmp(value, "auto") || !strcmp(value, "timestamp") || !strcmp(value, "sync-file"); if (ok) return copy(c->gpu_fence, sizeof c->gpu_fence, value); }
  else if (!strcmp(key, "gpu-stitch")) { int v; ok = number(value, 0, 1000000, &v); if (ok) c->gpu_stitch = v; }
  else if (!strcmp(key, "cpus")) { c->ncpu = (unsigned)atoi(value); ok = c->ncpu >= 1 && c->ncpu <= XH_MAX_CPUS; }
  else if (!strcmp(key, "ram")) {
    c->ram_bytes = strcmp(value, "auto") ? xh_parse_size(value, &ok) : 0;
    ok = ok && (c->ram_bytes || !strcmp(value, "auto"));
    c->ram_given = ok;
  }
  else if (!strcmp(key, "ram-percent")) { ok = number(value, 10, 100, &c->ram_percent); }
  else if (!strcmp(key, "ram-host-floor")) { uint64_t v = xh_parse_size(value, &ok); ok = ok && v < (1ull << 40); if (ok) c->ram_host_floor = (int64_t)v; }
  else if (!strcmp(key, "ram-meminfo")) return copy(c->ram_meminfo, sizeof c->ram_meminfo, value);
  else if (!strcmp(key, "host-mem-log")) { ok = number(value, 0, 86400, &c->host_mem_log); }
  else if (!strcmp(key, "width")) c->width = (unsigned)atoi(value);
  else if (!strcmp(key, "height")) c->height = (unsigned)atoi(value);
  else if (!strcmp(key, "hz")) { c->hz = (unsigned)atoi(value); ok = c->hz == 0 || (c->hz >= 24 && c->hz <= 240); }
  else if (!strcmp(key, "scale")) { c->scale = (unsigned)atoi(value); ok = c->scale == 2 || c->scale == 3; }
  else if (!strcmp(key, "scale-fixup")) { bool on; if (flag(value, &on)) return -1; c->scale_fixup = on; }
  else if (!strcmp(key, "render")) { ok = !strcmp(value, "full") || !strcmp(value, "fast"); if (ok) c->render_fast = !strcmp(value, "fast"); }
  else if (!strcmp(key, "timebase-hz")) { int hz; ok = number(value, 0, 1000000000, &hz); if (ok) c->timebase_hz = hz; }
  else if (!strcmp(key, "text-fixup")) {
    // FILE,OFFSET,ORIGINAL,REPLACEMENT in hex, as UniXNU's [payload] text_fixups (the kernel checks them again)
    size_t n = strlen(value);
    unsigned commas = 0;
    for (size_t i = 0; i < n; i++) commas += value[i] == ',';
    if (commas != 3 || n >= 160 || c->text_fixups_length + n + 1 > sizeof c->text_fixups) return -1;
    memcpy(c->text_fixups + c->text_fixups_length, value, n + 1);
    c->text_fixups_length += (unsigned)n + 1;
  }
  else if (!strcmp(key, "input")) return flag(value, &c->input);
  else if (!strcmp(key, "input-socket")) return flag(value, &c->input_socket);
  else if (!strcmp(key, "input-script")) return copy(c->input_script, sizeof c->input_script, value);
  else if (!strcmp(key, "tasks")) return flag(value, &c->tasks);
  else if (!strcmp(key, "task-uid")) c->task_uid = atoi(value);
  else if (!strcmp(key, "touch-sleep")) return flag(value, &c->touch_sleep);
  else if (!strcmp(key, "touch-boost")) { ok = number(value, 0, 100, &c->touch_boost); }
  else if (!strcmp(key, "bridges")) { bool on; if (flag(value, &on)) return -1; c->bridges = on; }
  else if (!strcmp(key, "clusters")) { ok = strlen(value) <= XH_MAX_CPUS && strspn(value, "EP") == strlen(value); if (ok) strcpy(c->clusters, value); }
  else if (!strcmp(key, "wifi")) { ok = !strcmp(value, "auto") || !strcmp(value, "off") || !strcmp(value, "tap") || !strcmp(value, "sim") || !strcmp(value, "user"); if (ok) { strcpy(c->wifi, value); c->wifi_given = true; } }
  else if (!strcmp(key, "wifi-ssid")) { ok = *value && strlen(value) <= 32; if (ok) strcpy(c->wifi_ssid, value); }
  else if (!strcmp(key, "wifi-dns")) return xh_parse_dns(value, c->wifi_dns);
  else if (!strcmp(key, "audio-helper")) return copy(c->audio_helper, sizeof c->audio_helper, value);
  else if (!strcmp(key, "battery-dir")) return copy(c->battery_dir, sizeof c->battery_dir, value);
  else if (!strcmp(key, "baseband")) { ok = !strcmp(value, "auto") || !strcmp(value, "off") || !strcmp(value, "sim"); if (ok) strcpy(c->baseband, value); }
  else if (!strcmp(key, "baseband-trace")) return copy(c->baseband_trace, sizeof c->baseband_trace, value);
  else if (!strcmp(key, "bluetooth")) { ok = !strcmp(value, "auto") || !strcmp(value, "virtual") || !strcmp(value, "hidl") || !strcmp(value, "sim"); if (ok) strcpy(c->bluetooth, value); }
  else if (!strcmp(key, "legacy-boot-args")) return flag(value, &c->legacy_boot_args);
  else if (!strcmp(key, "setway-skip")) { bool on; if (flag(value, &on)) return -1; c->setway_skip = on; }
  else if (!strcmp(key, "display-fps")) { bool on; if (flag(value, &on)) return -1; c->display_fps = on; }
  else if (!strcmp(key, "frame-gap-probe")) { bool on; if (flag(value, &on)) return -1; c->frame_gap_probe = on; }
  else if (!strcmp(key, "frame-line")) { bool on; if (flag(value, &on)) return -1; c->frame_line = on; }
  else if (!strcmp(key, "perf-log")) { ok = number(value, 0, 86400, &c->perf_log); }
  else if (!strcmp(key, "spin-host")) { ok = number(value, 0, 1000, &c->spin_host); }
  else if (!strcmp(key, "spin-task")) { ok = number(value, 0, 1000, &c->spin_task); }
  else if (!strcmp(key, "cpu-pin")) { if (!strcmp(value, "2")) c->cpu_pin = 2; else { bool on; if (flag(value, &on)) return -1; c->cpu_pin = on; } }
  else if (!strcmp(key, "map-defer")) { bool on; if (flag(value, &on)) return -1; c->map_defer = on; }
  else if (!strcmp(key, "thermal-cap-dwell-ms")) { ok = number(value, 0, 600000, &c->thermal_cap_dwell_ms); }
  else if (!strcmp(key, "map-trim")) { ok = number(value, 0, 86400, &c->map_trim); }
  else if (!strcmp(key, "map-join")) { bool on; if (flag(value, &on)) return -1; c->map_join = on; }
  else if (!strcmp(key, "vcpu-nice")) { ok = number(value, -20, 19, &c->vcpu_nice); }
  else if (!strcmp(key, "vcpu-uclamp")) { ok = number(value, -1, 1024, &c->vcpu_uclamp); }
  else if (!strcmp(key, "log-level")) c->log_level = atoi(value);
  else if (!strcmp(key, "disk") || !strcmp(key, "disk-rw") || !strcmp(key, "data-store")) {
    // disk=FILE (read-only), disk-rw=FILE[,SEED], data-store=FILE[,SEED]
    if (c->ndisk == XH_MAX_DISKS) return -1;
    xh_disk_config *d = &c->disk[c->ndisk];
    memset(d, 0, sizeof *d);
    const char *comma = strchr(value, ',');
    size_t n = comma ? (size_t)(comma - value) : strlen(value);
    if (n == 0 || n >= sizeof d->path) return -1;
    memcpy(d->path, value, n);
    if (comma && copy(d->seed, sizeof d->seed, comma + 1)) return -1;
    d->writable = strcmp(key, "disk") != 0;
    d->data_store = !strcmp(key, "data-store");
    if (comma && !d->writable) return -1;
    c->ndisk++;
  } else return -1;
  return ok ? 0 : -1;
}

int xh_config_file(xh_config *c, const char *path)
{
  FILE *f = fopen(path, "r");
  if (!f) return errno == ENOENT ? 0 : -1;
  char line[1400];
  int rc = 0, number = 0;
  while (fgets(line, sizeof line, f)) {
    number++;
    char *p = line;
    while (isspace((unsigned char)*p)) p++;
    size_t n = strlen(p);
    while (n && isspace((unsigned char)p[n - 1])) p[--n] = 0;
    if (!*p || *p == '#') continue;
    char *eq = strchr(p, '=');
    if (!eq) { rc = -1; break; }
    *eq = 0;
    if (xh_config_set(c, p, eq + 1)) { fprintf(stderr, "xnuhost: %s:%d: bad setting %s\n", path, number, p); rc = -1; break; }
  }
  fclose(f);
  return rc;
}

static void usage(void)
{
  fputs("usage: xnuhost --image DIR [--kernel FILE] [--data DIR] [--session DIR] [--runtime DIR]\n"
        "               [--session-abi 1] [--mode takeover|overlay|bench] [--cpus N] [--ram SIZE|auto]\n"
        "               [--boot-args TEXT] [--display shm|drm|none] [--gpu auto|3d|2d] [--width W --height H]\n"
        "               [--hz N] [--scale 2|3] [--render full|fast] [--port FILE]\n"
        "               [--no-input] [--input-script FILE] [--no-tasks] [--config FILE] [--set KEY=VALUE] [-v]\n"
        "       xnuhost --selftest      checks of this host (trap layer, PAC, memory), no kernel\n"
        "docs/booter.md describes the image set's files, the session files and the exit codes.\n", stderr);
}

int xh_config_args(xh_config *c, int argc, char **argv)
{
  static const struct { const char *env, *key; } envs[] = {
    { "ONEIOS_SESSION_ABI", "session-abi" }, { "ONEIOS_MODE", "mode" }, { "ONEIOS_RUNTIME", "runtime" },
    { "ONEIOS_IMAGE", "image" }, { "ONEIOS_DATA", "data" }, { "ONEIOS_SESSION", "session" }, { "ASOFT_PORT", "port" },
  };
  for (unsigned i = 0; i < sizeof envs / sizeof *envs; i++) {
    const char *v = getenv(envs[i].env);
    if (v && *v && xh_config_set(c, envs[i].key, v)) { fprintf(stderr, "xnuhost: bad %s\n", envs[i].env); return -1; }
  }
  for (int i = 1; i < argc; i++) {
    const char *a = argv[i];
    if (!strcmp(a, "-v")) { c->log_level = XH_LOG_DEBUG; continue; }
    if (!strcmp(a, "--selftest")) { c->selftest = true; continue; }
    if (!strcmp(a, "--no-input")) { c->input = false; continue; }
    if (!strcmp(a, "--no-tasks")) { c->tasks = false; continue; }
    if (!strcmp(a, "-h") || !strcmp(a, "--help")) { usage(); return -1; }
    if (strncmp(a, "--", 2) || i + 1 >= argc) { fprintf(stderr, "xnuhost: unknown or incomplete argument %s\n", a); usage(); return -1; }
    const char *v = argv[++i];
    if (!strcmp(a, "--config")) {
      if (xh_config_file(c, v)) { fprintf(stderr, "xnuhost: cannot use %s\n", v); return -1; }
    } else if (!strcmp(a, "--set")) {
      char pair[1200];
      const char *eq = strchr(v, '=');
      if (!eq || strlen(v) >= sizeof pair) { fprintf(stderr, "xnuhost: --set takes KEY=VALUE\n"); return -1; }
      strcpy(pair, v);
      pair[eq - v] = 0;
      if (xh_config_set(c, pair, eq + 1)) { fprintf(stderr, "xnuhost: bad setting %s\n", pair); return -1; }
    } else if (xh_config_set(c, a + 2, v)) {
      fprintf(stderr, "xnuhost: bad value for %s\n", a);
      return -1;
    }
  }
  return 0;
}

// port=FILE: the phone's port file, read whole and strictly (a bad file refuses the start, exit 2) and kept by the bridge library,
// where every site with a phone-specific name looks its key up. Here only the panel's numbers are taken: they are the last
// resort of the guest's mode and scale (xh_display_mode, and the scale's default in xh_config_finish).
static int port_apply(xh_config *c)
{
  char why[160];
  long v;
  if (br_port_load(c->port, why, sizeof why)) { fprintf(stderr, "xnuhost: port=%s: %s\n", c->port, why); return -1; }
  const char *id = NULL;
  (void)br_port_get("port.id", &id);
  fprintf(stderr, "xnuhost: port: %s: %u settings%s%s\n", c->port, br_port_count(), id && *id ? " for " : "", id && *id ? id : "");
  for (unsigned i = 0; i < br_port_unknown_count(); i++) fprintf(stderr, "xnuhost: port: %s is not a setting this engine knows: ignored\n", br_port_unknown(i));
  c->port_width = c->port_height = c->port_hz = c->port_scale = 0;
  if (br_port_int("panel.width", 240, 8000, &v) == BR_PORT_SET) c->port_width = (unsigned)v;
  if (br_port_int("panel.height", 240, 8000, &v) == BR_PORT_SET) c->port_height = (unsigned)v;
  if (br_port_int("panel.hz", 24, 240, &v) == BR_PORT_SET) c->port_hz = (unsigned)v;
  if (br_port_int("panel.scale", 1, 5, &v) == BR_PORT_SET) {
    if (v == 2 || v == 3) c->port_scale = (unsigned)v;
    else fprintf(stderr, "xnuhost: port: panel.scale=%ld: the UI scale is 2 or 3 here: 3 is used\n", v);
  }
  return 0;
}

static bool exists(const char *dir, const char *name, char *out, size_t size)
{
  struct stat st;
  if (snprintf(out, size, "%s/%s", dir, name) >= (int)size) return false;
  return stat(out, &st) == 0 && S_ISREG(st.st_mode);
}

// The overlay mode runs in an Android app's sandbox: no root. A setting that needs it is refused here with its reason, not
// found out at the guest's first use. wifi=auto is wlan0, so the default Wi-Fi is off (wifi=user is the NAT'ed one).
static int overlay_check(xh_config *c)
{
  if (!c->wifi_given) strcpy(c->wifi, "off");
  if (!strcmp(c->wifi, "auto") || !strcmp(c->wifi, "tap")) {
    fprintf(stderr, "xnuhost: wifi=%s needs root (wlan0, or a tap and iptables): not in --mode overlay\n", c->wifi);
    return -1;
  }
  if (!strcmp(c->baseband, "auto")) { fprintf(stderr, "xnuhost: baseband=auto needs root (the modem over QRTR): not in --mode overlay\n"); return -1; }
  if (!strcmp(c->bluetooth, "hidl")) { fprintf(stderr, "xnuhost: bluetooth=hidl needs root (the HAL over /dev/hwbinder): not in --mode overlay\n"); return -1; }
  return 0;
}

xh_bridge_set xh_bridge_set_for(const xh_config *c)
{
  xh_bridge_set s = { 0 };
  const bool overlay = !strcmp(c->mode, "overlay");
  if (c->bridges <= 0) return s;
  if (overlay) {
    s.overlay = true;
    s.haptics = s.brightness = s.battery = s.audio = true;
    return s;
  }
  s.cpu = s.bluetooth = s.haptics = s.brightness = s.battery = s.thermal = s.wlan = s.audio = s.camera = s.baseband = true;
  return s;
}

size_t xh_bridge_set_text(const xh_bridge_set *s, bool on, char *out, size_t size)
{
  const struct { const char *name; bool is_on; } list[] = {
    { s->overlay ? "audio (the AAudio helper)" : "audio", s->audio },
    { "battery level", s->battery },
    { s->overlay ? "brightness (published to session/brightness)" : "brightness (backlight, touch ICs, light sensor)", s->brightness },
    { s->overlay ? "haptics (published to session/haptic)" : "haptics (force feedback)", s->haptics },
    { "CPU plan and cpufreq window", s->cpu },
    { "Bluetooth HAL", s->bluetooth },
    { "thermal reads, host limits (hostcap), touch boost", s->thermal },
    { "wlan0 or a tap", s->wlan },
    { "camera", s->camera },
    { "baseband (rild)", s->baseband },
  };
  size_t n = 0;
  if (size) out[0] = 0;
  for (unsigned i = 0; i < sizeof list / sizeof *list; i++) {
    if (list[i].is_on != on) continue;
    int w = snprintf(out + n, n < size ? size - n : 0, "%s%s", n ? ", " : "", list[i].name);
    if (w < 0) break;
    n += (size_t)w;
  }
  if (n >= size) n = size ? size - 1 : 0;
  return n;
}

bool xh_audio_helper_path(const xh_config *c, const char *exe, char *out, size_t size)
{
  if (size) out[0] = 0;
  if (*c->audio_helper) return snprintf(out, size, "%s", c->audio_helper) < (int)size;
  if (!strcmp(c->mode, "overlay")) {
    const char *slash = exe ? strrchr(exe, '/') : NULL;
    if (!slash) return false;
    return snprintf(out, size, "%.*s/liboneiosaudio.so", (int)(slash - exe), exe) < (int)size;
  }
  if (*c->runtime) return snprintf(out, size, "%s/bin/oneios-audio", c->runtime) < (int)size;
  return false;
}

int xh_config_finish(xh_config *c)
{
  char path[512];
  if (c->session_abi != 1) { fprintf(stderr, "xnuhost: session ABI %d is not supported (this build: 1)\n", c->session_abi); return -1; }
  if (strcmp(c->mode, "takeover") && strcmp(c->mode, "overlay") && strcmp(c->mode, "bench")) { fprintf(stderr, "xnuhost: mode %s is not supported\n", c->mode); return -1; }
  if (strcmp(c->display, "shm") && strcmp(c->display, "drm") && strcmp(c->display, "none")) { fprintf(stderr, "xnuhost: display %s is not supported\n", c->display); return -1; }
  // The host bridges change the phone's state (a tap, routing rules, the motor): on in a session. In overlay the sandbox's own set (xh_bridge_set_for).
  if (c->bridges < 0) c->bridges = !strcmp(c->mode, "takeover") || !strcmp(c->mode, "overlay");
  if (c->selftest) return 0;
  if (!*c->image) { fprintf(stderr, "xnuhost: --image DIR is required\n"); return -1; }
  // The runtime may carry settings of its own (<runtime>/xnuhost.conf, optional), applied as the command line's:
  // they win over the image set's. A runtime package brings a diagnosis's boot arguments this way (boot-args-add)
  // without a new image set.
  if (*c->runtime && snprintf(path, sizeof path, "%s/xnuhost.conf", c->runtime) < (int)sizeof path && xh_config_file(c, path)) return -1;
  if (!strcmp(c->mode, "overlay") && overlay_check(c)) return -1;
  if (*c->port && port_apply(c)) return -1;
  // The image set may carry settings of its own; the command line was applied first and a setting
  // there wins for single values (disks add up).
  xh_config from_image;
  xh_config_defaults(&from_image);
  if (snprintf(path, sizeof path, "%s/xnuhost.conf", c->image) < (int)sizeof path && xh_config_file(&from_image, path)) return -1;
  // The userland hook's settings of this image (the UI scale its Data seed was made for), under the same rule.
  if (snprintf(path, sizeof path, "%s/overlay/userland/xnuhost.conf", c->image) < (int)sizeof path && xh_config_file(&from_image, path)) return -1;
  if (!*c->boot_args) strcpy(c->boot_args, from_image.boot_args);
  if (!c->width) c->width = from_image.width;
  if (c->setway_skip < 0) c->setway_skip = from_image.setway_skip < 0 ? 1 : from_image.setway_skip;
  if (c->perf_log < 0) c->perf_log = from_image.perf_log;
  if (c->spin_host < 0) c->spin_host = from_image.spin_host;
  if (c->spin_task < 0) c->spin_task = from_image.spin_task;
  if (c->map_defer < 0) c->map_defer = from_image.map_defer;
  if (c->map_join < 0) c->map_join = from_image.map_join;
  if (c->cpu_pin < 0) c->cpu_pin = from_image.cpu_pin < 0 ? 1 : from_image.cpu_pin;
  if (c->map_defer < 0) c->map_defer = 1;
  if (c->map_join < 0) c->map_join = 0;
  // map-trim: 60 s unless the command line or the image set says otherwise (iOS 27 on the S25 Ultra, rooted, 2026-12-09:
  // host MemAvailable 0.97 -> 1.85 GB, page tables 734 -> 210 MB, task VMAs 3.37 -> 0.96 million); map-trim=0 turns it off
  if (c->map_trim < 0) c->map_trim = from_image.map_trim < 0 ? 60 : from_image.map_trim;
  if (c->thermal_cap_dwell_ms < 0) c->thermal_cap_dwell_ms = from_image.thermal_cap_dwell_ms < 0 ? 0 : from_image.thermal_cap_dwell_ms;
  if (!c->height) c->height = from_image.height;
  if (!c->hz) c->hz = from_image.hz;
  if (!c->scale) c->scale = from_image.scale ? from_image.scale : c->port_scale ? c->port_scale : 3;
  if (c->scale_fixup < 0) c->scale_fixup = from_image.scale_fixup < 0 ? 1 : from_image.scale_fixup;
  if (c->render_fast < 0) c->render_fast = from_image.render_fast < 0 ? 0 : from_image.render_fast;
  if (c->touch_boost < 0) c->touch_boost = from_image.touch_boost < 0 ? 60 : from_image.touch_boost;
  if (c->timebase_hz < 0) c->timebase_hz = from_image.timebase_hz;
  if (!c->text_fixups_length) { memcpy(c->text_fixups, from_image.text_fixups, sizeof c->text_fixups); c->text_fixups_length = from_image.text_fixups_length; }
  // Neither the command line nor the image set gave any: what the hosted kernel needs to start on this
  // machine (the session's command line has no boot arguments). From Droid-VM's ipados27/board.toml
  // kernel_args, the ones about the machine: SMP and ArmCpu's IPIs, no contiguous-hint mappings (the
  // collection's layout: arm_vm_init.c:1107 asserts without it), no interrupt-masked or preemption watchdogs
  // (a vCPU is a host thread), the source storage, the GPU's 3D context, the console in the log.
  if (!*c->boot_args)
    strcpy(c->boot_args, "debug=0x14e serial=3 -v kt_fixed_zones=120 -no_slto_panic ml-timeout-lock-panic-scale=40 tlto_us=0 "
           "sheng-smp=1 armcpu-self-ipi=1 armcpu-spi-ipi=1 use_contiguous_hint=0 interrupt-masked-debug-mode=0 "
           "sched_preemption_disable_debug_mode=0 wdt=-1 native-source-storage=1 vgpu-3d=1 droidvm-gpu-metal=1");
  if (*c->boot_args_add) {
    size_t n = strlen(c->boot_args), m = strlen(c->boot_args_add);
    if (n + 1 + m >= sizeof c->boot_args) { fprintf(stderr, "xnuhost: no room in the boot arguments for boot-args-add\n"); return -1; }
    if (n) c->boot_args[n++] = ' ';
    memcpy(c->boot_args + n, c->boot_args_add, m + 1);
  }
  if (c->ndisk == 0) { memcpy(c->disk, from_image.disk, sizeof c->disk); c->ndisk = from_image.ndisk; }
  if (!*c->kernel && !exists(c->image, "kernel.kc", c->kernel, sizeof c->kernel) &&
      !exists(c->image, "kernel.macho", c->kernel, sizeof c->kernel)) {
    fprintf(stderr, "xnuhost: no kernel.kc in %s (and no --kernel)\n", c->image);
    return -1;
  }
  if (!*c->identity && !exists(c->image, "identity.adt", c->identity, sizeof c->identity)) c->identity[0] = 0;
  if (c->ndisk == 0) {
    // The image set's volumes (scripts/image/build.sh): read-only APFS containers, in this order.
    static const char *const names[] = { "os.img", "systemos.img", "app.img" };
    for (unsigned i = 0; i < 3; i++)
      if (exists(c->image, names[i], path, sizeof path)) {
        xh_disk_config *d = &c->disk[c->ndisk++];
        memset(d, 0, sizeof *d);
        strcpy(d->path, path);
      }
    if (*c->data) {
      xh_disk_config *d = &c->disk[c->ndisk++];
      memset(d, 0, sizeof *d);
      if (snprintf(d->path, sizeof d->path, "%s/data.img", c->data) >= (int)sizeof d->path) return -1;
      d->writable = d->data_store = true;
      if (exists(c->image, "data.seed", path, sizeof path)) strcpy(d->seed, path);
    }
    // The Data seed is a tar (docs/image-format.md): Linux cannot write APFS, so the guest makes the
    // Data volume itself on the first start and unpacks the seed, which it reads as the last
    // read-only disk. (An APFS seed image is copied into the store instead: blk.c.)
    if (exists(c->image, "data.seed", path, sizeof path)) {
      xh_disk_config *d = &c->disk[c->ndisk++];
      memset(d, 0, sizeof *d);
      strcpy(d->path, path);
    }
  }
  // The guest's RAM: the command line's ram=, else the image set's, else auto.
  if (!c->ram_given && from_image.ram_given) c->ram_bytes = from_image.ram_bytes;
  if (c->ram_percent < 0) c->ram_percent = from_image.ram_percent < 0 ? XH_RAM_AUTO_PERCENT : from_image.ram_percent;
  if (c->ram_host_floor < 0) c->ram_host_floor = from_image.ram_host_floor < 0 ? (int64_t)XH_RAM_AUTO_FLOOR : from_image.ram_host_floor;
  if (c->host_mem_log < 0) c->host_mem_log = from_image.host_mem_log < 0 ? 30 : from_image.host_mem_log;
  if (!*c->ram_meminfo) strcpy(c->ram_meminfo, *from_image.ram_meminfo ? from_image.ram_meminfo : "/proc/meminfo");
  if (!c->ram_bytes) {
    uint64_t total = 0, available = 0;
    if (xh_meminfo(c->ram_meminfo, &total, &available)) {
      // Not Linux, or no /proc: the size of the time before ram=auto.
      fprintf(stderr, "xnuhost: ram=auto: no MemTotal in %s: the guest gets 4 GiB\n", c->ram_meminfo);
      c->ram_bytes = 4ull << 30;
    } else {
      c->ram_bytes = xh_ram_auto(total, (unsigned)c->ram_percent, (uint64_t)c->ram_host_floor);
      if (!c->ram_bytes) {
        fprintf(stderr, "xnuhost: ram=auto: this host has %llu MiB; %d%% of it, or all but %llu MiB, is less than the guest's 1 GiB: give --ram SIZE\n",
                (unsigned long long)(total >> 20), c->ram_percent, (unsigned long long)((uint64_t)c->ram_host_floor >> 20));
        return -1;
      }
      c->ram_auto_total = total;
      c->ram_auto_available = available;
    }
  }
  if (c->ram_bytes & 0x1fffff || c->ram_bytes < (256ull << 20) || c->ram_bytes > XH_RAM_MAX) {
    fprintf(stderr, "xnuhost: --ram must be a multiple of 2 MiB, at least 256 MiB, at most %llu GiB\n", XH_RAM_MAX >> 30);
    return -1;
  }
  return 0;
}

uint64_t xh_ram_auto(uint64_t total, unsigned percent, uint64_t floor)
{
  if (percent > 100) percent = 100;
  uint64_t share = total / 100 * percent + total % 100 * percent / 100, left = total > floor ? total - floor : 0;
  uint64_t ram = (share < left ? share : left) & ~((256ull << 20) - 1);
  if (ram > XH_RAM_MAX) ram = XH_RAM_MAX;
  return ram >= (1ull << 30) ? ram : 0;
}

int xh_meminfo(const char *path, uint64_t *total, uint64_t *available)
{
  FILE *f = fopen(path, "r");
  if (!f) return -1;
  char line[128];
  unsigned long long kb;
  int found = 0;
  while (fgets(line, sizeof line, f) && found != 3) {
    if (sscanf(line, "MemTotal: %llu kB", &kb) == 1) { *total = (uint64_t)kb << 10; found |= 1; }
    else if (sscanf(line, "MemAvailable: %llu kB", &kb) == 1) { *available = (uint64_t)kb << 10; found |= 2; }
  }
  fclose(f);
  return found == 3 && *total ? 0 : -1;
}

int xh_meminfo_value(const char *path, const char *key, uint64_t *bytes)
{
  FILE *f = fopen(path, "r");
  if (!f) return -1;
  char line[128];
  size_t n = strlen(key);
  int r = -1;
  while (fgets(line, sizeof line, f)) {
    unsigned long long kb;
    if (!strncmp(line, key, n) && line[n] == ':' && sscanf(line + n + 1, " %llu kB", &kb) == 1) { *bytes = (uint64_t)kb << 10; r = 0; break; }
  }
  fclose(f);
  return r;
}

// ---- the display's mode ---------------------------------------------------------------------------
bool xh_panel_native(const xh_panel_mode *modes, unsigned count, xh_panel_mode *native)
{
  bool found = false;
  for (unsigned i = 0; i < count; i++) {
    const xh_panel_mode *m = &modes[i];
    if (!m->width || !m->height || m->width > 16384 || m->height > 16384) continue;
    uint64_t area = (uint64_t)m->width * m->height, best = found ? (uint64_t)native->width * native->height : 0;
    if (!found || area > best || (area == best && m->width == native->width && m->hz > native->hz)) { *native = *m; found = true; }
  }
  return found;
}

bool xh_panel_connector(unsigned type)
{
  // DRM_MODE_CONNECTOR_LVDS, eDP, DSI, DPI. A phone's Virtual connectors (the writeback ones) report "connected"
  // with modes up to 5120x2560, and DisplayPort is whatever monitor is plugged in.
  return type == 7 || type == 14 || type == 16 || type == 17;
}

bool xh_panel_report(const void *message, size_t length, xh_panel_mode *panel)
{
  struct { char magic[4]; uint32_t width, height, hz, unused; } m;
  if (length != sizeof m) return false;
  memcpy(&m, message, sizeof m);
  if (memcmp(m.magic, "XHDP", 4) || !m.width || !m.height || m.width > 16384 || m.height > 16384) return false;
  *panel = (xh_panel_mode){ m.width, m.height, m.hz };
  return true;
}

xh_panel_mode xh_panel_fallback(const xh_config *c)
{
  return (xh_panel_mode){ c->port_width ? c->port_width : XH_PANEL_WIDTH, c->port_height ? c->port_height : XH_PANEL_HEIGHT,
                          c->port_hz ? c->port_hz : XH_PANEL_HZ };
}

xh_panel_mode xh_display_mode(const xh_config *c, const xh_panel_mode *panel)
{
  const xh_panel_mode fixed = xh_panel_fallback(c);
  xh_panel_mode mode = fixed;
  if (panel && panel->width && panel->height) { mode = *panel; if (mode.hz < 24 || mode.hz > 240) mode.hz = fixed.hz; }
  if (c->width) mode.width = c->width;
  if (c->height) mode.height = c->height;
  if (c->hz) mode.hz = c->hz;
  return mode;
}

// render=fast: the GPU draws two thirds of a @3x frame's pixels per side at @2x, the same points (1440x3120 @3x and
// 960x2080 @2x are both 480x1040), and the display helper's layer scales it up to the panel. On the S25 Ultra the
// GPU's time for a frame went from 9.6-11 ms to 4.4-4.5 ms and a Settings fling from 72-76 to 92-96 frames a second
// (2026-11-17). @2x is QuartzCore's own scale: no text fixups. A frame that is not @3x, or whose sides are not
// thirds, stays as it is (false).
bool xh_render_fast(xh_panel_mode *mode, unsigned *scale)
{
  if (*scale != 3 || !mode->width || !mode->height || mode->width % 3 || mode->height % 3) return false;
  mode->width = mode->width / 3 * 2;
  mode->height = mode->height / 3 * 2;
  *scale = 2;
  return true;
}

static bool has_switch(const char *args, const char *name)
{
  size_t n = strlen(name);
  for (const char *p = args; (p = strstr(p, name)); p += n)
    if ((p == args || p[-1] == ' ') && p[n] == '=') return true;
  return false;
}

int xh_display_boot_args(char *args, size_t size, unsigned scale, unsigned hz)
{
  char add[80];
  if (!has_switch(args, "offline-legacy-unit-scale")) {
    snprintf(add, sizeof add, "%soffline-legacy-unit-scale=%u", *args ? " " : "", scale);
    if (strlen(args) + strlen(add) >= size) return -1;
    strcat(args, add);
  }
  if (!has_switch(args, "sheng-vsync")) {
    snprintf(add, sizeof add, "%ssheng-vsync=%u", *args ? " " : "", hz);
    if (strlen(args) + strlen(add) >= size) return -1;
    strcat(args, add);
  }
  return 0;
}

// Adds each of items (a comma list) to the comma list of the boot argument key, once. A key= already there (the first,
// which is the one the kernel reads) gets the missing items at its end; none gets " key=" + deflt + the items. deflt is
// the kernel's own value for a key that has one (a given list replaces it, so it is kept), else NULL; for such a key the
// list "-" ("none") becomes just the items. On -1 (no room in size) args is as it was.
static int list_switch_add(char *args, size_t size, const char *key, const char *deflt, const char *items)
{
  char work[1024];
  size_t room = size < sizeof work ? size : sizeof work, k = strlen(key), n = strlen(args);
  if (n >= room) return -1;
  memcpy(work, args, n + 1);
  char *value = NULL;
  for (char *p = work; (p = strstr(p, key)); p += k)
    if ((p == work || p[-1] == ' ') && p[k] == '=') { value = p + k + 1; break; }
  if (!value) {
    int w = snprintf(work + n, room - n, "%s%s=%s", n ? " " : "", key, deflt ? deflt : "");
    if (w < 0 || (size_t)w >= room - n) return -1;
    value = work + n + (n ? 1 : 0) + k + 1;
  }
  char *end = value;
  while (*end && *end != ' ') end++;
  if (deflt && end - value == 1 && *value == '-') { memmove(value, end, strlen(end) + 1); end = value; }
  for (const char *item = items; *item;) {
    size_t m = strcspn(item, ",");
    bool have = false;
    for (const char *p = value; p < end && !have;) {
      size_t q = strcspn(p, ", ");
      if (p + q > end) q = (size_t)(end - p);
      have = q == m && !memcmp(p, item, m);
      p += q + 1;
    }
    if (!have && m) {
      size_t comma = end > value, tail = strlen(end);
      if ((size_t)(end - work) + comma + m + tail >= room) return -1;
      memmove(end + comma + m, end, tail + 1);
      if (comma) *end++ = ',';
      memcpy(end, item, m);
      end += m;
    }
    item += m + (item[m] == ',');
  }
  memcpy(args, work, strlen(work) + 1);
  return 0;
}

// baseband=auto|sim: CommCenter decides its radio from MobileGestalt's IsVirtualDevice first (read in 24A446's libTelephonyUtilDynamic,
// TelephonyCapabilitiesGetHardwareModel: a virtual device gets no hardware model, so no command driver dylib, a null factory and
// the NoBBRadioModule: "No CommandDriver dylib was loaded"). The kernel hides kern.hv_vmm_present from the processes a boot
// argument names (hosted/Droid-VM's owner-hide-vmm); CommCenter and the baseband daemons are added to its list, which another
// part of the image may already have set (audiomxd, ...). Process names are the kernel's (16 characters at most).
// Messages: the seed's daemon policy (OneiOS daemons.toml [group.base], vphone-cli's list for a guest with no modem) disables
// com.apple.imagent, the daemon that sends and stores the SMS: Messages composed a text, CommCenter said "SMS [ready] - over BB",
// and no WMS send ever reached the modem, while MobileSMS's lookups of com.apple.imagent.embedded.auth failed with "No such
// process" (iOS's log, S25, 2026-12-06); an SMS from outside reached CommCenter and was acknowledged, with nothing to keep it.
// With the baseband the kernel enables it before launchd reads disabled.plist (hosted 0044, oneios-enable-jobs=, whose default
// analyticsd is kept); without, it disables it again (0053, oneios-disable-jobs=, default axassetsd kept), so a Data store that
// once had the modem goes back to the policy. The store and the seed stay as they are.
// With imagent on, the SMS went out and Messages froze right after: MobileSMS subscribes to the status (focus, off-grid) of
// the conversation's handle through com.apple.StatusKit.subscribe and retried at once each time it was not there (910 failed
// lookups in one session, MobileSMS near a whole CPU). That service is com.apple.StatusKitAgent's (its launchd plist in
// 24A446, and launchd's cache), which the same list disables; it starts on demand only (no RunAtLoad). The other names
// MobileSMS and imagent did not find in that boot (coreduetd.people, routined.safetyMonitor, familycircle.agent) gave up after
// a few tries and stay off.
// Then an SMS arrived and was stored and counted on the badge, but no banner and no sound came, also from a sender in
// Contacts whose chat was not filtered (sms.db is_filtered 0; iOS's log, S25, 2026-12-06 23:0x): imagent never asked for a
// notification. On its way from the message to the badge two of its look-ups failed with "No such process", both disabled
// by the same list and both on demand only: com.apple.cmfsyncagent.embedded.auth (the communications filter, whether the
// sender is blocked; MobileSMS asked it 379 times in that boot) and com.apple.carkit.dnd.service (carkitd: the driving Focus
// that decides whether a message may alert). Both go with the modem too; that they bring the banner back is not proven.
#define XH_BASEBAND_HIDE "CommCenter,CommCenterMobile,CommCenterRootHe,abm-helper"
#define XH_BASEBAND_JOBS "com.apple.imagent,com.apple.StatusKitAgent,com.apple.cmfsyncagent,com.apple.carkitd"
int xh_baseband_boot_args(char *args, size_t size, bool on)
{
  if (!on) return list_switch_add(args, size, "oneios-disable-jobs", "com.apple.accessibility.axassetsd", XH_BASEBAND_JOBS);
  char saved[1024];
  size_t n = strlen(args);
  if (n >= sizeof saved) return -1;
  memcpy(saved, args, n + 1);
  if (list_switch_add(args, size, "owner-hide-vmm", NULL, XH_BASEBAND_HIDE) ||
      list_switch_add(args, size, "oneios-enable-jobs", "com.apple.analyticsd", XH_BASEBAND_JOBS)) {
    memcpy(args, saved, n + 1);
    return -1;
  }
  return 0;
}

// -[CADisplayMode preferredScale] of QuartzCore, read in 24A446's cache (docs/userland.md, "The UI scale"): a
// mode with no preferred scale of its own is @2x in a virtual device (or what the mode's own field says, when
// more), else @2x when taller than 1080 pixels and @1x otherwise. Nothing there answers 3, so for a scale of 3
// both answers are changed: the virtual device's floor, and the height test's result. A scale of 2 is what the
// code gives unchanged. The kernel applies a fixup only where the original bytes match.
// Baseband on: ABM (libBasebandManager, BootModule::boot_sync) would push Apple's Mav firmware into the modem with BBUpdater and
// declares the baseband dead when the firmware folder is missing. The modem here is already running (the host's kernel booted
// it), which is the case ABM's own "Faking bootup" path is for; it takes it when capabilities::abs::shouldBoot() (a constant true
// in libTelephonyCapabilities) answers false. One fixup: that function becomes `mov w0, #0; ret`. Build 24A446 only.
//
// The second one is for cellular data. capabilities::ct::getProvisioningProfileSupport() is a table by product; for this
// product it is not 0, and CommCenter's cellular plan controller then holds every data interface unavailable (availability
// source kCellularPlan = "a bootstrap eSIM profile is in use", false here: "Settings all interfaces availability to false due
// to kCellularPlan", kSCPropNetCommCenterAvailable 0, no data call is ever started). There is no eUICC behind this
// baseband, so the honest answer is "no provisioning profiles": the table's reader (sGetProvisioningProfileSupport) becomes
// `mov w0, #0; ret`, and the controller's whole bootstrap branch is skipped.
//
// The third one is also for cellular data, one gate deeper. With the interfaces now available, CommCenter still refuses to
// activate a data connection: DATA.Connection.Internet reports "context is not assigned" and brings up no NWAgent, so apps
// see no connectivity. That verdict is the connection's own context-assigned check (four inlined copies in the CommCenter
// executable, e.g. 0x100096228 and 0x100093490): the context counts as assigned when the baseband-activation ticket is
// available, OR activation is not enabled; it is withheld only when activation is enabled yet no ticket is present. On this
// device mobileactivationd reports "Activated" with fActivationEnabled = true but there is no postponement/baseband ticket
// ("Ticket present: false", "No baseband activation ticket found"), so each check writes id -2 and the string. We do not have
// Apple's signed activation ticket and will not forge one; the honest emulation is "this baseband does not gate on an
// activation ticket". Every copy reads the ticket-available flag through one small getter (0x100093520,
// `ldrb w0, [x0, #0x31a]; ret`, the only vtable slot with that call); it becomes `mov w0, #1; ret`, so the ticket reads as
// available and all four copies assign the context. No activation or brick state is touched, and no ticket is claimed to
// exist in storage. This fixup keys on the CommCenter executable's own vnode (v_name "CommCenter"), at its file offset; the
// original-bytes guard keeps it off any other build.
unsigned xh_baseband_fixups(const char *build, char *list, unsigned length, unsigned size)
{
  static const char *const fixups_24A446[] = {
    "dyld_shared_cache_arm64e.19,4fb23f0,28f60cf008211f91,00008052c0035fd6",
    "dyld_shared_cache_arm64e.19,4fc4e68,084801511f210271,00008052c0035fd6",
    "CommCenter,93520,00684c39,20008052",                                         // is_postponement_ticket_available getter: ldrb -> mov w0,#1
  };
  if (!build || strcmp(build, "24A446")) return length;
  unsigned total = 0;
  for (unsigned i = 0; i < sizeof fixups_24A446 / sizeof *fixups_24A446; i++) total += (unsigned)strlen(fixups_24A446[i]) + 1;
  if (length + total > size) return length;
  for (unsigned i = 0; i < sizeof fixups_24A446 / sizeof *fixups_24A446; i++) {
    unsigned n = (unsigned)strlen(fixups_24A446[i]) + 1;
    memcpy(list + length, fixups_24A446[i], n);
    length += n;
  }
  return length;
}

unsigned xh_scale_fixups(const char *build, unsigned scale, char *list, unsigned length, unsigned size)
{
  static const char *const fixups_24A446_3x[] = {
    "dyld_shared_cache_arm64e.01,40b17a8,49008052,69008052",                    // mov w9, #2 -> mov w9, #3
    "dyld_shared_cache_arm64e.01,40b17bc,280080520895889a,680080521f2003d5",    // mov w8, #1; cinc x8, x8, hi -> mov w8, #3; nop
  };
  if (scale != 3 || !build || strcmp(build, "24A446")) return length;
  for (unsigned i = 0; i < sizeof fixups_24A446_3x / sizeof *fixups_24A446_3x; i++) {
    unsigned n = (unsigned)strlen(fixups_24A446_3x[i]) + 1;
    if (length + n > size) break;
    memcpy(list + length, fixups_24A446_3x[i], n);
    length += n;
  }
  return length;
}

// The guest's timebase. iOS user space is built for the 24 MHz counter of Apple's SoCs, and much of it never asks the kernel:
// CoreAudio's AudioGetHostClockFrequency() returns the constant 24000000.0 and its host time conversions multiply by 125/3 and
// 3/125 (24A446: 0x229caef04 on); the same constants are inlined through AudioToolbox, AVFAudio, CoreMIDI, AudioSession and
// libEmbeddedSystemAUs (130 places found in the cache), and libswift_Concurrency turns a sleep deadline into ticks with them.
// On a host whose counter has another rate (19.2 MHz on Qualcomm) the HAL's IO thread slept 500 ticks a frame while the
// device's clock, in the counter's ticks, took 400: it ran a fifth slow, fell behind the device and re-anchored every 50 ms
// ("Overload possibly due to safety violation", 244 in 5 s of sound on the S25): the speaker's crackle.
//
// The kernel has the cure from Droid-VM (droidvm-timebase-24mhz.patch): with droidvm-timebase-hz=24000000 it scales every read
// of the counter by target/hardware, reports 125/3, and tells user space (the commpage's user timebase type, NONE) to take
// mach_absolute_time from a trap. A trap is a signal under xnuhost, so libsystem_kernel's _mach_absolute_time scales the
// counter itself instead (mach_continuous_time and mach_approximate_time end in it on this kernel: the commpage offers neither
// a continuous hardware clock nor an approximate time). The function's dispatch on the timebase type and the first of its
// three reads become one read with the kernel's own arithmetic, counter / den * num + counter % den * num / den, and the
// commpage's offset is added as before. x16 and x17 are the scratch registers (the trap path wrote x16 already). 24A446:
// 0x237ef8e54, subcache 40 at 0x7af8e54; the sixteen words after the four that build the commpage address, as four fixups of
// 16 bytes in one page.
xh_timebase g_timebase = { 1, 1 };

bool xh_timebase_scale(uint64_t host_hz, uint64_t guest_hz, xh_timebase *scale)
{
  *scale = (xh_timebase){ 1, 1 };
  if (!host_hz || !guest_hz || host_hz == guest_hz) return false;
  uint64_t a = guest_hz, b = host_hz;
  while (b) { uint64_t r = a % b; a = b; b = r; }
  if (guest_hz / a > 0xffff || host_hz / a > 0xffff) return false;       // droidvm_virtual_timebase's limit, and a movz's
  *scale = (xh_timebase){ (uint32_t)(guest_hz / a), (uint32_t)(host_hz / a) };
  return true;
}

uint64_t xh_timebase_given(const char *args)
{
  static const char key[] = "droidvm-timebase-hz=";
  for (const char *p = args; (p = strstr(p, key)); p += sizeof key - 1)
    if (p == args || p[-1] == ' ') return strtoull(p + sizeof key - 1, NULL, 0);
  return 0;
}

int xh_timebase_boot_args(char *args, size_t size, uint64_t guest_hz)
{
  char add[48];
  if (has_switch(args, "droidvm-timebase-hz")) return 0;
  snprintf(add, sizeof add, "%sdroidvm-timebase-hz=%llu", *args ? " " : "", (unsigned long long)guest_hz);
  if (strlen(args) + strlen(add) >= size) return -1;
  strcat(args, add);
  return 0;
}

unsigned xh_timebase_fixups(const char *build, xh_timebase scale, char *list, unsigned length, unsigned size)
{
  static const uint32_t original[16] = {
    0x39402062, 0xf100005f, 0x54000360, 0xf100085f, 0x54000160, 0xf1000c5f, 0x54000200, 0xd5033fdf,
    0xf9400061, 0xd53be040, 0xf9400062, 0xeb02003f, 0x54ffff81, 0x8b010000, 0xd65f03c0, 0xf9400061,
  };
  if (!build || strcmp(build, "24A446") || scale.num == scale.den || !scale.num || !scale.den || scale.num > 0xffff || scale.den > 0xffff) return length;
  const uint32_t code[16] = {
    0xd5033fdf,                    //    isb
    0xf9400061,                    // 1: ldr  x1, [x3]             the commpage's timebase offset
    0xd53be040,                    //    mrs  x0, cntvct_el0
    0xd2800010 | scale.den << 5,   //    mov  x16, #den
    0x9ad00811,                    //    udiv x17, x0, x16
    0x9b108220,                    //    msub x0, x17, x16, x0     counter % den
    0xd2800002 | scale.num << 5,   //    mov  x2, #num
    0x9b027e31,                    //    mul  x17, x17, x2         counter / den * num
    0x9b027c00,                    //    mul  x0, x0, x2
    0x9ad00800,                    //    udiv x0, x0, x16          counter % den * num / den
    0x8b000220,                    //    add  x0, x17, x0
    0xf9400062,                    //    ldr  x2, [x3]
    0xeb02003f,                    //    cmp  x1, x2
    0x54fffe81,                    //    b.ne 1b                   the offset changed under the read
    0x8b010000,                    //    add  x0, x0, x1
    0xd65f03c0,                    //    ret
  };
  char entries[4][112];
  unsigned total = 0;
  for (unsigned i = 0; i < 4; i++) {
    int n = snprintf(entries[i], sizeof entries[i], "dyld_shared_cache_arm64e.40,%x,", 0x7af8e64 + 16 * i);
    for (unsigned half = 0; half < 2; half++) {
      for (unsigned w = 0; w < 4; w++) {
        uint32_t word = (half ? code : original)[4 * i + w];
        n += snprintf(entries[i] + n, sizeof entries[i] - (size_t)n, "%02x%02x%02x%02x", word & 255, word >> 8 & 255, word >> 16 & 255, word >> 24);
      }
      if (!half) entries[i][n++] = ',';
    }
    entries[i][n] = 0;
    total += (unsigned)n + 1;
  }
  if (length + total > size) return length;       // all four or none: half a function is worse than a trap
  for (unsigned i = 0; i < 4; i++) {
    unsigned n = (unsigned)strlen(entries[i]) + 1;
    memcpy(list + length, entries[i], n);
    length += n;
  }
  return length;
}
