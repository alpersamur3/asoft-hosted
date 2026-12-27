// SPDX-License-Identifier: BSD-2-Clause-Patent
// Ported from UniXNU-droidvm ipados27/scripts/make-droidvm-adt.py (commit f9121cd). See
// include/xnuloader/machine.h for the list of changes. The comments on single properties are the
// reasons that script records for them.
#include "xnuloader/machine.h"
#include <string.h>

#define FAIL(text) do { *error = (text); xl_adt_free(root); return NULL; } while (0)

static uint32_t adler32(const uint8_t *p, size_t n)
{
  uint32_t a = 1, b = 0;
  for (size_t i = 0; i < n; i++) { a = (a + p[i]) % 65521; b = (b + a) % 65521; }
  return b << 16 | a;
}

static void chrp_header(uint8_t *at, const char *name, unsigned size)
{
  memset(at, 0, 16);
  at[0] = 0x70;
  at[2] = (uint8_t)(size / 16);
  at[3] = (uint8_t)(size / 16 >> 8);
  memcpy(at + 4, name, strlen(name));
  unsigned sum = 0;
  for (int i = 0; i < 16; i++) sum += at[i];
  while (sum > 255) sum = (sum & 255) + (sum >> 8);
  at[1] = (uint8_t)sum;
}

void xl_nvram_proxy(uint8_t image[8192])
{
  memset(image, 0, 8192);
  chrp_header(image, "nvram", 32);
  chrp_header(image + 32, "common", 16 + 2048);
  unsigned free_at = 32 + 16 + 2048;
  chrp_header(image + free_at, "free", 8192 - free_at);
  uint32_t sum = adler32(image + 20, 8192 - 20);
  memcpy(image + 16, &sum, 4);
}

void xl_machine_mac(const xl_machine *m, unsigned which, uint8_t mac[6])
{
  static const uint8_t salt[3] = { 0, 0x5a, 0x69 };
  uint64_t seed = m->have_chip_id && m->unique_chip_id ? m->unique_chip_id : 0x4f6e6569;
  mac[0] = 0x02; mac[1] = 0xd7;                    // locally administered
  mac[2] = (uint8_t)(seed >> 24) ^ salt[which % 3];
  mac[3] = (uint8_t)(seed >> 16); mac[4] = (uint8_t)(seed >> 8); mac[5] = (uint8_t)seed;
}

void xl_machine_board(xl_machine *m, unsigned ncpu, const xl_device_kind *kinds, unsigned ndev)
{
  m->ncpu = ncpu;
  for (unsigned i = 0; i < ncpu && i < XL_MAX_CPUS; i++) {
    m->cpu_reg[i] = i;                    // Affinity0, as crosvm numbers its vCPUs
    if (!m->cpu_cluster[i]) m->cpu_cluster[i] = 'P';
  }
  m->armio_base = XL_BOARD_ARMIO_BASE;
  m->armio_size = XL_BOARD_ARMIO_SIZE;
  m->gic_dist = XL_BOARD_GIC_DIST;
  m->gic_dist_size = XL_BOARD_GIC_DIST_SIZE;
  m->gic_redist = XL_BOARD_GIC_REDIST;
  m->gic_redist_stride = XL_BOARD_GIC_STRIDE;
  m->gic_redist_size = XL_BOARD_GIC_STRIDE * (ncpu ? ncpu : 1);
  m->uart_base = XL_BOARD_UART;
  m->uart_size = XL_BOARD_UART_SIZE;
  m->psci_method = "hvc";
  m->ndev = ndev < XL_MAX_DEVICES ? ndev : XL_MAX_DEVICES;
  for (unsigned i = 0; i < m->ndev; i++) {
    m->dev[i].kind = kinds[i];
    m->dev[i].base = XL_BOARD_VIRTIO + i * XL_BOARD_VIRTIO_SIZE;
    m->dev[i].size = XL_BOARD_VIRTIO_SIZE;
  }
  m->host_io_base = XL_BOARD_IO_BASE;
  m->host_io_size = XL_BOARD_IO_SIZE;
}

