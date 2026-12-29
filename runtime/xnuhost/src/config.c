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
  strcpy(c->asoft_gpu, "kgsl");
  c->asoft_gpu_region_mb = 1024;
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
  strcpy(c->display2, "auto");
  strcpy(c->gpu, "auto");
  c->input = true;
  c->input_socket = false;
  c->camera_socket = false;
  c->touch_sleep = true;
  c->tasks = true;
  c->task_uid = -1;
  c->log_level = XH_LOG_INFO;
  c->bridges = -1;
  c->ios16_fixup = -1;
  c->scale_fixup = -1;
  c->display_fixup = -1;
  c->ios16_metal = 0;
  c->render_fast = -1;
  c->rotate = -1;
  c->touch_boost = -1;
  c->trackpad = -1;
  c->osk = -1;
  c->timebase_hz = -1;
  c->setway_skip = -1;
  c->depac = -1;
  strcpy(c->depac_map, "auto");
  c->x1_islands = true;
  c->perf_log = c->spin_host = c->spin_task = c->map_defer = c->map_join = c->cpu_pin = c->task_va = -1;
  c->vcpu_uclamp = -1;
  c->cpu_little = 1;
  c->thermal_cap_dwell_ms = -1;
  c->map_trim = -1;
  c->unmap_skip = -1;
  c->cache_file = -1;
  c->pressure = c->pressure_note = c->pressure_low = c->pressure_high = c->pressure_swap = c->pressure_max = c->pressure_step = -1;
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
  else if (!strcmp(key, "asoft-mac-model")) return copy(c->mac_model, sizeof c->mac_model, value);
  else if (!strcmp(key, "asoft-mac-chip")) return copy(c->mac_chip, sizeof c->mac_chip, value);
  else if (!strcmp(key, "product-id")) return hex_bytes(value, c->product_id, sizeof c->product_id, &c->product_id_length);
  else if (!strcmp(key, "boot-args")) return copy(c->boot_args, sizeof c->boot_args, value);
  else if (!strcmp(key, "boot-args-add")) return copy(c->boot_args_add, sizeof c->boot_args_add, value);
  else if (!strcmp(key, "display")) return copy(c->display, sizeof c->display, value);
  else if (!strcmp(key, "display2")) {
    unsigned w, h;
    char tail;
    ok = !strcmp(value, "auto") || !strcmp(value, "off") || (sscanf(value, "%ux%u%c", &w, &h, &tail) == 2 && w >= 640 && w <= 7680 && h >= 480 && h <= 4320);
    if (ok) return copy(c->display2, sizeof c->display2, value);
  }
  else if (!strcmp(key, "gpu")) { ok = !strcmp(value, "auto") || !strcmp(value, "3d") || !strcmp(value, "2d"); if (ok) return copy(c->gpu, sizeof c->gpu, value); }
  else if (!strcmp(key, "asoft-gpu")) { ok = !strcmp(value, "kgsl") || !strcmp(value, "remote"); if (ok) return copy(c->asoft_gpu, sizeof c->asoft_gpu, value); }
  else if (!strcmp(key, "asoft-gpu-region")) { int v; ok = number(value, 1024, 1024, &v); if (ok) c->asoft_gpu_region_mb = v; }
  else if (!strcmp(key, "asoft-gpu-host")) return copy(c->asoft_gpu_host, sizeof c->asoft_gpu_host, value);
  else if (!strcmp(key, "asoft-gpu-lib")) return copy(c->asoft_gpu_lib, sizeof c->asoft_gpu_lib, value);
  else if (!strcmp(key, "asoft-gpu-log")) return copy(c->asoft_gpu_log, sizeof c->asoft_gpu_log, value);
  else if (!strcmp(key, "asoft-gpu-trace")) return copy(c->asoft_gpu_trace, sizeof c->asoft_gpu_trace, value);
  else if (!strcmp(key, "asoft-gpu-states")) return copy(c->asoft_gpu_states, sizeof c->asoft_gpu_states, value);
  else if (!strcmp(key, "gpu-pages")) { ok = !strcmp(value, "auto") || !strcmp(value, "udmabuf") || !strcmp(value, "addr"); if (ok) return copy(c->gpu_pages, sizeof c->gpu_pages, value); }
  else if (!strcmp(key, "kgsl-import")) { ok = !strcmp(value, "auto") || !strcmp(value, "direct") || !strcmp(value, "thread"); if (ok) return copy(c->kgsl_import, sizeof c->kgsl_import, value); }
  else if (!strcmp(key, "view-bench")) { ok = number(value, 0, 86400, &c->view_bench); }
  else if (!strcmp(key, "gpu-chunk")) { int v; ok = number(value, 0, 4096, &v) && (v == 0 || (v >= 4 && !(v & (v - 1)))); if (ok) c->gpu_chunk = v; }
  else if (!strcmp(key, "gpu-chunk-keep")) { int v; ok = number(value, 0, 1048576, &v); if (ok) c->gpu_chunk_keep = v; }
  else if (!strcmp(key, "gpu-blob-cache")) { int v; ok = number(value, 0, 1000000, &v); if (ok) c->gpu_blob_cache = v; }
  else if (!strcmp(key, "gpu-blob-cache-mb")) { int v; ok = number(value, 0, 65536, &v); if (ok) c->gpu_blob_cache_mb = v; }
  else if (!strcmp(key, "gpu-slice-mode")) { int v; ok = number(value, 0, 9, &v); if (ok) c->gpu_slice_mode = v; }
  else if (!strcmp(key, "gpu-fence")) { ok = !strcmp(value, "auto") || !strcmp(value, "timestamp") || !strcmp(value, "sync-file"); if (ok) return copy(c->gpu_fence, sizeof c->gpu_fence, value); }
  else if (!strcmp(key, "gpu-udmabuf-fail")) { int v; ok = number(value, 0, 1000000, &v); if (ok) c->gpu_udmabuf_fail = v; }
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
  else if (!strcmp(key, "ppi")) { int v; ok = number(value, 0, 1000, &v) && (v == 0 || v >= 72); if (ok) c->ppi = (unsigned)v; }
  else if (!strcmp(key, "scale")) { c->scale = (unsigned)atoi(value); ok = c->scale == 2 || c->scale == 3; }
  else if (!strcmp(key, "display-fixup")) { bool on; if (flag(value, &on)) return -1; c->display_fixup = on; }
  else if (!strcmp(key, "rotate")) { ok = number(value, 0, 270, &c->rotate) && c->rotate % 90 == 0; if (!ok) c->rotate = -1; }
  else if (!strcmp(key, "scale-fixup")) { bool on; if (flag(value, &on)) return -1; c->scale_fixup = on; }
  else if (!strcmp(key, "ios16-fixup")) { bool on; if (flag(value, &on)) return -1; c->ios16_fixup = on; }
  else if (!strcmp(key, "ios16-serial")) { if (!xh_ios16_serial_ok(value)) return -1; return copy(c->ios16_serial, sizeof c->ios16_serial, value); }
  else if (!strcmp(key, "render")) { ok = !strcmp(value, "full") || !strcmp(value, "fast"); if (ok) c->render_fast = !strcmp(value, "fast"); }
  else if (!strcmp(key, "timebase-hz")) { int hz; ok = number(value, 0, 1000000000, &hz); if (ok) c->timebase_hz = hz; }
  else if (!strcmp(key, "text-fixup")) {
    // FILE,OFFSET,ORIGINAL,REPLACEMENT in hex, as UniXNU's [payload] text_fixups (the kernel checks them again)
    size_t n = strlen(value);
    unsigned commas = 0;
    for (size_t i = 0; i < n; i++) commas += value[i] == ',';
    if (commas != 3 || n >= 256 || c->text_fixups_length + n + 1 > sizeof c->text_fixups) return -1;
    memcpy(c->text_fixups + c->text_fixups_length, value, n + 1);
    c->text_fixups_length += (unsigned)n + 1;
  }
  else if (!strcmp(key, "input")) return flag(value, &c->input);
  else if (!strcmp(key, "input-socket")) return flag(value, &c->input_socket);
  else if (!strcmp(key, "camera-socket")) return flag(value, &c->camera_socket);
  else if (!strcmp(key, "keyboard")) return flag(value, &c->keyboard);
  else if (!strcmp(key, "mouse")) return flag(value, &c->mouse);
  else if (!strcmp(key, "asoft-trackpad")) { bool on; if (flag(value, &on)) return -1; c->trackpad = on; }
  else if (!strcmp(key, "asoft-trackpad-speed")) { int v; ok = number(value, 10, 1000, &v); if (ok) c->trackpad_speed = v; }
  else if (!strcmp(key, "asoft-osk")) { bool on; if (flag(value, &on)) return -1; c->osk = on; }
  else if (!strcmp(key, "asoft-osk-style")) {
    c->osk_style = !strcmp(value, "silver") ? 'a' : !strcmp(value, "black") ? 'b' : !strcmp(value, "glass") ? 'c' : 0;
    ok = c->osk_style != 0;
  }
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
  else if (!strcmp(key, "bluetooth")) { ok = !strcmp(value, "auto") || !strcmp(value, "virtual") || !strcmp(value, "hidl") || !strcmp(value, "aidl") || !strcmp(value, "sim"); if (ok) strcpy(c->bluetooth, value); }
  // The guest's device beside what the identity tree gives (xl_machine): the SoC's chip ID, which Apple's device tree leaves to
  // iBoot, and which of the tree's /product/display* nodes are presented. build= names the build of a set with no manifest.json.
  else if (!strcmp(key, "chip-id")) {
    char *end;
    unsigned long v = strtoul(value, &end, 0);
    ok = end != value && !*end && v > 0 && v <= 0xffff;
    if (ok) c->chip_id = (unsigned)v;
  }
  else if (!strcmp(key, "product-displays")) {
    if (!strcmp(value, "off")) c->product_displays = 0;
    else if (!strcmp(value, "cover")) c->product_displays = 1;
    else if (!strcmp(value, "both")) c->product_displays = 2;
    else return -1;
  }
  else if (!strcmp(key, "hinge-start")) { ok = number(value, 0, 180, &c->hinge_start); }
  else if (!strcmp(key, "build")) return copy(c->build, sizeof c->build, value);
  else if (!strcmp(key, "legacy-boot-args")) return flag(value, &c->legacy_boot_args);
  else if (!strcmp(key, "x1")) { if (strcmp(value, "on") && strcmp(value, "off")) return -1; c->x1 = !strcmp(value, "on"); }
  else if (!strcmp(key, "x1-islands")) { if (strcmp(value, "on") && strcmp(value, "off")) return -1; c->x1_islands = !strcmp(value, "on"); }
  else if (!strcmp(key, "x1-table")) return copy(c->x1_table, sizeof c->x1_table, value);
  else if (!strcmp(key, "depac-map")) return copy(c->depac_map, sizeof c->depac_map, value);
  else if (!strcmp(key, "depac")) { if (!strcmp(value, "auto")) c->depac = -1; else { bool on; if (flag(!strcmp(value, "on") ? "1" : !strcmp(value, "off") ? "0" : value, &on)) return -1; c->depac = on; } }
  else if (!strcmp(key, "setway-skip")) { bool on; if (flag(value, &on)) return -1; c->setway_skip = on; }
  else if (!strcmp(key, "display-fps")) { bool on; if (flag(value, &on)) return -1; c->display_fps = on; }
  else if (!strcmp(key, "frame-gap-probe")) { bool on; if (flag(value, &on)) return -1; c->frame_gap_probe = on; }
  else if (!strcmp(key, "asoft-pacing")) { ok = number(value, 0, 2, &c->pacing); }
  else if (!strcmp(key, "asoft-pacing-lead-us")) { ok = number(value, 0, 30000, &c->pacing_lead_us); }
  else if (!strcmp(key, "asoft-pacing-margin-us")) { ok = number(value, 0, 8000, &c->pacing_margin_us); }
  else if (!strcmp(key, "asoft-pacing-burst-us")) { ok = number(value, 0, 20000, &c->pacing_burst_us); }
  else if (!strcmp(key, "asoft-pacing-depth")) { ok = number(value, 1, 3, &c->pacing_depth); }
  else if (!strcmp(key, "asoft-vsync-lock")) { bool on; if (flag(value, &on)) return -1; c->vsync_lock = on; }
  else if (!strcmp(key, "asoft-vsync-lock-margin-us")) { ok = number(value, 0, 8000, &c->vsync_margin_us); }
  else if (!strcmp(key, "asoft-vsync-lock-latch-us")) { ok = number(value, 0, 30000, &c->vsync_latch_us); }
  else if (!strcmp(key, "asoft-vsync-lock-lead-us")) { ok = number(value, 0, 30000, &c->vsync_lead_us); }
  else if (!strcmp(key, "asoft-vsync-lock-stale-ms")) { ok = number(value, 0, 5000, &c->vsync_stale_ms); }
  else if (!strcmp(key, "frame-line")) { bool on; if (flag(value, &on)) return -1; c->frame_line = on; }
  else if (!strcmp(key, "lock-wait-ab")) { ok = number(value, 0, 3600, &c->lock_wait_ab); }
  else if (!strcmp(key, "perf-log")) { ok = number(value, 0, 86400, &c->perf_log); }
  else if (!strcmp(key, "spin-host")) { ok = number(value, 0, 1000, &c->spin_host); }
  else if (!strcmp(key, "spin-task")) { ok = number(value, 0, 1000, &c->spin_task); }
  else if (!strcmp(key, "cpu-little")) { ok = !strcmp(value, "auto") || !strcmp(value, "keep") || !strcmp(value, "wide"); if (ok) c->cpu_little = !strcmp(value, "wide") ? 2 : !strcmp(value, "keep") ? 0 : 1; }
  else if (!strcmp(key, "cpu-pin")) { if (!strcmp(value, "2")) c->cpu_pin = 2; else { bool on; if (flag(value, &on)) return -1; c->cpu_pin = on; } }
  else if (!strcmp(key, "map-defer")) { bool on; if (flag(value, &on)) return -1; c->map_defer = on; }
  else if (!strcmp(key, "task-va")) { ok = !strcmp(value, "ios") || !strcmp(value, "macos"); if (ok) c->task_va = !strcmp(value, "macos"); }
  else if (!strcmp(key, "thermal-cap-dwell-ms")) { ok = number(value, 0, 600000, &c->thermal_cap_dwell_ms); }
  else if (!strcmp(key, "map-trim")) { ok = number(value, 0, 86400, &c->map_trim); }
  else if (!strcmp(key, "asoft-cache-file")) { ok = number(value, 0, 2, &c->cache_file); }
  else if (!strcmp(key, "asoft-cache-file-table")) return copy(c->cache_file_table, sizeof c->cache_file_table, value);
  else if (!strcmp(key, "asoft-pressure")) { bool on; if (flag(value, &on)) return -1; c->pressure = on; }
  else if (!strcmp(key, "asoft-pressure-note")) { bool on; if (flag(value, &on)) return -1; c->pressure_note = on; }
  else if (!strcmp(key, "asoft-pressure-low")) { ok = number(value, 0, 1048576, &c->pressure_low); }
  else if (!strcmp(key, "asoft-pressure-high")) { ok = number(value, 0, 1048576, &c->pressure_high); }
  else if (!strcmp(key, "asoft-pressure-swap")) { ok = number(value, 0, 1048576, &c->pressure_swap); }
  else if (!strcmp(key, "asoft-pressure-max")) { ok = number(value, 0, 1048576, &c->pressure_max); }
  else if (!strcmp(key, "asoft-pressure-step")) { ok = number(value, 0, 1048576, &c->pressure_step); }
  else if (!strcmp(key, "map-join")) { bool on; if (flag(value, &on)) return -1; c->map_join = on; }
  else if (!strcmp(key, "unmap-skip")) { bool on; if (flag(value, &on)) return -1; c->unmap_skip = on; }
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
        "               [--hz N] [--ppi N] [--scale 2|3] [--render full|fast] [--port FILE]\n"
        "               [--no-input] [--input-script FILE] [--no-tasks] [--config FILE] [--set KEY=VALUE] [-v]\n"
        "       macOS input: --set asoft-trackpad=0|1, asoft-trackpad-speed=10..1000, asoft-osk=0|1, asoft-osk-style=silver|black|glass\n"
        "       xnuhost --selftest      checks of this host (trap layer, PAC, memory), no kernel\n"
        "docs/booter.md describes the image set's files, the session files and the exit codes.\n", stderr);
}