// A /product/display node describes the panel in its own pixels: display-scale (3) and the special regions' frames (four
// floats: the camera's island, the fold). A guest that draws at another scale (render=fast: 2) gets them in the pixels it
// draws, else the island lies outside its screen. Corner radii are in points and the button places in micrometres: unchanged.
static void panel_rescale(xl_adt_node *panel, uint32_t scale)
{
  const xl_adt_prop *p = xl_adt_get(panel, "display-scale");
  uint32_t own;
  if (!p || p->length != 4) return;
  memcpy(&own, p->value, 4);
  if (!own || own == scale) return;
  for (unsigned i = 0; i < 8; i++) {
    char name[32];
    snprintf(name, sizeof name, "special-region-%u-frame", i);
    p = xl_adt_get(panel, name);
    if (!p || p->length != 16) continue;
    float frame[4];
    memcpy(frame, p->value, sizeof frame);
    for (unsigned k = 0; k < 4; k++) frame[k] = frame[k] * (float)scale / (float)own;
    xl_adt_set(panel, name, frame, sizeof frame);
  }
  xl_adt_set_u32(panel, "display-scale", scale);
}

// The /product properties of the identity tree a hosted machine does not have: the exclaves of
// Apple's SoCs, and the panel's gamut, which display_gamut sets.
static bool product_dropped(const char *name)
{
  static const char *const dropped[] = { "name", "AAPL,phandle", "exclaves-enabled", "has-exclaves", "artwork-display-gamut" };
  for (unsigned i = 0; i < sizeof dropped / sizeof *dropped; i++)
    if (!strcmp(name, dropped[i])) return true;
  return false;
}

// graphics-featureset-fallbacks without APPLE2 and MTL2,2 (a NUL-terminated, colon-separated list):
// with them MobileGestalt answers DeviceSupportsASTC and SplashBoard writes app snapshots in the AGX
// GPU's own ASTC layout, which no other GPU decodes.
static void set_featuresets(xl_adt_node *product, const xl_adt_prop *p)
{
  char out[512];
  size_t used = 0, at = 0, length = p->length;
  while (length && p->value[length - 1] == 0) length--;
  while (at <= length && length) {
    size_t end = at;
    while (end < length && p->value[end] != ':') end++;
    size_t n = end - at;
    bool drop = (n == 6 && !memcmp(p->value + at, "APPLE2", 6)) || (n == 6 && !memcmp(p->value + at, "MTL2,2", 6));
    if (!drop && used + n + 2 < sizeof out) {
      if (used) out[used++] = ':';
      memcpy(out + used, p->value + at, n);
      used += n;
    }
    at = end + 1;
  }
  out[used++] = 0;
  xl_adt_set(product, p->name, out, used);
}

static void reg(xl_adt_node *n, uint64_t armio_base, uint64_t base, uint64_t size)
{
  uint64_t v[2] = { base - armio_base, size };
  xl_adt_set(n, "reg", v, sizeof v);
}

xl_adt_node *xl_machine_tree(const xl_machine *m, const char **error)
{
  const char *ignored;
  xl_adt_node *root = NULL;
  if (!error) error = &ignored;
  *error = NULL;
  if (m->ncpu == 0 || m->ncpu > XL_MAX_CPUS) FAIL("1 to 8 CPUs");
  if (m->timebase_hz == 0) FAIL("the timebase frequency is missing");
  if ((m->dram_base | m->dram_size) & 0x3fff) FAIL("the RAM base and size must be 16 KiB aligned");
  if (m->armio_base == 0) FAIL("the arm-io base must not be 0");
  if (m->ncpu > 1 && (!m->psci_method || (strcmp(m->psci_method, "hvc") && strcmp(m->psci_method, "smc"))))
    FAIL("more than one CPU needs a PSCI conduit");
  if (m->gic_redist_size < m->gic_redist_stride * m->ncpu) FAIL("the redistributor window is smaller than one frame per CPU");
  const uint64_t windows[][2] = { { m->gic_dist, m->gic_dist_size }, { m->gic_redist, m->gic_redist_size } };
  for (unsigned i = 0; i < 2; i++)
    if (windows[i][0] < m->armio_base || windows[i][0] + windows[i][1] > m->armio_base + m->armio_size)
      FAIL("a GIC window lies outside the arm-io window");
  for (unsigned i = 0; i < m->ndev; i++)
    if (m->dev[i].base < m->armio_base || m->dev[i].base + m->dev[i].size > m->armio_base + m->armio_size)
      FAIL("a device window lies outside the arm-io window");
  if (m->panic_size && ((m->panic_base | m->panic_size) & 0x3fff)) FAIL("the panic region must be 16 KiB aligned");

  const xl_adt_node *id = m->identity, *id_product = id ? xl_adt_child(id, "product") : NULL;
  if (id && (!id_product || !xl_adt_get(id, "model") || !xl_adt_get(id, "target-type")))
    { *error = "the identity tree has no model, target-type or /product"; return NULL; }
  static const char *const panels[] = { "display0", "display1" };
  if (m->product_displays > 2) { *error = "at most two product displays"; return NULL; }
  for (unsigned i = 0; i < m->product_displays; i++)
    if (!id_product || !xl_adt_child(id_product, panels[i])) { *error = "product displays asked for, and the identity tree has no such /product/display node"; return NULL; }

  root = xl_adt_new("device-tree");
  char compatible[160];
  size_t used = 0;
  if (id) {
    const xl_adt_prop *p = xl_adt_get(id, "model");
    if (m->model_override && *m->model_override) xl_adt_set_str(root, "model", m->model_override);
    else xl_adt_set(root, "model", p->value, p->length);
    p = xl_adt_get(id, "target-type");
    xl_adt_set(root, "target-type", p->value, p->length);
    // The device's board name first: libMobileGestalt reads the first entry as the hardware model,
    // and CoreMotion, the audio server and MediaExperience key their per-board tables on it.
    p = xl_adt_get(id, "compatible");
    if (p && p->length) {
      size_t n = strnlen((const char *)p->value, p->length);
      if (n && n + 1 < sizeof compatible - 32) { memcpy(compatible, p->value, n); compatible[n] = 0; used = n + 1; }
    }
  } else {
    xl_adt_set_str(root, "model", m->model ? m->model : "oneios-xnuhost");
    // The board name first in `compatible`: MobileGestalt's HWModelStr is that entry (not the hw.model sysctl: a kernel that
    // answered hw.model with the name for every user process changed nothing, 2026-11-15), and target-sub-type beside it as on
    // a device. The root-mount stalls seen with it on the S25 were the disks' probe order, which stalls without it too.
    if (m->board && *m->board) {
      size_t n = strlen(m->board);
      if (n + 1 < sizeof compatible - 32) { memcpy(compatible, m->board, n + 1); used = n + 1; }
      xl_adt_set_str(root, "target-sub-type", m->board);
    }
  }
  const xl_adt_prop *sub_type = id && m->product_displays ? xl_adt_get(id, "target-sub-type") : NULL;
  if (sub_type) xl_adt_set(root, "target-sub-type", sub_type->value, sub_type->length);
  if (m->serial && *m->serial) xl_adt_set_str(root, "serial-number", m->serial);
  memcpy(compatible + used, "oneios,xnuhost", sizeof "oneios,xnuhost");
  used += sizeof "oneios,xnuhost";
  xl_adt_set(root, "compatible", compatible, used);
  xl_adt_set_u32(root, "#address-cells", 2);
  xl_adt_set_u32(root, "#size-cells", 2);

  xl_adt_node *chosen = xl_adt_add(root, "chosen");
  xl_adt_set(chosen, "random-seed", m->random_seed, sizeof m->random_seed);
  if (m->have_chip_id) {
    xl_adt_set_u64(chosen, "unique-chip-id", m->unique_chip_id);
    xl_adt_set_u32(chosen, "chip-id", m->chip_id);
  }
  xl_adt_set_str(chosen, "osenvironment", "main");
  xl_adt_set_u32(chosen, "certificate-production-status", 0);
  xl_adt_set_u32(chosen, "effective-production-status-ap", 0);
  xl_adt_set_u32(chosen, "certificate-security-mode", 1);
  xl_adt_set_u32(chosen, "effective-security-mode-sep", 1);
  if (m->ramdisk || m->packed_ramdisk) xl_adt_set_u32(chosen, "ephemeral-storage", 1);
  xl_adt_set_u64(chosen, "dram-base", m->dram_base);
  xl_adt_set_u64(chosen, "dram-size", m->dram_size);
  xl_adt_set_str(chosen, "crypto-hash-method", "sha2-384");
  if (m->root_volume_uuid) {
    char match[256], uuid[40];
    size_t u = 0;
    for (; m->root_volume_uuid[u] && u < sizeof uuid - 1; u++) {
      char c = m->root_volume_uuid[u];
      uuid[u] = c >= 'a' && c <= 'f' ? (char)(c - 32) : c;
    }
    uuid[u] = 0;
    if (m->root_volume_uuid[u]) FAIL("root volume UUID too long");
    int n = snprintf(match, sizeof match,
                     "<dict><key>IOProviderClass</key><string>IOMedia</string><key>IOPropertyMatch</key>"
                     "<dict><key>UUID</key><string>%s</string></dict></dict>", uuid);
    xl_adt_set(chosen, "root-matching", match, (size_t)n + 1);
  }
  xl_adt_set_u32(chosen, "amfi-only-platform-code", 1);
  // What iBoot writes: 0 = nothing locks the kernel's text (no CTRR under a host or a hypervisor). xnu-12377 asserts
  // that it was given before DTrace's SDT probes ask ml_unsafe_kernel_text (bsd_init -> sdt_init).
  xl_adt_set_u32(chosen, "kernel-ctrr-to-be-enabled", 0);
  if (m->panic_size) xl_adt_set_u32(chosen, "embedded-panic-log-size", (uint32_t)m->panic_size);
  if (m->text_fixups && m->text_fixups_length) xl_adt_set(chosen, "text-fixups", m->text_fixups, m->text_fixups_length);
  {
    uint8_t image[8192];
    xl_nvram_proxy(image);
    xl_adt_set_u32(chosen, "nvram-bank-size", sizeof image);
    xl_adt_set_u32(chosen, "nvram-bank-count", 1);
    xl_adt_set_u32(chosen, "nvram-current-bank", 0);
    xl_adt_set(chosen, "nvram-proxy-data", image, sizeof image);
  }
  static const uint8_t empty[16];
  xl_adt_node *map = xl_adt_add(chosen, "memory-map");
  if (m->ramdisk || m->packed_ramdisk) xl_adt_set(map, m->packed_ramdisk ? "PackedRAMDisk" : "RAMDisk", empty, 16);
  if (m->ramdisk1 && (m->ramdisk || m->packed_ramdisk)) xl_adt_set(map, "RAMDisk1", empty, 16);
  if (m->trust_cache) xl_adt_set(map, "TrustCache", empty, 16);
  if (m->gpu_addon) xl_adt_set(map, "GpuAddon", empty, 16);
  if (m->root_policies) xl_adt_set(map, "RootPolicies", empty, 16);
  xl_adt_add(chosen, "manifest-properties");
  if (m->display_scale) {
    // The UI scale: MobileGestalt's main-screen-scale. The display driver publishes the same two words and
    // refuses to start its scale policy on a value that differs (LegacyDisplayProbe.cpp publishOrMatchWord).
    xl_adt_set_u32(chosen, "display-scale", m->display_scale);
    xl_adt_set_u32(chosen, "display-rotation", 0);
  }
  if (m->host_vector) {
    xl_adt_node *host = xl_adt_add(chosen, "xnuhost");
    xl_adt_set_u32(host, "abi", 1);
    xl_adt_set_u64(host, "vector", m->host_vector);
    uint64_t io[2] = { m->host_io_base, m->host_io_size };
    xl_adt_set(host, "io-aperture", io, sizeof io);
    xl_adt_set_u64(host, "user-va-limit", m->user_va_limit);
    xl_adt_set_u32(host, "host-page-size", m->host_page_size);
    if (m->display_width && m->display_height) {
      xl_adt_set_u32(host, "display-width", m->display_width);
      xl_adt_set_u32(host, "display-height", m->display_height);
      xl_adt_set_u32(host, "display-scale", m->display_scale);
      xl_adt_set_u32(host, "display-hz", m->display_hz);
      if (m->display_ppi) xl_adt_set_u32(host, "display-ppi", m->display_ppi);
    }
  }

  xl_adt_node *cpus = xl_adt_add(root, "cpus");
  for (unsigned i = 0; i < m->ncpu; i++) {
    char name[16];
    snprintf(name, sizeof name, "cpu%u", i);
    xl_adt_node *cpu = xl_adt_add(cpus, name);
    xl_adt_set_str(cpu, "state", i == 0 ? "running" : "waiting");
    xl_adt_set_u32(cpu, "reg", m->cpu_reg[i]);
    xl_adt_set_str(cpu, "device_type", "cpu");
    xl_adt_set_str(cpu, "compatible", "arm,armv8");
    xl_adt_set_u32(cpu, "timebase-frequency", m->timebase_hz);
    // An AMP kernel panics on a CPU of no cluster type, so every cpu node carries one.
    char cluster[2] = { m->cpu_cluster[i] == 'E' ? 'E' : 'P', 0 };
    xl_adt_set_str(cpu, "cluster-type", cluster);
  }
  if (m->ncpu > 1) {
    xl_adt_node *psci = xl_adt_add(root, "psci");
    xl_adt_set_str(psci, "compatible", "arm,psci-1.0");
    xl_adt_set_str(psci, "method", m->psci_method);
  }
  if (m->panic_size) {
    uint64_t v[2] = { m->panic_base, m->panic_size };
    xl_adt_set(xl_adt_add(root, "pram"), "reg", v, sizeof v);
  }
  xl_adt_node *defaults = xl_adt_add(root, "defaults");
  xl_adt_set_u32(defaults, "sleep-disabled", 1);
  // XNU publishes this as kern.hv_vmm_present; bluetoothd then skips chip initialisation.
  xl_adt_set_u32(defaults, "vmm-present", 1);
  // The vnode limit XNU sizes from memory, (bytes / 64 KiB) + 1024: without it the BCM2837
  // configuration clips it to 1024 and the vnode jetsam kills every idle process.
  xl_adt_set_u32(defaults, "kern.maxvnodes", (uint32_t)(m->dram_size / 0x10000 + 1024));
  xl_adt_add(root, "options");

  // bluetoothd finds its controller by name; transport-encoding 10 is the virtual transport.
  xl_adt_node *bt = xl_adt_add(root, "bluetooth");
  xl_adt_set_str(bt, "device_type", "bluetooth");
  xl_adt_set_u32(bt, "transport-encoding", 10);
  uint8_t mac[6];
  if (m->bt_transport) {
    xl_adt_set_u32(bt, "transport-encoding", m->bt_transport);
    if (m->bt_speed) xl_adt_set_u32(bt, "transport-speed", m->bt_speed);
    memcpy(mac, m->bt_mac, 6);
  } else xl_machine_mac(m, 0, mac);
  xl_adt_set(bt, "local-mac-address", mac, 6);
  // The three addresses the userland's boot contract requires, each stable for one unique chip ID.
  xl_adt_set(chosen, "mac-address-bluetooth0", mac, 6);
  xl_machine_mac(m, 1, mac);
  xl_adt_set(chosen, "mac-address-wifi0", mac, 6);
  xl_machine_mac(m, 2, mac);
  xl_adt_set(chosen, "mac-address-ethernet0", mac, 6);

  if (m->baseband) {
    xl_adt_node *bb = xl_adt_add(root, "baseband");
    const xl_adt_node *from = id ? xl_adt_child(id, "baseband") : NULL;
    for (unsigned i = 0; from && i < from->nprops; i++) {
      const xl_adt_prop *p = &from->props[i];
      if (!strcmp(p->name, "name") || !strcmp(p->name, "AAPL,phandle")) continue;
      // Not what points at nodes this tree does not have: IOKit maps a nub's "interrupts" through "interrupt-parent" while the
      // platform expert starts (IODTMapInterruptsSharing: a translation fault on the missing parent, first PC boot with an
      // identity tree), "function-*" are phandle calls into Apple's PMU/GPIO, and baseband-heb/idc are phandles.
      if (!strncmp(p->name, "interrupt", 9) || !strncmp(p->name, "function-", 9) || !strcmp(p->name, "baseband-heb") ||
          !strcmp(p->name, "baseband-idc") || !strcmp(p->name, "reg") || !strcmp(p->name, "ranges")) continue;
      xl_adt_set(bb, p->name, p->value, p->length);
    }
    if (!xl_adt_get(bb, "compatible")) xl_adt_set_str(bb, "compatible", "baseband,n41");
    if (!xl_adt_get(bb, "device_type")) xl_adt_set_str(bb, "device_type", "baseband");
    // With no identity tree (a PC boot) the node is bare; Apple's carries these (24A446 v54ap: class 3, imeisv 13, and the
    // chipset name in /product). Placeholders of the same type, so that the daemons that read them find something.
    if (!xl_adt_get(bb, "class")) xl_adt_set_u32(bb, "class", 3);
    if (!xl_adt_get(bb, "imeisv")) xl_adt_set_u32(bb, "imeisv", 13);
  }

  xl_adt_node *buttons = xl_adt_add(root, "buttons");
  xl_adt_set_str(buttons, "compatible", "buttons");
  xl_adt_set_str(buttons, "device_type", "buttons");
  xl_adt_set(buttons, "button-names", "hold\0voldown\0volup", sizeof "hold\0voldown\0volup");
  xl_adt_set_u32(buttons, "home-button-type", 2);

  xl_adt_node *product = xl_adt_add(root, "product");
  if (id_product) {
    for (unsigned i = 0; i < id_product->nprops; i++) {
      const xl_adt_prop *p = &id_product->props[i];
      if (product_dropped(p->name)) continue;
      if (!strcmp(p->name, "graphics-featureset-fallbacks")) set_featuresets(product, p);
      else xl_adt_set(product, p->name, p->value, p->length);
    }
    xl_adt_set_str(product, "artwork-display-gamut", m->display_gamut ? m->display_gamut : "P3");
    // Apple's virtual Mac calls itself "Apple Virtual Machine 1" (About This Mac, Displays' "Optimize for", the computer's
    // name at setup): ours is the phone's Mac. Only the shown name: model, compatible and the rest keep VirtualMac2,1,
    // which the kexts match on.
    const xl_adt_prop *shown = xl_adt_get(product, "product-name");
    if (shown && shown->length >= sizeof "Apple Virtual Machine" - 1 && !memcmp(shown->value, "Apple Virtual Machine", sizeof "Apple Virtual Machine" - 1))
      xl_adt_set_str(product, "product-name", XL_MAC_PRODUCT_NAME);
    // The chip's name: the kernel answers machdep.cpu.brand_string with /product product-soc-name, which Apple's virtual Mac
    // does not have (About This Mac's Chip line stays empty).
    if (m->soc_name && *m->soc_name) xl_adt_set_str(product, "product-soc-name", m->soc_name);
    xl_adt_node *audio = xl_adt_add(product, "audio");
    xl_adt_set_u32(audio, "wireless-splitter", 1);
    const xl_adt_node *id_audio = xl_adt_child(id_product, "audio");
    const xl_adt_prop *acoustic = id_audio ? xl_adt_get(id_audio, "acoustic-id") : NULL;
    // Not a foldable's: the id names the speakers and microphones of Apple's body, and VirtualAudio (24C69) asks a DSP list for cinematic
    // recording of every iPhone from id 8016 on, which it does not build for a virtual device: it throws and there is no audio device at
    // all. Without an id it takes the values of a machine without an identity tree, on which iOS 27 plays.
    if (acoustic && !m->product_displays) xl_adt_set(audio, "acoustic-id", acoustic->value, acoustic->length);
    for (unsigned i = 0; i < m->product_displays; i++) {
      const xl_adt_node *from = xl_adt_child(id_product, panels[i]);
      xl_adt_node *panel = xl_adt_add(product, panels[i]);
      for (unsigned k = 0; k < from->nprops; k++)
        if (strcmp(from->props[k].name, "name") && strcmp(from->props[k].name, "AAPL,phandle"))
          xl_adt_set(panel, from->props[k].name, from->props[k].value, from->props[k].length);
      if (m->display_scale) panel_rescale(panel, m->display_scale);
      // The cover alone: no surface-type. SpringBoard waits for a cover's (1) inner panel (2) before it gives the display a
      // content mode, and without one it keeps the home gesture and the unlock switched off. A display with no surface
      // type is a phone's only screen, used at once. With both panels the types stay: they are how iOS pairs them.
      if (m->product_displays == 1) xl_adt_unset(panel, "surface-type");
    }
  } else {
    xl_adt_set_str(product, "product-name", "OneiOS guest");
    // With a board name (the baseband on): the UDID's version, as on the device. Without it MobileGestalt builds
    // UniqueDeviceID the old way, from the serial number, the IMEI and the addresses, once HasBaseband answers yes, and
    // asks CommCenter for the IMEI (CoreTelephonyClient getMobileEquipmentInfo:, a synchronous call). SpringBoard asks for
    // the UDID under an IconServices once its main thread then waits on, while CommCenter's queues wait for SpringBoard's
    // main thread (SBSGetScreenLockStatus, SBSCopyDisplayIdentifiers) and CommCenter asks itself the same: the S25 stayed
    // on the Apple logo (2026-11-15). Version 2 is chip-id and unique-chip-id of /chosen, which need nobody.
    if (m->board && *m->board && m->have_chip_id) xl_adt_set_u32(product, "udid-version", 2);
  }
  // product-id (diagnostic): the configuration's bytes where /product has none (always without an identity tree); absd reads
  // it. An identity tree's own value is left as it is.
  if (m->product_id_length && m->product_id_length <= sizeof m->product_id && !xl_adt_get(product, "product-id"))
    xl_adt_set(product, "product-id", m->product_id, m->product_id_length);
  // The artwork scale follows the UI scale (the identity tree's is the iPhone panel's 3). The artwork subtype
  // stays the identity's (2868 for iPhone18,2): it names a set of assets, and no set exists for another height.
  if (m->display_scale) xl_adt_set_u32(product, "artwork-scale-factor", m->display_scale);
  xl_adt_set_str(product, "model", "oneios,xnuhost");
  // The cameras, with the camera device only: a host without one keeps the tree it had.
  bool camera_device = false;
  for (unsigned i = 0; i < m->ndev; i++) camera_device |= m->dev[i].kind == XL_DEV_CAMERA;
  const uint32_t cameras = camera_device ? m->cameras & (XL_CAMERA_REAR | XL_CAMERA_FRONT) : 0;
  if (cameras) {
    xl_adt_add(product, "camera");
    if (!xl_adt_get(product, "unique-model")) xl_adt_set_str(product, "unique-model", "V54AP");
  }

  xl_adt_node *io = xl_adt_add(root, "arm-io");
  xl_adt_set_str(io, "device_type", "arm-io");
  xl_adt_set_u32(io, "#address-cells", 2);
  xl_adt_set_u32(io, "#size-cells", 2);
  uint64_t ranges[3] = { 0, m->armio_base, m->armio_size };
  xl_adt_set(io, "ranges", ranges, sizeof ranges);
  xl_adt_node *intc = xl_adt_add(io, "intc");
  xl_adt_set_str(intc, "compatible", "arm,gic-v3");
  uint64_t gic[4] = { m->gic_dist - m->armio_base, m->gic_dist_size, m->gic_redist - m->armio_base, m->gic_redist_size };
  xl_adt_set(intc, "reg", gic, sizeof gic);
  xl_adt_set_u64(intc, "redistributor-stride", m->gic_redist_stride);
  // launchd loads wifid only where the tree has a node named wlan; no driver matches it.
  xl_adt_set_str(xl_adt_add(io, "wlan"), "device_type", "wlan");
  // Apple's trees (v54ap, v68ap) carry these two as u32 1. No compatible: no driver matches the node, the camera is /arm-io/camera.
  if (cameras) {
    xl_adt_node *isp = xl_adt_add(io, "isp");
    if (cameras & XL_CAMERA_REAR) xl_adt_set_u32(isp, "camera-rear", 1);
    if (cameras & XL_CAMERA_FRONT) xl_adt_set_u32(isp, "camera-front", 1);
  }

  unsigned blocks = 0, inputs = 0;
  for (unsigned i = 0; i < m->ndev; i++) {
    const xl_device *d = &m->dev[i];
    char name[32];
    const char *compat;
    switch (d->kind) {
    case XL_DEV_BLOCK:      snprintf(name, sizeof name, "virtio-mmio-%u", blocks++); compat = "virtio,mmio"; break;
    case XL_DEV_DATA_STORE: snprintf(name, sizeof name, "data-store"); compat = "droidvm,data-store"; break;
    case XL_DEV_INPUT:      snprintf(name, sizeof name, "input-%u", inputs++); compat = "droidvm,virtio-input"; break;
    case XL_DEV_INNER_INPUT: snprintf(name, sizeof name, "asoft-inner-input-0"); compat = "droidvm,virtio-input"; break;
    case XL_DEV_NET:        snprintf(name, sizeof name, "net"); compat = "droidvm,net"; break;
    case XL_DEV_GPU:        snprintf(name, sizeof name, "virtio-gpu"); compat = "droidvm,virtio-gpu"; break;
    case XL_DEV_SND:        snprintf(name, sizeof name, "virtio-snd"); compat = "droidvm,virtio-snd"; break;
    case XL_DEV_BRIDGE:     snprintf(name, sizeof name, "bridge"); compat = "oneios,bridge"; break;
    case XL_DEV_CAMERA:     snprintf(name, sizeof name, "camera"); compat = "oneios,camera"; break;
    default: FAIL("unknown device kind");
    }
    if (xl_adt_child(io, name)) FAIL("two devices of a kind that has one node");
    xl_adt_node *n = xl_adt_add(io, name);
    xl_adt_set_str(n, "compatible", compat);
    reg(n, m->armio_base, d->base, d->size);
    xl_adt_set(n, "dma-coherent", "", 0);
    // The line of the window on the board's GIC: SPI INTID 32 + its index, under the name UniXNU-droidvm's
    // transports read. Not "interrupts": the tree has no interrupt-controller node (ArmCpu owns the GIC), and
    // IOKit's IODTMapOneInterrupt walks the parents of a node with "interrupts" forever looking for one.
    xl_adt_set_u32(n, "droidvm,intid", XL_BOARD_VIRTIO_SPI + i);
    if (d->kind == XL_DEV_GPU && m->gpu_pool_size) {
      uint64_t pool[2] = { m->gpu_pool_base, m->gpu_pool_size };
      xl_adt_set(n, "drm-host-pool", pool, sizeof pool);
    }
  }
  // /arm-io/reims-gpu: made as virtio-gpu is (compatible, reg in the armio-relative encoding of reg(), dma-coherent, droidvm,intid), with a
  // second reg range (the region) and one INTID per vector. No "interrupts" (see above). reims-region repeats the region's ABSOLUTE
  // physical address and size, like drm-host-pool: the region lies far above /arm-io's ranges window.
  if (m->reims_reg_size) {
    if (!m->reims_region_size || !m->reims_nvec || m->reims_nvec > 16) FAIL("reims-gpu: a region and 1 to 16 vectors");
    if (xl_adt_child(io, "reims-gpu")) FAIL("two reims-gpu nodes");
    xl_adt_node *n = xl_adt_add(io, "reims-gpu");
    xl_adt_set_str(n, "compatible", "reims-gpu,asoft");
    uint64_t rr[4] = { m->reims_reg_base - m->armio_base, m->reims_reg_size, m->reims_region_pa - m->armio_base, m->reims_region_size };
    xl_adt_set(n, "reg", rr, sizeof rr);
    xl_adt_set(n, "dma-coherent", "", 0);
    xl_adt_set_u32(n, "droidvm,intid", m->reims_intid_base);
    uint32_t ids[16];
    for (unsigned i = 0; i < m->reims_nvec; i++) ids[i] = m->reims_intid_base + i;
    xl_adt_set(n, "droidvm,intids", ids, m->reims_nvec * sizeof ids[0]);
    uint64_t region[2] = { m->reims_region_pa, m->reims_region_size };
    xl_adt_set(n, "reims-region", region, sizeof region);
  }
  if (m->cpufreq_size) {
    xl_adt_node *freq = xl_adt_add(io, "cpufreq");
    xl_adt_set_str(freq, "compatible", "oneios,cpufreq");
    reg(freq, m->armio_base, m->cpufreq_base, m->cpufreq_size);
  }
  // XNU's PL011 console finds the node named "uart0" at soc_base + reg.
  if (m->uart_size) {
    xl_adt_node *uart = xl_adt_add(io, "uart0");
    xl_adt_set_str(uart, "compatible", "arm,pl011");
    reg(uart, m->armio_base, m->uart_base, m->uart_size);
  }
  return root;
}