int xh_config_args(xh_config *c, int argc, char **argv)
{
  static const struct { const char *env, *key; } envs[] = {
    { "ONEIOS_SESSION_ABI", "session-abi" }, { "ONEIOS_MODE", "mode" }, { "ONEIOS_RUNTIME", "runtime" },
    { "ONEIOS_IMAGE", "image" }, { "ONEIOS_DATA", "data" }, { "ONEIOS_SESSION", "session" }, { "ASOFT_PORT", "port" }, { "ASOFT_PACING", "asoft-pacing" },
    { "ASOFT_VSYNC_LOCK", "asoft-vsync-lock" },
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
  if (!strcmp(c->bluetooth, "aidl")) { fprintf(stderr, "xnuhost: bluetooth=aidl needs root (the HAL is Android's Bluetooth app's while Android runs): not in --mode overlay\n"); return -1; }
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
    s.camera = c->camera_socket;            // the app says that it has the other end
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
    { s->overlay && s->camera ? "camera (the app's, session/camera.sock)" : "camera", s->camera },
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
  if (c->unmap_skip < 0) c->unmap_skip = from_image.unmap_skip < 0 ? 1 : from_image.unmap_skip;   // unmap-skip: on unless a setting says 0
  if (c->cache_file < 0) c->cache_file = from_image.cache_file < 0 ? 0 : from_image.cache_file;   // asoft-cache-file: off unless a setting asks for it
  if (!*c->cache_file_table) strcpy(c->cache_file_table, from_image.cache_file_table);
  if (c->cpu_pin < 0) c->cpu_pin = from_image.cpu_pin < 0 ? 1 : from_image.cpu_pin;
  if (c->map_defer < 0) c->map_defer = 1;
  if (c->task_va < 0) c->task_va = from_image.task_va < 0 ? 0 : from_image.task_va;
  if (c->map_join < 0) c->map_join = 0;
  // map-trim: 60 s unless the command line or the image set says otherwise (iOS 27 on the S25 Ultra, rooted, 2026-12-09:
  // host MemAvailable 0.97 -> 1.85 GB, page tables 734 -> 210 MB, task VMAs 3.37 -> 0.96 million); map-trim=0 turns it off
  if (c->map_trim < 0) c->map_trim = from_image.map_trim < 0 ? 60 : from_image.map_trim;
  if (c->thermal_cap_dwell_ms < 0) c->thermal_cap_dwell_ms = from_image.thermal_cap_dwell_ms < 0 ? 0 : from_image.thermal_cap_dwell_ms;
  if (!c->height) c->height = from_image.height;
  if (!c->hz) c->hz = from_image.hz;
  if (!c->ppi) c->ppi = from_image.ppi;
  // bluetooth= of the image set (aidl for a set whose port names the other HAL): used when neither the command line nor the
  // runtime's xnuhost.conf gave one. In overlay it is harmless (the bridges are off there: "bluetooth: off (aidl)").
  if (!strcmp(c->bluetooth, "auto")) strcpy(c->bluetooth, from_image.bluetooth);
  // keyboard=1, mouse=1 and display2= of the image set: a root start's command line names none of them (the app adds
  // keyboard=1 and mouse=1 to a rootless start only). Either place switches a device on.
  c->keyboard = c->keyboard || from_image.keyboard;
  c->mouse = c->mouse || from_image.mouse;
  // asoft-trackpad= (under the same rule): the panel as a trackpad, whose pointer is the mouse device.
  if (c->trackpad < 0) c->trackpad = from_image.trackpad;
  if (!c->trackpad_speed) c->trackpad_speed = from_image.trackpad_speed;
  if (c->trackpad >= 0) c->mouse = true;
  // asoft-osk= (under the same rule): the keyboard on the screen, whose keys are the keyboard device's.
  if (c->osk < 0) c->osk = from_image.osk;          // a command line's asoft-osk=0 wins over the set's 1
  if (!c->osk_style) c->osk_style = from_image.osk_style;
  if (c->osk > 0) c->keyboard = true;
  if (!strcmp(c->display2, "auto")) strcpy(c->display2, from_image.display2);
  // asoft-mac-model= and asoft-mac-chip= (under the same rule): an image set's identity as About This Mac shows it.
  if (!*c->mac_model) strcpy(c->mac_model, from_image.mac_model);
  if (!*c->mac_chip) strcpy(c->mac_chip, from_image.mac_chip);
  if (!c->scale) c->scale = from_image.scale ? from_image.scale : c->port_scale ? c->port_scale : 3;
  if (c->scale_fixup < 0) c->scale_fixup = from_image.scale_fixup < 0 ? 1 : from_image.scale_fixup;
  if (c->ios16_fixup < 0) c->ios16_fixup = from_image.ios16_fixup < 0 ? 1 : from_image.ios16_fixup;
  if (!*c->ios16_serial) strcpy(c->ios16_serial, from_image.ios16_serial);
  if (c->display_fixup < 0) c->display_fixup = from_image.display_fixup < 0 ? 1 : from_image.display_fixup;
  if (c->render_fast < 0) c->render_fast = from_image.render_fast < 0 ? 0 : from_image.render_fast;
  if (c->rotate < 0) c->rotate = from_image.rotate < 0 ? 0 : from_image.rotate;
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

bool xh_monitor_report(const void *message, size_t length, xh_panel_mode *monitor)
{
  struct { char magic[4]; uint32_t width, height, hz, unused; } m;
  if (length != sizeof m) return false;
  memcpy(&m, message, sizeof m);
  if (memcmp(m.magic, "XHDE", 4) || !m.width || !m.height || m.width > 16384 || m.height > 16384) return false;
  *monitor = (xh_panel_mode){ m.width, m.height, m.hz };
  return true;
}

bool xh_display2_choose(const xh_config *c, const xh_panel_mode *monitor, xh_panel_mode *out)
{
  unsigned w = 0, h = 0, hz = monitor && monitor->hz >= 24 && monitor->hz <= 240 ? monitor->hz : 60;
  char tail;
  if (!strcmp(c->display2, "off")) return false;
  if (sscanf(c->display2, "%ux%u%c", &w, &h, &tail) != 2) {
    // auto with no monitor at the start: the second display exists all the same, not connected, at 1920x1080 (a monitor plugged
    // in later is told to the guest as a hot plug; the helper scales this frame to it).
    if (!monitor || !monitor->width || !monitor->height) { *out = (xh_panel_mode){ 1920, 1080, 60 }; return true; }
    w = monitor->width;
    h = monitor->height;
    while ((uint64_t)w * h > 2560ull * 1440 && w > 2 && h > 2) { w /= 2; h /= 2; }
    w = (w + 1) & ~1u;
    h = (h + 1) & ~1u;
  }
  *out = (xh_panel_mode){ w, h, hz };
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
  // rotate=90/270: the guest's picture lies across the panel (the phone held sideways), so the panel's mode is turned:
  // 1440x3120 gives a 3120x1440 frame. A width or height given here is the frame's own and is taken as it is.
  if (c->rotate == 90 || c->rotate == 270) { unsigned w = mode.width; mode.width = mode.height; mode.height = w; }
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

bool xh_render_fast_foldable(const char *build) { return build && !strcmp(build, "24C69"); }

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

int xh_display_ppi_boot_args(char *args, size_t size, unsigned ppi)
{
  char add[40];
  if (!ppi || has_switch(args, "asoft-display-ppi")) return 0;
  snprintf(add, sizeof add, "%sasoft-display-ppi=%u", *args ? " " : "", ppi);
  if (strlen(args) + strlen(add) >= size) return -1;
  strcat(args, add);
  return 0;
}

// asoft-gpu=remote: the 2D device takes half-float resources (virtio_gpu.c), and the kernel offers half-float frames to it only when
// told so (asoft-half-2d=1, OneiOSDisplay.cpp): an older engine never says it, and refuses them. iOS 27's render server writes those
// frames already encoded for the panel, so they go as 'RGhA', shown as they are: sheng-fb-half=2 (NativeLegacyDisplay's default, 1,
// offers them as linear 'RGhL', which this device encodes as sRGB once more: a washed-out picture, red icons pink; G1 run 14 on the
// S25, 2026-12-15, whose screenshot decoded once matched the Turnip run's colours). Each added once; a given value stays. On -1 (no
// room) args is as it was.
int xh_half2d_boot_args(char *args, size_t size)
{
  static const char *const keys[] = { "asoft-half-2d", "sheng-fb-half" }, *const values[] = { "1", "2" };
  char work[1024];
  size_t n = strlen(args);
  if (n >= sizeof work) return -1;
  memcpy(work, args, n + 1);
  for (unsigned i = 0; i < 2; i++) {
    if (has_switch(work, keys[i])) continue;
    size_t len = strlen(work);
    int add = snprintf(work + len, sizeof work - len, "%s%s=%s", len ? " " : "", keys[i], values[i]);
    if (add < 0 || len + (size_t)add >= size || len + (size_t)add >= sizeof work) return -1;
  }
  memcpy(args, work, strlen(work) + 1);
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

// The camera: CMCapture in a virtual machine (kern.hv_vmm_present) takes an external camera to replace the built-in ones and drops
// every back stream of the device (OneiOS read it in 24A446: -[BWFigCaptureDevice initWithFigCaptureDevice:deviceID:]). On 24C69 the
// back devices end the same way: "Failed to open streams for device Back Camera", -12780, a black Magnifier (S25, 2026-12-23).
int xh_camera_boot_args(char *args, size_t size)
{
  return list_switch_add(args, size, "owner-hide-vmm", NULL, "cameracaptured");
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
// The iPhone Duo (iPhone19,4) has its own OS and shared cache (arm64e.x1: dyld_shared_cache_arm64e_x1.NN), and its build numbers
// are also an iPhone 18's (24C69), so its lists are keyed by build and model. Every entry below was read in the Duo's 24C69 files.
const char *xh_fixup_build(const char *build, const char *model)
{
  if (build && model && !strcmp(build, "24C69") && !strcmp(model, "iPhone19,4")) return XH_BUILD_DUO_24C69;
  return build;
}

// All of the entries or none.
static unsigned fixups_append(const char *const *entries, unsigned count, char *list, unsigned length, unsigned size)
{
  unsigned total = 0;
  for (unsigned i = 0; i < count; i++) total += (unsigned)strlen(entries[i]) + 1;
  if (length + total > size) return length;
  for (unsigned i = 0; i < count; i++) {
    unsigned n = (unsigned)strlen(entries[i]) + 1;
    memcpy(list + length, entries[i], n);
    length += n;
  }
  return length;
}
#define FIXUPS_APPEND(a) fixups_append(a, sizeof a / sizeof *a, list, length, size)

unsigned xh_baseband_fixups(const char *build, char *list, unsigned length, unsigned size)
{
  // The Duo's: the same three functions. shouldBoot() is at 0x1ce5773b0 and sGetProvisioningProfileSupport at 0x1ce589b54
  // (subcache 19); the ticket getter is at 0x100091f0c of its CommCenter, the same words and the same field (0x31a).
  static const char *const fixups_duo[] = {
    "dyld_shared_cache_arm64e_x1.19,61773b0,c8fc0fb008211991,00008052c0035fd6",   // shouldBoot: adrp; add -> mov w0,#0; ret
    "dyld_shared_cache_arm64e_x1.19,6189b54,084801511f210271,00008052c0035fd6",   // provisioning: sub; cmp -> mov w0,#0; ret
    "CommCenter,91f0c,00684c39,20008052",
  };
  static const char *const fixups_24A446[] = {
    "dyld_shared_cache_arm64e.19,4fb23f0,28f60cf008211f91,00008052c0035fd6",
    "dyld_shared_cache_arm64e.19,4fc4e68,084801511f210271,00008052c0035fd6",
    "CommCenter,93520,00684c39,20008052",                                         // is_postponement_ticket_available getter: ldrb -> mov w0,#1
  };
  if (build && !strcmp(build, XH_BUILD_DUO_24C69)) return FIXUPS_APPEND(fixups_duo);
  if (!build || strcmp(build, "24A446")) return length;
  return FIXUPS_APPEND(fixups_24A446);
}

// CADisplay and the render server's start. +[CADisplay displays] (QuartzCore's query_displays, 24A446) asks backboardd for the
// display list (_CASGetDisplays, a MIG call) in a loop: the answer 0xfb294002 or MIG_SERVER_DIED asks again every 0.5 s until
// CAHostTimeWithTime(5.0) has passed; any other non-zero answer, or the passed time, logs "CoreAnimation: Unable to query
// displays from server (%d)" and calls abort(). chronod is started at boot by a launchd event (RunAtLoad is off; LaunchEvents
// of keybagd, LaunchServices, notifyd), loads ChronoKit, and reaches UIScreen's +initialize (SwiftUI EnvironmentValues in
// DefaultEnvironmentProvidingFactory) while backboardd is still starting its render server and GPU contexts, which takes 2 to
// 29 s after backboardd's first framebuffer open on the S25 (and 30+ s on the PC bench). The abort (EXC_CRASH, namespace 2 code 6,
// svc #0x80 with x16 = 328) happens within 0.7 s (before or after) of backboardd's second framebuffer open, the moment the display becomes
// ready, in 16 of 22 recorded boots; launchd starts chronod again 3 s later and the second one finds the server.
// Two fixups, both in the cache file .01 (QuartzCore):
//  - 0x1844ea868 (offset 0x40ea868) `fmov d0, #5.0` -> `fmov d0, #30.0`: the wait is 30 s;
//  - 0x1844ea90c (offset 0x40ea90c) `cbnz w19, <abort>` -> `cbnz w19, <wait and ask again>`: every non-zero answer is asked again
//    until the wait has passed, not only the two the code knows (a zero answer goes on as before).
// A server that never answers still ends in the same abort, 30 s later.
unsigned xh_display_fixups(const char *build, char *list, unsigned length, unsigned size)
{
  // The Duo's query_displays is the same loop at 0x1843758f8 (PAuth_LR around it): the 5.0 at 0x18437593c, the branch to abort
  // at 0x1843759e0, the wait-and-ask-again 0x40 bytes before it as in 24A446.
  static const char *const fixups_duo[] = {
    "dyld_shared_cache_arm64e_x1.01,3f7593c,0090621e,00d0671e",
    "dyld_shared_cache_arm64e_x1.01,3f759e0,332d0035,13feff35",
    // CA::OGL::MetalContext::get_surface, 0x1842ef58c, `tbnz w8, #2, ...`: without framebuffer compression the render server asks for a texture
    // that the GPU turns (MTLTextureDescriptor.rotation 3: 2853x2007 over the inner panel's 2007x2853 surface), which Vulkan does not have; every
    // frame of the inner panel was refused and it stayed black. A nop takes the path of a device with compression: CoreAnimation turns it itself.
    "dyld_shared_cache_arm64e_x1.01,3eef58c,88101037,1f2003d5",
    // BSUIMappedImageCache (BaseBoardUI): one live cache for an identifier, an assertion otherwise. PosterBoard's lock screen drops its snapshot
    // when the inner panel turns and opens the cache of the same identifier again at once, while the block that removes the old one's files still
    // holds the old cache; when the removal is slower than that, SpringBoard ends with SIGTRAP and starts again. Two words: the second cache is let
    // in (0x1bbb7d050, `tbnz w0, #0, <assert>` -> nop), and in dealloc the identifier that is already gone is no error (0x1bbb8969c,
    // `tbz w0, #0, <assert>` -> to the unlock at 0x1bbb8971c). The removal makes the directory again; at worst a snapshot is drawn once more.
    "dyld_shared_cache_arm64e_x1.15,377d050,80160037,1f2003d5",
    "dyld_shared_cache_arm64e_x1.15,378969c,e00c0036,00040036",
  };
  static const char *const fixups_24A446[] = {
    "dyld_shared_cache_arm64e.01,40ea868,0090621e,00d0671e",    // fmov d0, #5.0 -> fmov d0, #30.0
    "dyld_shared_cache_arm64e.01,40ea90c,332d0035,13feff35",    // cbnz w19, abort -> cbnz w19, retry
  };
  if (build && !strcmp(build, XH_BUILD_DUO_24C69)) return FIXUPS_APPEND(fixups_duo);
  if (!build || strcmp(build, "24A446")) return length;
  return FIXUPS_APPEND(fixups_24A446);
}
// VirtualAudio.plugin, audiomxd's router. With an identity tree AVGestalt knows the camera model (/product product-id) and says that it records
// as a webcam; VirtualAudio then wants a DSP list for that, which it does not build for a virtual device: "Precondition failure:
// webcamRecordingDSPList", VA Init Status 1, "VirtualAudio PlugIn is not initialized yet" at every use, no sound. The answer (`mov x23, x0` at
// 0x16d550, after AVGestaltGetBoolAnswer) becomes 0, what a machine without an identity tree gets.
unsigned xh_audio_fixups(const char *build, char *list, unsigned length, unsigned size)
{
  static const char *const fixups_duo[] = {
    "VirtualAudio,16d550,f70300aa,170080d2",   // mov x23, x0 -> mov x23, #0
  };
  if (build && !strcmp(build, XH_BUILD_DUO_24C69)) return FIXUPS_APPEND(fixups_duo);
  return length;
}
unsigned xh_scale_fixups(const char *build, unsigned scale, char *list, unsigned length, unsigned size)
{
  static const char *const fixups_24A446_3x[] = {
    "dyld_shared_cache_arm64e.01,40b17a8,49008052,69008052",                    // mov w9, #2 -> mov w9, #3
    "dyld_shared_cache_arm64e.01,40b17bc,280080520895889a,680080521f2003d5",    // mov w8, #1; cinc x8, x8, hi -> mov w8, #3; nop
  };
  // The Duo's -[CADisplayMode preferredScale] (0x18433d664): the virtual device's floor is one CSSC word there, umax w8,w8,#2.
  // It becomes mov w8,#3 and not umax #3: CSSC is emulated from a SIGILL on a CPU without it, and the mode's own field is
  // never above 3. The height test below it is word for word 24A446's (the cover's 2034 pixels would answer @2x).
  static const char *const fixups_duo_3x[] = {
    "dyld_shared_cache_arm64e_x1.01,3f3d6b0,0809c411,68008052",                    // umax w8, w8, #2 -> mov w8, #3
    "dyld_shared_cache_arm64e_x1.01,3f3d6c0,280080520895889a,680080521f2003d5",    // mov w8, #1; cinc x8, x8, hi -> mov w8, #3; nop
  };
  // render=fast on the Duo, both panels at @2x: 932x1356 and 1338x1902 for 1398x2034 and 2007x2853. preferredScale answers 2 for both.
  // SystemStatusUI (subcache 36) is the only library of the cache that compares the panels' widths in pixels (every 1398, 2007, 2034 and
  // 2853 in it was looked at): +[STUIStatusBarVisualProvider_AxisAlignableSplit visualProviderSubclassForScreen:visualProviderInfo:],
  // 0x22730c4d8, takes the class whose width is the screen's to 0.0001. Without a match the status bar falls back to one of an iPhone with
  // an island, and that one's window takes the home screen's taps. The cover's class (V68Cover) multiplies its width in points by 3 in two
  // places; the inner panel's (AxisAlignableSplit2007) has the constant 2007.0 and says that its measures are of a scale of 3.
  static const char *const fixups_duo_2x[] = {
    "dyld_shared_cache_arm64e_x1.01,3f3d6b0,0809c411,48008052",                    // umax w8, w8, #2 -> mov w8, #2 (no CSSC to emulate)
    "dyld_shared_cache_arm64e_x1.01,3f3d6c0,280080520895889a,480080521f2003d5",    // mov w8, #1; cinc x8, x8, hi -> mov w8, #2; nop
    "dyld_shared_cache_arm64e_x1.36,6f14c74,0110611e,0110601e",                    // V68Cover nativeDisplayWidth: fmov d1, #3.0 -> #2.0
    "dyld_shared_cache_arm64e_x1.36,6f14cac,0110611e,0110601e",                    // V68Cover matchesNativeDisplayWidth: the same
    "dyld_shared_cache_arm64e_x1.36,6f14da4,0010611e,0010601e",                    // Split2007 referenceScreenScale: fmov d0, #3.0 -> #2.0
    "dyld_shared_cache_arm64e_x1.36,6f14dac,680500f0003540fd,48a780520001631e",    // Split2007 nativeDisplayWidth: ldr d0, =2007.0 -> mov w8, #1338; ucvtf d0, w8
  };
  if (scale == 3 && build && !strcmp(build, XH_BUILD_DUO_24C69)) return FIXUPS_APPEND(fixups_duo_3x);
  if (scale == 2 && build && !strcmp(build, XH_BUILD_DUO_24C69)) return FIXUPS_APPEND(fixups_duo_2x);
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

// macOS's kernel has the same scaling from macOS-DroidVM, under the boot argument timebase-hz. It has to be told whenever user space gets
// the fixups below: else the kernel keeps the counter's rate and mach_absolute_time runs ahead of it.
int xh_timebase_macos_args(char *args, size_t size, uint64_t guest_hz)
{
  char add[48];
  if (has_switch(args, "timebase-hz")) return 0;
  snprintf(add, sizeof add, "%stimebase-hz=%llu", *args ? " " : "", (unsigned long long)guest_hz);
  if (strlen(args) + strlen(add) >= size) return -1;
  strcat(args, add);
  return 0;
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

// asoft-boot-utc=S: the UTC second at which the host's counter read 0 (now less the counter's age), for a guest without a hardware clock: iOS 7's timed adds
// the counter to it. Both go on while the guest is off, and nothing in the guest sets either. 0, or -1: no room.
int xh_boot_utc_args(char *args, size_t size, uint64_t utc, uint64_t counter, uint64_t hz)
{
  char add[48];
  if (has_switch(args, "asoft-boot-utc") || !hz || utc < counter / hz) return 0;
  snprintf(add, sizeof add, "%sasoft-boot-utc=%llu", *args ? " " : "", (unsigned long long)(utc - counter / hz));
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
  // Where the function's sixteen words are: the subcache that holds _mach_absolute_time and the file offset of its ldrb of the
  // commpage's timebase type (the instruction after the four that build the commpage address). The words are the same in every
  // build of this OS line; each build gets its own entry once its cache has been read (watchOS 24S118: libsystem_kernel at
  // 0x18c0d280c in dyld_shared_cache_arm64e.03, subcache base 0x188400000, so 0x3cd281c).
  static const struct { const char *build, *subcache; uint32_t offset; } where[] = {
    { "24A446", "dyld_shared_cache_arm64e.40", 0x7af8e64 },
    { XH_BUILD_DUO_24C69, "dyld_shared_cache_arm64e_x1.42", 0x5df2e40 },   // 0x23e1f2e30, the same words
    { "24S118", "dyld_shared_cache_arm64e.03", 0x3cd281c },
    { "24N120", "dyld_shared_cache_arm64e.71", 0x6761a10 },   // visionOS: 0x2beb61a10, subcache base 0x2b8400000, the same words
    { "26B131", "dyld_shared_cache_arm64e.01", 0x14809c },    // macOS: 0x18054809c, subcache base 0x180400000, the same words
  };
  const char *subcache = NULL;
  uint32_t base = 0;
  for (unsigned i = 0; build && i < sizeof where / sizeof *where; i++)
    if (!strcmp(build, where[i].build)) { subcache = where[i].subcache; base = where[i].offset; }
  if (!subcache || scale.num == scale.den || !scale.num || !scale.den || scale.num > 0xffff || scale.den > 0xffff) return length;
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
    int n = snprintf(entries[i], sizeof entries[i], "%s,%x,", subcache, base + 16 * i);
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

// ---- an iOS 16 userland (iPhone X, iOS 16.7.16, build 20H392) on the 24A446 kernel ---------------------------------------------------
// Everything here is keyed by the image set's build and does nothing for any other (iOS 27 24A446, watchOS 24S118, macOS). Ported from
// OneiOS's iOS 16.5 (20F66) runtime (Akshay CM, config.rs IOS16_BOOT_ARGS, ios16_fixups, the image's xnuhost.conf of roottweak) and
// re-derived for 20H392: every text fixup below was read in 20H392's own binaries (kernel/IOS16.md of asoft-hosted has the evidence).
bool xh_ios16_build(const char *build) { return build && !strcmp(build, XH_IOS16_BUILD); }
bool xh_ios7_build(const char *build) { return build && !strcmp(build, XH_IOS7_BUILD); }
bool xh_plain_arm64_userland(const char *build) { return xh_ios16_build(build) || xh_ios7_build(build); }

// iOS 27's Sandbox, at exec (its cred_label_update_execve hook, 24A446: 0xfffffe000a8f13ac): a program of the static trust cache that names no
// profile gets the built-in one called like its file ("protobox"): iOS 7's SpringBoard, locationd, passd... get the rules written for
// iOS 27's programs of those names, and the first refusal (dyld's F_ADDFILESIGS_RETURN: EPERM, "Library not loaded") ends them. On iOS 7 these
// ran with no profile; backboardd and lockdownd, whose names have none, run so here. For an iOS 7 set the look-up answers "no such profile":
// its `bl` becomes `mov x0, #0`. A profile the program names itself (seatbelt-profiles) is another path and stays.
// The words around the call, which are the same in no other place of the kernel: found exactly once, or nothing is changed.
static uint32_t *ios7_sandbox_name(uint32_t *w, size_t n, size_t i)
{
  if (i + 6 > n || w[i] != 0x385ffd09u || w[i + 1] != 0x7100bd3fu || w[i + 2] != 0x54ffffa1u || w[i + 3] >> 26 != 0x25u || w[i + 4] != 0xf9003be0u || w[i + 5] != 0xf9402be8u) return NULL;
  return w + i + 3;
}

// Drivers: iOS 27's platform profile refuses iOS 7's programs, which name no profile, the panel ("IOUC IOMobileFramebufferUserClient failed MACF in
// process backboardd"), IOSurface, the power root domain, audio. (Under iOS 27's profile "backboardd", as iOS 16 runs it, iOS 7's backboardd is killed
// at _audit_session_self.) The kernel's native_sandbox_grant (IOUserClient.cpp) lets a driver name the programs that may open it past the sandbox. For
// an iOS 7 set a driver that names "*" stays open to all; for the others the function's "no list" branch, which only logs about AGX*, decides:
// IOSurfaceRoot and IOPMrootDomain yes; any other to backboardd, SpringBoard, MobileGestaltHelper and mediaserverd only.
// In: x0 = the class name, sp + 0x20 = the program's name (33 bytes); eight characters of each are compared.
static uint32_t *ios7_driver_grant(uint32_t *w, size_t n, size_t i)
{
  if (i < 17 || i + 9 > n || w[i] != 0x7100fedfu || w[i + 1] != 0x54001a4cu || w[i + 4] != 0xaa0003f4u || w[i + 5] != 0x52800062u || w[i + 6] >> 26 != 0x25u ||
      w[i + 7] != 0x35001980u || w[i + 8] != 0x110006c8u || w[i - 17] != 0x360006c0u) return NULL;   // the last: tbz after isEqualTo("*")
  return i + 7 + 0xcc + 1 <= n && w[i + 7 + 0xcc] == 0x52800000u ? w + i - 2 : NULL;       // its cbnz goes to `mov w0, #0`, the epilogue after it
}

// The platform profile: rules for every process, whatever its own profile. iOS 27's ask for entitlements iOS 7's programs do not have: mkdir of
// Library/Calendar and Library/SMS is EPERM for SpringBoard (EventKit then finds no place for its database and aborts it), assetsd may not write
// its own database. sb_evaluate takes the platform's verdict with one call and the process's with another after it: for an iOS 7 set the first answers
// "allowed" (0). The profile stays loaded: the evaluator panics on an empty one.
// The call is blraa x8, x24, or blr x8 in the kernel depac has made plain (a CPU without PAC).
static uint32_t *ios7_platform_profile(uint32_t *w, size_t n, size_t i)
{
  if (i + 6 > n || w[i] != 0xaa1603e0u || (w[i + 1] != 0xd73f0918u && w[i + 1] != 0xd63f0100u) || w[i + 2] != 0xaa0003e1u || w[i + 3] != 0xd2c28028u || w[i + 4] != 0x8a080008u || w[i + 5] != 0xd2c08009u) return NULL;
  return w + i + 1;
}

// The event services (touch screen, keys): iOS 7's IOHIDServiceCreate asks for a plug-in of type 0516B563-... (kIOHIDServicePlugInTypeID) in the service's IOCFPlugInTypes.
// iOS 7's kernel names IOHIDLib.plugin for it; iOS 27's list has two other types only (its own HID library needs none), so no service is ever made: no touch, no
// side key. In the text of IOHIDFamily's personality for IOHIDEventService the type of a HID *device* (FA12FA38-..., nothing asks an event service for it) gives its place.
static char *ios7_event_plugin(char *image, size_t size)
{
  static const char type[] = "FA12FA38-6F1A-11D4-BA0C-0005028F18D5", provider[] = "<string>IOHIDEventService</string>", client[] = "<string>IOHIDEventServiceUserClient</string>";
  char *found = NULL, *end = image + size;
  for (char *p = image; (p = memmem(p, (size_t)(end - p), type, sizeof type - 1)); p += sizeof type - 1) {
    size_t before = p - image > 700 ? 700 : (size_t)(p - image), after = end - p > 400 ? 400 : (size_t)(end - p);
    if (!memmem(p - before, before, provider, sizeof provider - 1) || !memmem(p, after, client, sizeof client - 1)) continue;
    if (found) return NULL;
    found = p;
  }
  return found;
}

int xh_ios7_kernel(const char *build, void *image, size_t size)
{
  if (!xh_ios7_build(build)) return 0;
  uint32_t *w = image, *name = NULL, *grant = NULL, *platform = NULL;
  for (size_t i = 0, n = size / 4; i < n; i++) {
    uint32_t *a = ios7_sandbox_name(w, n, i), *b = ios7_driver_grant(w, n, i), *c = ios7_platform_profile(w, n, i);
    if ((a && name) || (b && grant) || (c && platform)) return -1;
    if (c) platform = c;
    if (a) name = a;
    if (b) grant = b;
  }
  char *plugin = ios7_event_plugin(image, size);
  if (!name || !grant || !platform || !plugin) return -1;
  memcpy(plugin, "0516B563-B15B-11DA-96EB-0014519758EF", 36);
  *platform = 0xd2800000u;              // mov x0, #0
  *name = 0xd2800000u;                  // mov x0, #0
  // ldr x8, [x0] ; adr x9, table ; two of the table against x8 ; ldr x8, [sp, #0x20] ; four more ; cset w0, eq ; b out
  static const uint32_t code[] = {
    0xf9400008u, 0x100001e9u, 0xa8c12d2au, 0xeb0a011fu, 0xfa4b1104u, 0x54000120u, 0xf94013e8u, 0xa8c12d2au,
    0xeb0a011fu, 0xfa4b1104u, 0x54000080u, 0xa9402d2au, 0xeb0a011fu, 0xfa4b1104u, 0x1a9f17e0u, 0x14000000u
  };
  static const char table[] = "IOSurfacIOPMrootbackboarSpringBoMobileGemediaser";
  uint32_t *no = grant + 9 + 0xcc;
  memcpy(grant, code, sizeof code);
  grant[15] |= (uint32_t)(no + 1 - (grant + 15)) & 0x3ffffff;
  memcpy(grant + 16, table, sizeof table - 1);
  grant[-15] = 0x36000060u;             // a list that is not "*": to the branch above as well
  return 1;
}

// iOS 16 on the same Sandbox: its programs name their profiles (seatbelt-profiles) and get iOS 27's of the same names, which do not know them: Safari may
// not write its own container (cookies, caches, tmp), WebContent may not set its threads' exception ports (it ends itself) nor ask mobilegestalt,
// the render server and the notification centre (the page stays white), Calendar and the Spotlight extensions may not read their own containers (S25,
// 2026-12-29, iOS's log). Every program of the set is Apple's. sb_evaluate's two verdicts for an iOS 16 set: the platform's is "allowed", as for iOS 7,
// and every process goes the way of one without a profile (cbz x21 behind it becomes b). The labels stay: the containers' paths are read from them.
// 1 changed, 0 another build, -1 the place was not found once: nothing is changed.
int xh_ios16_kernel(const char *build, void *image, size_t size)
{
  enum { OWN = 21, SKIP = 0x56 };       // from the platform's call to the test of the process's own profile; from there to the way behind both
  if (!xh_ios16_build(build)) return 0;
  uint32_t *w = image, *platform = NULL;
  size_t n = size / 4;
  for (size_t i = 0; i < n; i++) {
    uint32_t *c = ios7_platform_profile(w, n, i);
    if (c && platform) return -1;
    if (c) platform = c;
  }
  if (!platform || (size_t)(platform - w) + OWN + SKIP + 1 > n) return -1;
  // cbnz w8, denied ; cbz x21, behind ; ... behind: ldr x8, [sp, #0x18]
  if (platform[OWN - 1] != 0x35000ba8u || platform[OWN] != 0xb4000ad5u || platform[OWN + SKIP] != 0xf9400fe8u) return -1;
  *platform = 0xd2800000u;              // mov x0, #0
  platform[OWN] = 0x14000000u | SKIP;   // b behind
  return 1;
}

// /product product-id of D22AP (DeviceTree.d22ap of the 20H392 restore file; the same 20 bytes are entry 36 of 20H392's libMobileGestalt
// table of products, which finds the product by it: without it MGGetProductType is -1, there is no model name and bluetoothd's chip
// factory dies on a null chip).
const uint8_t xh_ios16_product_id[20] = {
  0xfd, 0x07, 0x9b, 0x29, 0x81, 0x44, 0xa7, 0xde, 0xb4, 0xd7, 0xc8, 0x7f, 0xef, 0x3e, 0xb4, 0x74, 0xd8, 0xf0, 0xe7, 0xeb,
};

bool xh_ios16_serial_ok(const char *serial)
{
  size_t n = strlen(serial);
  if (n < 8 || n > 20) return false;
  for (size_t i = 0; i < n; i++)
    if (!((serial[i] >= 'A' && serial[i] <= 'Z') || (serial[i] >= '0' && serial[i] <= '9'))) return false;
  return true;
}

// The kernel's oneios-disable-jobs list holds 255 characters (hosted 0053: labels[256]).
#define XH_IOS16_JOBS_MAX 255
// The longest boot-args line that kern.bootargs hands over to a reader with a 608-byte buffer (watchdogd), NUL included.
#define XH_BOOTARGS_SYSCTL_MAX 607

// Takes the word oneios-disable-jobs=... out of an iOS 16 line; false: there is none. The list main() puts there for a guest without a modem
// (129 characters) names launchd jobs of iOS 27.
static bool ios16_drop_jobs(char *work)
{
  for (char *v = work; (v = strstr(v, "oneios-disable-jobs=")); v++) {
    if (v != work && v[-1] != ' ') continue;
    char *e = v + strcspn(v, " ");
    if (*e) e++;
    memmove(v, e, strlen(e) + 1);
    if (v > work && !*v && v[-1] == ' ') v[-1] = 0;
    return true;
  }
  return false;
}

static size_t list_value_length(const char *args, const char *key)
{
  size_t k = strlen(key);
  for (const char *p = args; (p = strstr(p, key)); p += k)
    if ((p == args || p[-1] == ' ') && p[k] == '=') return strcspn(p + k + 1, " ");
  return 0;
}

// `metal`: the image set carries the Metal add-on and the engine does not run 2D only. The iOS 16 words then leave out oneios-gpu-metal=0 (it
// beats droidvm-gpu-metal in oneios_adreno_wanted and keeps the accelerator unpublished: no plug-in is ever asked for) and name the words the
// Metal path reads from the engine's own default list (config.c, "if (!*c->boot_args)"), which a boot-args= line of an image set replaces:
// native-source-storage=1 vgpu-3d=1 droidvm-gpu-metal=1 (without vgpu-3d the guest takes the legacy 0x4147 route, where Metal finds no device:
// watchOS, 2026-12-13), no droidvm-gpu-clients word (the kernel's default is every process, as on iOS 27 and watchOS: Metal in every
// process; a conf or --set that names a list narrows it), asoft-memlimit=backboardd:900,*:96 (kernel 0161: backboardd's footprint line
// at every 100 MB step, and a floor of 96 MB under every positive memory limit of every process, "*": iPhone10,3's jetsam properties give
// widget extensions hard limits of 30-32 MB and the daemons 6-60 MB, which a Metal device per process can cross: watchOS' iconservicesagent
// died three times at its 7 MB with a Turnip device. A named entry and "*" both apply, the larger wins; 96 MB is a ceiling, nothing is
// reserved; backboardd has no hard limit on iPhone10,3).
static int ios16_boot_args(const char *build, char *args, size_t size, char *added, size_t added_size, unsigned *skipped, bool metal);
int xh_ios16_boot_args(const char *build, char *args, size_t size, char *added, size_t added_size, unsigned *skipped)
{
  return ios16_boot_args(build, args, size, added, added_size, skipped, false);
}

static int ios16_boot_args(const char *build, char *args, size_t size, char *added, size_t added_size, unsigned *skipped, bool metal)
{
  // What each hosted patch reads (kernel/asoft-patches/series): 0140 registered ports (also the default of 0148's port policy and
  // 0149's arm64 slices), ool_port_array_enforced (the kernel's own tunable: iOS 16 sends its ports in the old
  // out-of-line form), the GPU accelerator off (iOS 16's stock Metal opens AGXAccelerator as an IOGPU client the hosted Adreno refuses;
  // without it CoreAnimation draws on the CPU), 0143's exec skip, 0145 touch, 0146 configd's entitlement, 0147 LaunchServices' database.
  static const char *const words[] = {
    "oneios-legacy-registered-ports=1",
    "oneios-legacy-bootstrap-replies=1",   // boot i3: notifyd (iOS 16.7) sends to launchd's bootstrap port with a plain reply port: EXC_GUARD flavor 10, subcode 1, 241 respawns
    "ool_port_array_enforced=0",
    "oneios-gpu-metal=0",
    "oneios-mac-exec-skip=mediaserverd,TVRemoteConnectionService",
    "oneios-hid16=1",
    // IOHIDFamily's own boot argument (IOHIDEventServiceUserClient::start): the touch screen's event queue (page 0x0d, usage 4)
    // sends its data-available notification at every event, not only when the queue was empty. 0145 rewrites a queued event
    // into iOS 16's layout inside that notification; an event written to a queue that still held unread ones got no
    // notification, so backboardd, draining the queue, took it in iOS 27's layout and found no finger in it. A lift lost this way
    // leaves the gesture stuck until the next touch (live session 2026-12-16, S25).
    "hidq_force_usage_pair=0xd0004",
    "oneios-grant=configd:com.apple.networking.ionetworkstack.user-client",
    "oneios-ls-keep=3",
    "asoft-bootargs-clip=1",            // kernel 0151: kern.bootargs is cut for a reader with a small buffer (watchdogd's 608 bytes)
    "asoft-brk-text=1",                 // kernel 0152: a user breakpoint (libxpc's _xpc_api_misuse) says its reason
    "allow_legacy_mach_msg=1",          // the kernel's own DEVELOPMENT tunable: the legacy mach_msg trap iOS 16 libsystem still has
  };
  // Idle jobs that cost an A56-class CPU its time; the ones 20H392 has, most useful first.
  static const char *const jobs[] = {
    "com.apple.suggestd", "com.apple.spotlightknowledged", "com.apple.corespotlightservice", "com.apple.siriknowledged",
    "com.apple.tipsd", "com.apple.gamed", "com.apple.followupd", "com.apple.tailspind",
  };
  if (added_size) *added = 0;
  if (skipped) *skipped = 0;
  if (!xh_ios16_build(build)) return 0;
  char work[1024];
  size_t n = strlen(args);
  if (n >= sizeof work || size > sizeof work) return -1;
  memcpy(work, args, n + 1);
  char names[512] = "";
  static const char *const metal_words[] = {
    "native-source-storage=1", "vgpu-3d=1", "droidvm-gpu-metal=1", "asoft-memlimit=backboardd:900,*:96",
    // No oneios-iouc trace (kernel 0029) here: the kernel's command line holds 1024 bytes, and the S25's line (the set's conf, the app's
    // boot-args-add, the display's, the baseband's and these) reached it once hidq_force_usage_pair came in (2026-12-16: "no room in the
    // boot arguments", exit 2). The trace is a diagnostic; a conf or --set that wants it can still name it.
  };
  const unsigned nwords = sizeof words / sizeof *words, nmetal = metal ? sizeof metal_words / sizeof *metal_words : 0;
  for (unsigned i = 0; i < nwords + nmetal; i++) {
    const char *word = i < nwords ? words[i] : metal_words[i - nwords];
    if (metal && !strcmp(word, "oneios-gpu-metal=0")) continue;
    const char *eq = strchr(word, '=');
    char name[48];
    size_t len = (size_t)(eq - word);
    memcpy(name, word, len);
    name[len] = 0;
    if (has_switch(work, name)) continue;
    size_t w = strlen(word);
    // The list goes as soon as a word needs its room, not after the last one: with asoft-display-ready=1 and asoft-vm-16k=1 in the line the
    // S25's start ended here (2026-12-29, exit 2) before the list was looked at below.
    if (strlen(work) + 1 + w >= size && (!ios16_drop_jobs(work) || strlen(work) + 1 + w >= size)) return -1;
    if (*work) strcat(work, " ");
    strcat(work, word);
    if (strlen(names) + len + 2 < sizeof names) { if (*names) strcat(names, " "); strcat(names, name); }
  }
  // launchd's ExtensionWatchdog. launchd starts a 5 s timer when it spawns an app extension (a widget, a Spotlight importer, a poster) and
  // kills it with SIGKILL, exit reason OS_REASON_LIBXPC code 3 ("extension check-in timeout"), when the process has not checked in by then.
  // On this guest a freshly spawned process does not get to run for seconds in the boot's first minutes: the whole system's non-UI work sits
  // on the E vCPUs (DroidVMCpufreq prefers cluster E for every thread group; the S25's two E vCPUs ran 0% idle with 13-17k traps/s while its
  // two P vCPUs were 60-70% idle, 2026-12-16 M2 log), and the PC's vCPUs get a quarter of a core each. The extension's first thread then sits
  // in dyld's start (thread state TH_RUN, user pc on dyld's entry or in its own chained fixups, 6-12 ms of CPU in 5-8 s: oneios-ubt samples
  // of PC run w3) and is killed there: 24 kills of 11 widget processes in the S25 boot, the same set in every PC boot, never a fault or an
  // abort of the extension's own code. The kill leaves a "Process[N] crashed: NAME. Too many corpses being created." line (kern_exit.c: a
  // corpse for a SIGKILL with a crash-report reason is refused), nothing else; chronod and pkd start the extension again, which then lives
  // only once the system has calmed (the Calendar widget's third start, 150 s later) and the widget draws late. launchd reads
  // launchd_disable_all_timeouts= from kern.bootargs (strstr, no internal-build check) and then has no extension watchdog (and no
  // exit-timeout SIGKILL, which only matters at a shutdown); the older QEMU bench ran with it for the same reason. It goes FIRST in the
  // line, and that is not a matter of taste: launchd reads kern.bootargs with sysctlbyname into a 128-byte stack buffer and only on ENOMEM
  // into a bigger one, and the kernel's clip (0151, asoft-bootargs-clip=1) answers a small reader with the line cut at a word instead of
  // ENOMEM, so launchd sees the first ~127 characters of the line and nothing else. PC run w4 had the word at column 385: 32 kills, as
  // without it; with it first (run w5) the same boot has none.
  if (!has_switch(work, "launchd_disable_all_timeouts")) {
    static const char word[] = "launchd_disable_all_timeouts=1";
    size_t have = strlen(work);
    if (have + 1 + sizeof word - 1 >= size) {
      if (!ios16_drop_jobs(work)) return -1;
      have = strlen(work);
      if (have + 1 + sizeof word - 1 >= size) return -1;
    }
    memmove(work + sizeof word, work, have + 1);
    memcpy(work, word, sizeof word - 1);
    work[sizeof word - 1] = have ? ' ' : 0;
    if (!have) work[sizeof word] = 0;
    if (strlen(names) + sizeof word + 2 < sizeof names) { if (*names) strcat(names, " "); strcat(names, "launchd_disable_all_timeouts"); }
  }
  // kern.bootargs: watchdogd (and others) read it into a 608-byte buffer and abort when it does not fit (ENOMEM: "could not retrieve device boot-args",
  // a panic: boot i2, 903 characters). The baseband's disable-jobs (iOS 27 labels, nothing to do on iOS 16) go first if the line is too long.
  if (strlen(work) > XH_BOOTARGS_SYSCTL_MAX) {
    char *v = strstr(work, "oneios-disable-jobs=");
    if (v && (v == work || v[-1] == ' ')) {
      char *e = v + strcspn(v, " ");
      memmove(v, e, strlen(e) + 1);
      if (v > work && !*v && v[-1] == ' ') v[-1] = 0;
      if (list_switch_add(work, size, "oneios-disable-jobs", "com.apple.accessibility.axassetsd", "com.apple.accessibility.axassetsd")) return -1;
    }
  }
  // MobileGestalt's IsVirtualDevice (kern.hv_vmm_present, the device tree's /defaults/vmm-present = 1) makes iOS 16's libTelephonyUtilDynamic
  // give a device no radio ("Detected virtual device, so treating it as unknown Telephony product"), so capabilities::bb::radio::isMaverick() is
  // false; yet locationd and WirelessRadioManagerd still call qmi::Client::create (libATCommandStudioDynamic), which on that answer logs "Attemping to create
  // a QMI client on a device that does not support it!" and drops the XPC connection it has made without resuming it: libxpc's "Release of last
  // reference on a suspended connection" ends the process (every boot of this set; found with the frames of kernel 0152 in boot i7). A real iPhone
  // answers "not virtual" to its radio daemons; the kernel's owner-hide-vmm hides hv_vmm_present from the processes it names (matched against
  // proc_best_name: the whole name; boot i9 showed that the 16-character "WirelessRadioMan" matches nothing; the baseband=auto|sim list of
  // xh_baseband_boot_args uses the same switch) and says so to these two only.
  {
    char hide_before[1024];
    memcpy(hide_before, work, strlen(work) + 1);
    if (list_switch_add(work, size, "owner-hide-vmm", NULL, "locationd,WirelessRadioManagerd")) return -1;
    if (strcmp(hide_before, work) && strlen(names) + 16 < sizeof names) { if (*names) strcat(names, " "); strcat(names, "owner-hide-vmm"); }
  }
  // oneios-disable-jobs: the jobs that fit the kernel's list (with the baseband's, which main() has added by now) and the line.
  unsigned fitted = 0, left = 0;
  size_t have = list_value_length(work, "oneios-disable-jobs");
  if (!have) have = strlen("com.apple.accessibility.axassetsd");        // the kernel's own default stays
  for (unsigned i = 0; i < sizeof jobs / sizeof *jobs; i++) {
    size_t j = strlen(jobs[i]);
    if (have + 1 + j > XH_IOS16_JOBS_MAX || strlen(work) + 1 + j > XH_BOOTARGS_SYSCTL_MAX) { left++; continue; }
    char one[64];
    memcpy(one, jobs[i], j + 1);
    {   // already in the list (a second call, the image's own list): nothing to add
      const char *v = strstr(work, "oneios-disable-jobs=");
      bool present = false;
      for (const char *q = v ? v + 20 : NULL; q && *q && *q != ' ' && !present;) {
        size_t m = strcspn(q, ", ");
        present = m == j && !memcmp(q, jobs[i], j);
        q += m + (q[m] == ',');
      }
      if (present) continue;
    }
    if (list_switch_add(work, size, "oneios-disable-jobs", "com.apple.accessibility.axassetsd", one)) return -1;
    have += 1 + j;
    fitted++;
  }
  if (fitted && strlen(names) + 22 < sizeof names) { if (*names) strcat(names, " "); strcat(names, "oneios-disable-jobs"); }
  if (skipped) *skipped = left;
  memcpy(args, work, strlen(work) + 1);
  if (added_size) { strncpy(added, names, added_size - 1); added[added_size - 1] = 0; }
  return 0;
}

// The kernel's switches for an iOS 7 set (11D257), each once; one that is named stays as it is. Returns the number added, -1: no room.
int xh_ios7_boot_args(const char *build, char *args, size_t size)
{
  static const char *const words[] = {
    "oneios-legacy-registered-ports=1", "oneios-legacy-bootstrap-replies=1", "ool_port_array_enforced=0", "oneios-gpu-metal=0", "asoft-bootargs-clip=1",
    "asoft-brk-text=1",                                    // as for iOS 16 (ios16_boot_args)
    "ipc_control_port_options=0",                          // iOS 7 sends its task and thread ports in messages
    "task_exc_guard_default=0",                            // its dyld unmaps what it had reserved: EXC_GUARD, flavor 1, in most programs
    "oneios-mac-exec-skip=mediaserverd,librariand,xpcd",   // they name sandbox profiles iOS 27 does not have: Sandbox refuses the exec
    "oneios-hid16=1", "hidq_force_usage_pair=0xd0004",     // touch: iOS 7 reads the 28-byte header and the digitizer event as iOS 16 does
  };
  if (!xh_ios7_build(build)) return 0;
  // Room first: the line holds 1023 characters, and oneios-disable-jobs= (main() put it there for a guest without a modem, 129 of them)
  // names launchd jobs of newer systems. iOS 7's launchd does not read that list: imagent runs with it named there.
  for (char *v = args; (v = strstr(v, "oneios-disable-jobs="));) {
    if (v != args && v[-1] != ' ') { v++; continue; }
    char *end = v + strcspn(v, " ");
    if (*end) end++;
    memmove(v, end, strlen(end) + 1);
  }
  for (size_t n = strlen(args); n && args[n - 1] == ' ';) args[--n] = 0;
  int added = 0;
  for (unsigned i = 0; i < sizeof words / sizeof *words; i++) {
    char name[48];
    const size_t len = (size_t)(strchr(words[i], '=') - words[i]), have = strlen(args), w = strlen(words[i]);
    memcpy(name, words[i], len);
    name[len] = 0;
    if (has_switch(args, name)) continue;
    if (have + 1 + w >= size) return -1;
    if (have) args[have] = ' ';
    memcpy(args + have + (have != 0), words[i], w + 1);
    added++;
  }
  return added;
}

// The three text fixups of 20H392, each found again in its own binary (file offsets in the shared cache's sub-cache files and in
// keybagd; the kernel applies an entry only where the original bytes match, so a wrong one does nothing):
//  - CoreImage, +[CIContext internalGLContextWithOptions:] (0x1949e162c, dyld_shared_cache_arm64.07 + 0xa162c): iOS 16's CoreImage
//    falls back to an OpenGL ES context when MTLCreateSystemDefaultDevice finds no device, and there is no GL here: its dispatch table
//    is zero and glDisable is called through it (SpringBoard died so, after Bold Text). `mov x0, #0; ret` makes the fallback answer no
//    context: -[CIContext initWithOptions:] returns nil, as it does when GL is not usable. The sub-cache offset is the same as 20F66's
//    (0xa162c); the adrp after `mov x3, x2` is not (20F66: ...88512490, 20H392: ...48462490), so 20F66's entry would not match.
//  - QuartzCore, ___CADeviceUseVBL_block_invoke (0x18836d0e4, dyld_shared_cache_arm64.03 + 0x15e1154 = the `cset w8, lo` that ends its
//    hardware-table test): the display link follows the display's vsync notifications (IOMobileFramebuffer) instead of a timer, as with
//    the CA_FORCE_TIMER switch that function reads first. 20F66's offset was 0x15e4684.
//  - keybagd (file offset 0xcf5c, the `cbz x0, +0xc` after the strstr-like call on a 1 KiB string it reads at the start of its
//    "software keystore" test: the function that sets [x20 + 0x4a1] answers true): becomes a nop, so keybagd takes the software keystore
//    path. The same offset as 20F66's, with the same bytes and the same function around it.
unsigned xh_ios16_fixups(const char *build, char *list, unsigned length, unsigned size)
{
  static const char *const fixups_20H392[] = {
    "dyld_shared_cache_arm64.07,a162c,e30302aa48462490,000080d2c0035fd6",
    "dyld_shared_cache_arm64.03,15e1154,e8279f1a,28008052",
    "keybagd,cf5c,600000b4,1f2003d5",
  };
  if (!xh_ios16_build(build)) return length;
  for (unsigned i = 0; i < sizeof fixups_20H392 / sizeof *fixups_20H392; i++) {
    unsigned n = (unsigned)strlen(fixups_20H392[i]) + 1;
    bool have = false;
    for (unsigned at = 0; at < length && !have; at += (unsigned)strlen(list + at) + 1) have = !strcmp(list + at, fixups_20H392[i]);
    if (have) continue;                                       // the image set's xnuhost.conf has it already
    if (length + n > size) break;
    memcpy(list + length, fixups_20H392[i], n);
    length += n;
  }
  return length;
}

// One call for everything an iOS 16 build changes in the configuration, made in boot() once the image set is read (its build is not known
// earlier: main() runs before boot()). Another build: `c` is not touched at all. `added`/`skipped`: see xh_ios16_boot_args.
int xh_ios16_apply(const char *build, xh_config *c, unsigned *fixups_added, char *added, size_t added_size, unsigned *skipped)
{
  if (fixups_added) *fixups_added = 0;
  if (added_size) *added = 0;
  if (skipped) *skipped = 0;
  if (!xh_ios16_build(build)) return 0;
  if (ios16_boot_args(build, c->boot_args, sizeof c->boot_args, added, added_size, skipped, c->ios16_metal > 0)) return -1;
  if (c->ios16_fixup != 0) {
    unsigned before = c->text_fixups_length;
    c->text_fixups_length = xh_ios16_fixups(build, c->text_fixups, before, sizeof c->text_fixups);
    for (unsigned i = before; i < c->text_fixups_length; i++) if (fixups_added) *fixups_added += !c->text_fixups[i];
  }
  return 0;
}
