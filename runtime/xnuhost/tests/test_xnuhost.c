// SPDX-License-Identifier: MIT
// Unit tests of xnuhost's portable parts on the build host: instruction decoding, device emulation,
// the interrupt controller, the virtio devices (driven as a guest driver would), the seccomp filter
// (run in a small BPF interpreter), configuration and the disk store. No Apple files.
#define _GNU_SOURCE
#include "depac.h"
#include "depac_map.h"
#include "x1_table.h"
#include "x1_islands_fixture.h"
#include "textfix.h"
#include "x1.h"
#if defined(__linux__)
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#endif
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "xnuhost.h"
#include "depac.h"
#include "bridges/port.h"
#include "xnuhost/free_report.h"
#include "xnuhost/free_report_runs.h"
#include "stub_abi.h"
#include <sys/mman.h>
#include <sys/syscall.h>

static int failures, checks;
#define CHECK(cond) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

#include "stubcopy_checks.h"

// ---- what the rest of xnuhost provides ----------------------------------------------------------
static uint8_t guest[2 << 20];                      // "RAM" at physical 0x80000000
#define GUEST_PA 0x80000000ull
void *xh_ram(uint64_t pa, uint64_t len) { return pa >= GUEST_PA && pa - GUEST_PA <= sizeof guest && len <= sizeof guest - (pa - GUEST_PA) ? guest + (pa - GUEST_PA) : NULL; }
static uint32_t stop_reason = 99;
void xh_stop(uint32_t reason, uint32_t code, const char *why) { (void)code; (void)why; stop_reason = reason; }
bool xh_stopping(void) { return stop_reason != 99; }
static int ready_count;
void xh_guest_ready(void) { ready_count++; }
struct xh_info g_info;                       // main.c's: the device asks it where the boot framebuffer is
const struct xh_vector *xh_vector(void) { return NULL; }
static xh_display fake_display;
static unsigned flush_rect[4];
xh_display *xh_display_get(void) { return fake_display.pixels ? &fake_display : NULL; }
void xh_display_flush(unsigned x, unsigned y, unsigned w, unsigned h) { flush_rect[0] = x; flush_rect[1] = y; flush_rect[2] = w; flush_rect[3] = h; }
// The second display: none while fake_display2 has no pixels.
static xh_display fake_display2;
static unsigned fake_display2_hz, flush2_rect[4], flush2_count;
bool xh_display2_mode(unsigned *w, unsigned *h, unsigned *hz) { if (!fake_display2.pixels) return false; if (w) *w = fake_display2.width; if (h) *h = fake_display2.height; if (hz) *hz = fake_display2_hz; return true; }
xh_display *xh_display2_get(void) { return fake_display2.pixels ? &fake_display2 : NULL; }
// Its connection (the helper's reports) and the function the device registers to hear of a change.
static bool fake_display2_connected = true;
static void (*fake_display2_changed)(void *);
static void *fake_display2_changed_arg;
bool xh_display2_connected(void) { return fake_display2.pixels && fake_display2_connected; }
void xh_display2_on_change(void (*changed)(void *), void *arg) { fake_display2_changed = changed; fake_display2_changed_arg = arg; }
void xh_display2_flush(unsigned x, unsigned y, unsigned w, unsigned h) { flush2_rect[0] = x; flush2_rect[1] = y; flush2_rect[2] = w; flush2_rect[3] = h; flush2_count++; }
// The display helper's own buffers: none (0), one to write into (1), all still shown (-1).
static int fake_ring_mode;
static xh_display fake_ring;
static unsigned ring_shown, ring_unshown;
void xh_display_on_ring_free(void (*fn)(void *), void *ctx) { (void)fn; (void)ctx; }
int xh_display_ring_take(xh_display *out, int timeout_ms) { (void)timeout_ms; if (fake_ring_mode <= 0) return fake_ring_mode; *out = fake_ring; out->slot = 1; return 1; }

void xh_display_ring_show(const xh_display *taken, bool shown) { if (taken->slot == 1) { if (shown) ring_shown++; else ring_unshown++; } }
unsigned xh_task_filter(struct xs_filter_insn *f, uint64_t text_lo, uint64_t text_hi, int ram_fd, int trap_fd, int image_fd, int islands_fd);

// ---- instructions -------------------------------------------------------------------------------
static void test_insn(void)
{
  xh_mem_insn m;
  CHECK(xh_decode_mem(0xb9400001, &m) && m.load && m.size == 4 && m.rt == 1 && m.rn == 0 && !m.sign_extend && !m.writeback);   // ldr w1, [x0]
  CHECK(xh_decode_mem(0xf9000462, &m) && !m.load && m.size == 8 && m.rt == 2 && m.rn == 3);                                    // str x2, [x3, #8]
  CHECK(xh_decode_mem(0x386668a4, &m) && m.load && m.size == 1 && m.rt == 4);                                                  // ldrb w4, [x5, x6]
  CHECK(xh_decode_mem(0xb8804507, &m) && m.load && m.size == 4 && m.sign_extend && m.to64 && m.writeback && m.offset == 4 && m.rn == 8);   // ldrsw x7, [x8], #4
  CHECK(xh_decode_mem(0x381ffc20, &m) && !m.load && m.size == 1 && m.writeback && m.offset == -1 && m.rn == 1);                // strb w0, [x1, #-1]!
  CHECK(xh_decode_mem(0xa9000801, &m) && !m.load && m.pair && m.size == 8 && m.rt == 1 && m.rt2 == 2);                         // stp x1, x2, [x0]
  CHECK(xh_decode_mem(0x29c11003, &m) && m.load && m.pair && m.size == 4 && m.rt2 == 4 && m.writeback && m.offset == 8);       // ldp w3, w4, [x0, #8]!
  CHECK(xh_decode_mem(0x79400020, &m) && m.load && m.size == 2);                                                               // ldrh w0, [x1]
  CHECK(!xh_decode_mem(0x3dc00000, &m));                                                                                       // ldr q0, [x0]
  CHECK(!xh_decode_mem(0xf9800000, &m));                                                                                       // prfm
  CHECK(!xh_decode_mem(0x8b010000, &m));                                                                                       // add
  xh_sys_insn s;
  CHECK(xh_decode_sys(0xd538d080, &s) && s.read && xh_sys_key(&s) == XH_SYSREG(3, 0, 13, 0, 4) && s.rt == 0);                  // mrs x0, tpidr_el1
  CHECK(xh_decode_sys(0xd51b4223, &s) && !s.read && xh_sys_key(&s) == XH_SYSREG(3, 3, 4, 2, 1) && s.rt == 3);                  // msr daif, x3
  CHECK(!xh_decode_sys(0xd503201f, &s));                                                                                       // nop
  // two TPIDRRO reads, a TPIDR read (iOS's CPU number), a TPIDRRO write (left alone), a TPIDR write
  uint32_t text[5] = { 0xd53bd060, 0xd53bd07e, 0xd53bd043, 0xd51bd060, 0xd51bd049 };
  CHECK(xh_text_fixup(text, sizeof text) == 4 && text[0] == 0xd53bd040 && text[1] == 0xd53bd05e && text[2] == 0xd2800003 &&
        text[3] == 0xd51bd060 && text[4] == 0xd503201f);
}

// ---- trapped device access ----------------------------------------------------------------------
static uint64_t reg_store[4], last_write_size;
static uint64_t fake_read(void *o, uint64_t off, unsigned size) { (void)o; (void)size; return reg_store[off / 8 & 3] >> (off % 8 * 8); }
static void fake_write(void *o, uint64_t off, unsigned size, uint64_t v) { (void)o; last_write_size = size; reg_store[off / 8 & 3] = v; }

static void test_mmio(void)
{
  CHECK(xh_mmio_add(&(xh_mmio_region){ .base = 0x9000000, .size = 0x1000, .name = "fake", .read = fake_read, .write = fake_write }) == 0);
  CHECK(xh_mmio_add(&(xh_mmio_region){ .base = 0x9000800, .size = 0x1000, .name = "overlap" }) == -1);
  CHECK(xh_mmio_covers(0x9000fff) && !xh_mmio_covers(0x9001000));
  xh_regs r = { .pc = 0x1000 };
  reg_store[0] = 0xfffffffff00dfeedull;
  CHECK(xh_mmio_emulate(&r, 0xb9400001, 0x9000000) && r.x[1] == 0xf00dfeed && r.pc == 0x1004);        // ldr w1: zero-extended
  r.x[8] = 0x5000;
  CHECK(xh_mmio_emulate(&r, 0xb8804507, 0x9000000) && r.x[7] == 0xfffffffff00dfeedull && r.x[8] == 0x5004);   // ldrsw, post-index
  r.x[2] = 0x1122334455667788ull;
  CHECK(xh_mmio_emulate(&r, 0xf9000462, 0x9000008) && reg_store[1] == 0x1122334455667788ull && last_write_size == 8);
  r.x[0] = 0xabcd;
  CHECK(xh_mmio_emulate(&r, 0x39000020, 0x9000010) && reg_store[2] == 0xcd && last_write_size == 1);          // strb w0, [x1]
  CHECK(xh_mmio_emulate(&r, 0xb900003f, 0x9000010) && reg_store[2] == 0);                                     // str wzr
  CHECK(!xh_mmio_emulate(&r, 0x3dc00000, 0x9000000));
  CHECK(xh_mmio_read(0x12345678, 4) == 0);                                                                     // nothing there
}

// ---- interrupt controller -----------------------------------------------------------------------
static bool line[XH_MAX_CPUS];
static bool note_line(unsigned cpu, bool up) { line[cpu] = up; return false; }

static void test_gic(void)
{
  xh_cpu_init(2);
  xh_gic_init(2, 0x8000000, 0x80a0000);
  xh_gic_notify = note_line;
  xh_gic_map();
  CHECK((xh_mmio_read(0x8000000 + 0xffe8, 4) >> 4 & 15) == 3);                 // GICD_PIDR2, as ArmCpu checks
  CHECK(xh_mmio_read(0x80a0000 + 0x20000 + 0x8, 8) >> 32 == 1);                // CPU 1's GICR_TYPER affinity
  CHECK(xh_mmio_read(0x80a0000 + 0x20000 + 0x8, 4) & 0x10);                    // and it is the last frame
  // the register path, as ArmCpu programs it: distributor on, SPI 40 enabled and routed to CPU 1
  xh_mmio_write(0x8000000, 4, 0x12);
  xh_mmio_write(0x8000000 + 0x100 + 4, 4, 1u << 8);
  xh_mmio_write(0x8000000 + 0x6000 + 8 * 40, 8, 1);
  xh_sys_insn igrpen = { .read = false, .op0 = 3, .op1 = 0, .crn = 12, .crm = 12, .op2 = 7 }, iar = { .read = true, .op0 = 3, .crn = 12, .crm = 12, .op2 = 0 };
  xh_sys_insn eoir = { .read = false, .op0 = 3, .crn = 12, .crm = 12, .op2 = 1 }, sgi1r = { .read = false, .op0 = 3, .crn = 12, .crm = 11, .op2 = 5 };
  uint64_t v = 1;
  CHECK(xh_gic_sysreg(1, &igrpen, &v));
  xh_gic_set_spi(40, true);
  CHECK(line[1] && !line[0] && xh_gic_pending(1));
  CHECK(xh_gic_sysreg(1, &iar, &v) && v == 40);
  CHECK(!line[1]);                                                             // active: not offered again
  CHECK(xh_gic_ack(1) == XH_INTID_NONE);
  v = 40;
  CHECK(xh_gic_sysreg(1, &eoir, &v) && line[1]);                               // level still high: pending again
  CHECK(xh_gic_ack(1) == 40);
  xh_gic_set_spi(40, false);
  xh_gic_eoi(1, 40);
  CHECK(!line[1] && xh_gic_ack(1) == XH_INTID_NONE);
  // an edge (xh_gic_pulse_spi, reims): the pulse is over (line low again) before any vCPU looked; the SPI is still pending, is taken once,
  // and is gone after the ack (no level line behind it to make it pending again at the EOI)
  xh_gic_pulse_spi(40);
  xh_gic_set_spi(40, false);
  CHECK(line[1] && xh_gic_pending(1) && !xh_gic_pending(0));
  CHECK(xh_gic_ack(1) == 40 && !line[1]);
  CHECK(xh_gic_ack(1) == XH_INTID_NONE);
  xh_gic_eoi(1, 40);
  CHECK(!line[1] && !xh_gic_pending(1) && xh_gic_ack(1) == XH_INTID_NONE);
  xh_gic_pulse_spi(40); xh_gic_pulse_spi(40);                                  // two pulses before one ack: one interrupt (a pending bit)
  CHECK(xh_gic_ack(1) == 40);
  xh_gic_eoi(1, 40);
  CHECK(xh_gic_ack(1) == XH_INTID_NONE);
  // SGIs: by register from CPU 1 to CPU 0, and by the host-call path
  xh_gic_enable(0, 3, true);
  v = 3ull << 24 | 1;
  CHECK(xh_gic_sysreg(1, &sgi1r, &v) && line[0] && xh_gic_ack(0) == 3);
  xh_gic_eoi(0, 3);
  CHECK(!line[0]);
  // ArmCpu's software IPI of core 1 (armcpu-spi-ipi=1): SPI 1009, routed, enabled, pended by a GICD_ISPENDR write
  xh_mmio_write(0x8000000 + 0x6000 + 8 * 1009, 8, 1);
  xh_mmio_write(0x8000000 + 0x100 + (1009 / 32) * 4, 4, 1u << (1009 % 32));
  CHECK(xh_mmio_read(0x8000000 + 0x80 + (1009 / 32) * 4, 4) & 1u << (1009 % 32));       // group 1 reads back
  xh_mmio_write(0x8000000 + 0x200 + (1009 / 32) * 4, 4, 1u << (1009 % 32));
  CHECK(xh_gic_pending(1) && !xh_gic_pending(0) && xh_gic_ack(1) == 1009);
  xh_gic_eoi(1, 1009);
  CHECK(xh_gic_ack(1) == XH_INTID_NONE);
  // the timer's line is a level read from the CPU layer
  xh_gic_enable(0, XH_INTID_VTIMER, true);
  xh_cpu_timer_set(&g_vcpu[0], 1);                                             // long past
  CHECK(xh_gic_pending(0) && xh_gic_ack(0) == XH_INTID_VTIMER);
  xh_cpu_timer_set(&g_vcpu[0], UINT64_MAX);
  xh_gic_eoi(0, XH_INTID_VTIMER);
  CHECK(!xh_gic_pending(0));
  // priority mask 0 holds everything back
  xh_sys_insn pmr = { .read = false, .op0 = 3, .crn = 4, .crm = 6, .op2 = 0 };
  v = 0;
  xh_gic_sysreg(0, &pmr, &v);
  xh_gic_send_sgi(0, 3);
  CHECK(!xh_gic_pending(0));
  v = 0xff;
  xh_gic_sysreg(0, &pmr, &v);
  CHECK(xh_gic_ack(0) == 3);
  xh_gic_eoi(0, 3);
}

// Which lines a GIC change tells (upstream babb0983, oneios-sync-perf): a change that can move one CPU's line notifies that
// CPU only (an SGI, a PPI, an ack, an EOI, the CPU's PMR and IGRPEN1, its redistributor, a routing change: the old and the
// new target); the rare ones that can move any (xh_gic_enable, GICD_CTLR and the distributor's enable banks) notify all. A 4-CPU GIC with a hook that
// counts calls per CPU. Left as test_gic left it: two CPUs, the hook note_line (the MMIO frames stay where test_gic put them).
static unsigned calls[XH_MAX_CPUS];
static bool last_up[XH_MAX_CPUS];
static bool count_line(unsigned cpu, bool up) { calls[cpu]++; last_up[cpu] = up; return false; }
static void calls_clear(void) { memset(calls, 0, sizeof calls); }
#define CALLS(a, b, c, d) (calls[0] == (a) && calls[1] == (b) && calls[2] == (c) && calls[3] == (d))

static void test_gic_lines(void)
{
  xh_cpu_init(4);
  xh_gic_init(4, 0x8000000, 0x80a0000);
  xh_gic_notify = count_line;
  xh_sys_insn igrpen = { .read = false, .op0 = 3, .crn = 12, .crm = 12, .op2 = 7 }, pmr = { .read = false, .op0 = 3, .crn = 4, .crm = 6, .op2 = 0 };
  uint64_t v = 1;
  for (unsigned c = 0; c < 4; c++) CHECK(xh_gic_sysreg(c, &igrpen, &v));
  xh_gic_enable(2, 3, true);                      // SGI 3 on CPU 2
  xh_gic_enable(1, 40, true);                     // SPI 40, routed to CPU 1
  uint64_t takes = 0, waits = 0;
  // an SGI to CPU 2: CPU 2 only
  calls_clear();
  xh_gic_send_sgi(2, 3);
  CHECK(CALLS(0, 0, 1, 0) && last_up[2]);
  CHECK(xh_gic_ack(2) == 3);
  CHECK(CALLS(0, 0, 2, 0) && !last_up[2]);        // down after the ack
  xh_gic_eoi(2, 3);
  CHECK(CALLS(0, 0, 3, 0) && !last_up[2]);
  // an SPI routed to CPU 1: CPU 1 only; the ack and EOI of it too; a level still high is up again after the EOI
  calls_clear();
  xh_gic_set_spi(40, true);
  CHECK(CALLS(0, 1, 0, 0) && last_up[1]);
  CHECK(xh_gic_ack(1) == 40);
  CHECK(CALLS(0, 2, 0, 0) && !last_up[1]);
  xh_gic_eoi(1, 40);
  CHECK(CALLS(0, 3, 0, 0) && last_up[1]);
  // CPU 0 ends an SPI that is routed to CPU 1: both lines are told, nobody else
  calls_clear();
  xh_gic_eoi(0, 40);
  CHECK(CALLS(1, 1, 0, 0) && !last_up[0] && last_up[1]);
  CHECK(xh_gic_ack(1) == 40);
  xh_gic_set_spi(40, false);
  CHECK(!last_up[1]);
  calls_clear();
  xh_gic_eoi(1, 40);
  CHECK(CALLS(0, 1, 0, 0) && !last_up[1] && xh_gic_ack(1) == XH_INTID_NONE);
  // a PPI of CPU 3
  xh_gic_enable(3, 20, true);
  calls_clear();
  xh_gic_set_ppi(3, 20, true);
  CHECK(CALLS(0, 0, 0, 1) && last_up[3]);
  xh_gic_set_ppi(3, 20, false);
  CHECK(CALLS(0, 0, 0, 2) && !last_up[3]);
  // a priority mask write moves only that CPU's line
  calls_clear();
  v = 0xff;
  CHECK(xh_gic_sysreg(3, &pmr, &v));
  CHECK(CALLS(0, 0, 0, 1));
  calls_clear();
  CHECK(xh_gic_sysreg(1, &igrpen, &v));
  CHECK(CALLS(0, 1, 0, 0));
  // xh_gic_enable and GICD_CTLR can move any line: every CPU is told once
  calls_clear();
  xh_gic_enable(0, 41, true);
  CHECK(CALLS(1, 1, 1, 1));
  calls_clear();
  xh_mmio_write(0x8000000, 4, 0x12);
  CHECK(CALLS(1, 1, 1, 1));
  // a routing change tells the old and the new target (SPI 40: CPU 1 to CPU 3), a priority write nobody
  calls_clear();
  xh_mmio_write(0x8000000 + 0x6000 + 8 * 40, 8, 3);
  CHECK(CALLS(0, 1, 0, 1));
  calls_clear();
  xh_mmio_write(0x8000000 + 0x400 + 40, 4, 0x80);
  CHECK(CALLS(0, 0, 0, 0));
  // a redistributor write tells its own CPU (CPU 1's GICR_ISPENDR0 here; test_gic mapped two frames)
  calls_clear();
  xh_mmio_write(0x80a0000 + 0x20000 + 0x10200, 4, 1u << 9);
  CHECK(CALLS(0, 1, 0, 0));
  xh_mmio_write(0x80a0000 + 0x20000 + 0x10280, 4, 1u << 9);
  // and each line is right: SGI 3 held back by CPU 2's mask, offered again when it is lifted
  xh_gic_send_sgi(2, 3);
  CHECK(last_up[2]);
  v = 0;
  CHECK(xh_gic_sysreg(2, &pmr, &v));
  CHECK(!last_up[2]);
  v = 0xff;
  CHECK(xh_gic_sysreg(2, &pmr, &v));
  CHECK(last_up[2] && xh_gic_ack(2) == 3 && !last_up[2]);
  xh_gic_eoi(2, 3);
  xh_gic_lock_stats(&takes, &waits);
  CHECK(takes > 0 && waits == 0);                 // one thread: the lock is never held by another
  xh_gic_init(2, 0x8000000, 0x80a0000);
  xh_gic_notify = note_line;
  xh_cpu_init(2);
  xh_gic_lock_stats(&takes, &waits);
  CHECK(takes == 0 && waits == 0);                // xh_gic_init starts the counts again
}

// Wakes go after the lock (upstream 34c7799c, oneios-sync-perf). The notify hook says whether a wake is owed, as xh_cpu_line does
// (it asks the GIC again while the lock is held, as xh_cpu_line(false) does); the GIC sends each owed wake once, after the outermost
// release. The wake hook records the calling thread's holds of the lock (must be 0) and how often each CPU was woken.
static unsigned wakes[XH_MAX_CPUS];
static bool no_wake[XH_MAX_CPUS], wake_under_lock, owed_left, nested = true;
static bool owe_line(unsigned cpu, bool up)
{
  if (nested) (void)xh_gic_pending(cpu);            // a nested take inside the hook: it must not send anything yet
  return up && !no_wake[cpu];                       // no_wake: the line was up already, or the CPU is the caller
}
static void count_wake(unsigned cpu) { wakes[cpu]++; if (xh_gic_depth() != 0) wake_under_lock = true; }
static void wakes_clear(void) { memset(wakes, 0, sizeof wakes); }
#define WAKES(a, b, c, d) (wakes[0] == (a) && wakes[1] == (b) && wakes[2] == (c) && wakes[3] == (d))
#define NOTHING_OWED() do { if (xh_gic_owed() != 0 || xh_gic_depth() != 0) owed_left = true; } while (0)

static void test_gic_wake(void)
{
  xh_cpu_init(4);
  xh_gic_init(4, 0x8000000, 0x80a0000);
  xh_gic_notify = owe_line;
  xh_gic_wake = count_wake;
  xh_sys_insn igrpen = { .read = false, .op0 = 3, .crn = 12, .crm = 12, .op2 = 7 }, sgi1r = { .read = false, .op0 = 3, .crn = 12, .crm = 11, .op2 = 5 };
  uint64_t v = 1, takes0 = 0, takes1 = 0, waits = 0;
  wake_under_lock = owed_left = false;
  for (unsigned c = 0; c < 4; c++) { CHECK(xh_gic_sysreg(c, &igrpen, &v)); NOTHING_OWED(); }
  for (unsigned c = 0; c < 4; c++) { xh_gic_enable(c, 3, true); NOTHING_OWED(); }
  CHECK(WAKES(0, 0, 0, 0));                         // no line is up yet: nothing owed
  // an SGI to CPU 2: one wake, for CPU 2, after the lock
  xh_gic_send_sgi(2, 3);
  NOTHING_OWED();
  CHECK(WAKES(0, 0, 1, 0));
  // the same while CPU 2's line is up already (the hook says no wake owed): none
  no_wake[2] = true;
  xh_gic_send_sgi(2, 3);
  NOTHING_OWED();
  CHECK(WAKES(0, 0, 1, 0));
  // an ack lowers the line: none; the EOI of a line that is down: none
  CHECK(xh_gic_ack(2) == 3);
  xh_gic_eoi(2, 3);
  NOTHING_OWED();
  CHECK(WAKES(0, 0, 1, 0));
  no_wake[2] = false;
  // one wake per CPU per outermost operation: SGI 4 pending on CPUs 0 and 1 (their wakes suppressed while they are set up),
  // then xh_gic_enable notifies all four lines under one take and wakes the two that are up once each
  no_wake[0] = no_wake[1] = true;
  xh_gic_enable(0, 4, true); xh_gic_enable(1, 4, true);
  xh_gic_send_sgi(0, 4); xh_gic_send_sgi(1, 4);
  no_wake[0] = no_wake[1] = false;
  wakes_clear();
  xh_gic_enable(3, 21, true);
  NOTHING_OWED();
  CHECK(WAKES(1, 1, 0, 0));
  CHECK(xh_gic_ack(0) == 4 && xh_gic_ack(1) == 4);
  xh_gic_eoi(0, 4); xh_gic_eoi(1, 4);
  NOTHING_OWED();
  // ICC_SGI1R to three targets: one take of the lock, three wakes after it
  for (unsigned c = 0; c < 3; c++) xh_gic_enable(c, 5, true);
  wakes_clear();
  nested = false;                                   // the hook's own takes would be counted too
  xh_gic_lock_stats(&takes0, &waits);
  v = 5ull << 24 | 7;                               // SGI 5 to CPUs 0, 1 and 2
  CHECK(xh_gic_sysreg(3, &sgi1r, &v));
  xh_gic_lock_stats(&takes1, &waits);
  NOTHING_OWED();
  CHECK(takes1 - takes0 == 1 && WAKES(1, 1, 1, 0));
  nested = true;
  for (unsigned c = 0; c < 3; c++) { CHECK(xh_gic_ack(c) == 5); xh_gic_eoi(c, 5); }
  CHECK(!wake_under_lock && !owed_left);
  xh_gic_wake = NULL;
  xh_gic_init(2, 0x8000000, 0x80a0000);
  xh_gic_notify = note_line;
  xh_cpu_init(2);
}

// ---- system registers and PSCI ------------------------------------------------------------------
static void test_sysreg(void)
{
  xh_vcpu *v = &g_vcpu[0];
  xh_regs r = { .pc = 0x100 };
  r.x[5] = 0xdeadbeefcafe;
  CHECK(xh_sysreg_emulate(v, &r, 0xd518d085) && v->cpu.tpidr_el1 == 0xdeadbeefcafe && r.pc == 0x104);      // msr tpidr_el1, x5
  CHECK(xh_sysreg_emulate(v, &r, 0xd538d089) && r.x[9] == 0xdeadbeefcafe);                                 // mrs x9, tpidr_el1
  v->cpu.irq_masked = 0;
  CHECK(xh_sysreg_emulate(v, &r, 0xd50342df) && v->cpu.irq_masked == 1);                                   // msr daifset, #2
  CHECK(xh_sysreg_emulate(v, &r, 0xd53b4221) && (r.x[1] & 0x80));                                          // mrs x1, daif
  CHECK(xh_sysreg_emulate(v, &r, 0xd50342ff) && v->cpu.irq_masked == 0);                                   // msr daifclr, #2
  CHECK(xh_sysreg_emulate(v, &r, 0xd5384242) && r.x[2] == 4);                                              // mrs x2, CurrentEL
  r.x[3] = 0x30d00800;
  CHECK(xh_sysreg_emulate(v, &r, 0xd5181003) && xh_sysreg_emulate(v, &r, 0xd5381004) && r.x[4] == 0x30d00800);   // sctlr_el1 shadow
  CHECK(xh_sysreg_emulate(v, &r, 0xd508871f));                                                             // tlbi vmalle1
  CHECK(!xh_sysreg_emulate(v, &r, 0xd69f03e0));                                                            // eret: not emulated
  CHECK(!xh_sysreg_emulate(v, &r, 0x00000000));                                                            // udf
  // the timer registers arm the CPU's timer
  r.x[0] = 12345; r.x[1] = 1;
  CHECK(xh_sysreg_emulate(v, &r, 0xd51be340) && xh_sysreg_emulate(v, &r, 0xd51be321));                     // cntv_cval_el0, cntv_ctl_el0
  CHECK(v->timer_armed && v->timer_deadline == 12345);
  r.x[1] = 3;
  CHECK(xh_sysreg_emulate(v, &r, 0xd51be321) && !v->timer_armed);                                          // masked
  // PSCI
  r.x[0] = XH_PSCI_VERSION;
  CHECK(xh_sysreg_emulate(v, &r, 0xd4000002) && r.x[0] == 0x10000);
  r.x[0] = XH_PSCI_CPU_ON; r.x[1] = 1; r.x[2] = GUEST_PA + 0x1000; r.x[3] = 7;
  CHECK(xh_sysreg_emulate(v, &r, 0xd4000003) && r.x[0] == 0 && g_vcpu[1].started);
  r.x[0] = XH_PSCI_CPU_ON; r.x[1] = 1; r.x[2] = GUEST_PA + 0x1000;
  CHECK(xh_sysreg_emulate(v, &r, 0xd4000002) && (int64_t)r.x[0] == -4);                                    // ALREADY_ON
  r.x[0] = XH_PSCI_CPU_ON; r.x[1] = 1; r.x[2] = 0x10;
  CHECK(xh_sysreg_emulate(v, &r, 0xd4000002) && (int64_t)r.x[0] == -9);                                    // INVALID_ADDRESS
  r.x[0] = XH_PSCI_CPU_ON; r.x[1] = 5; r.x[2] = GUEST_PA;
  CHECK(xh_sysreg_emulate(v, &r, 0xd4000002) && (int64_t)r.x[0] == -2);
  r.x[0] = 0x84000099;
  CHECK(xh_sysreg_emulate(v, &r, 0xd4000002) && (int64_t)r.x[0] == -1);
}

// ---- a guest driver for the virtio devices ------------------------------------------------------
typedef struct { xh_virtio *dev; uint64_t queue_pa[2]; uint16_t avail[2], used_seen[2]; } driver;
struct vdesc { uint64_t addr; uint32_t len; uint16_t flags, next; };
#define R(d, off) xh_virtio_mmio_read((d)->dev, off, 4)
#define W(d, off, v) xh_virtio_mmio_write((d)->dev, off, 4, v)

static bool driver_init(driver *d, uint64_t features, unsigned queues, uint64_t memory)
{
  if (R(d, 0) != 0x74726976 || R(d, 4) != 2) return false;
  W(d, 0x70, 0); W(d, 0x70, 1); W(d, 0x70, 3);
  W(d, 0x24, 0); W(d, 0x20, (uint32_t)features); W(d, 0x24, 1); W(d, 0x20, 1 | (uint32_t)(features >> 32));
  W(d, 0x70, 11);
  if (!(R(d, 0x70) & 8)) return false;
  for (unsigned q = 0; q < queues; q++) {
    d->queue_pa[q] = memory + q * 0x4000;
    d->avail[q] = d->used_seen[q] = 0;
    memset(xh_ram(d->queue_pa[q], 0x4000), 0, 0x4000);
    W(d, 0x30, q);
    if (R(d, 0x34) < 8) return false;
    W(d, 0x38, 8);
    W(d, 0x80, (uint32_t)d->queue_pa[q]); W(d, 0x84, 0);
    W(d, 0x90, (uint32_t)d->queue_pa[q] + 0x1000); W(d, 0x94, 0);
    W(d, 0xa0, (uint32_t)d->queue_pa[q] + 0x2000); W(d, 0xa4, 0);
    W(d, 0x44, 1);
  }
  W(d, 0x70, 15);
  return (R(d, 0x70) & 15) == 15;
}

// Posts a chain of parts (address, length, device-writable) from descriptor `first` and kicks. Returns the used
// length, or -1.
static int64_t driver_send_at(driver *d, unsigned q, unsigned first, const uint64_t parts[][3], unsigned n, bool kick)
{
  struct vdesc *desc = xh_ram(d->queue_pa[q], 0x1000);
  uint16_t *avail = xh_ram(d->queue_pa[q] + 0x1000, 0x1000), *used = xh_ram(d->queue_pa[q] + 0x2000, 0x1000);
  for (unsigned i = 0; i < n; i++)
    desc[first + i] = (struct vdesc){ parts[i][0], (uint32_t)parts[i][1], (uint16_t)((parts[i][2] ? 2 : 0) | (i + 1 < n ? 1 : 0)), (uint16_t)(first + i + 1) };
  avail[2 + d->avail[q] % 8] = (uint16_t)first;
  avail[1] = ++d->avail[q];
  if (!kick) return -1;
  W(d, 0x50, q);
  if (used[1] == d->used_seen[q]) return -1;
  uint32_t length = ((uint32_t *)(used + 2))[2 * (d->used_seen[q] % 8) + 1];
  d->used_seen[q]++;
  return length;
}

// The same; single buffers take one descriptor each, longer chains alternate between the queue's halves (0 and 4).
static int64_t driver_send(driver *d, unsigned q, const uint64_t parts[][3], unsigned n, bool kick)
{
  return driver_send_at(d, q, n == 1 ? d->avail[q] % 8u : (d->avail[q] % 2u) * 4, parts, n, kick);
}

static void test_virtio_blk(const char *dir)
{
  char path[256];
  snprintf(path, sizeof path, "%s/ro.img", dir);
  FILE *f = fopen(path, "wb");
  for (int s = 0; s < 64; s++) { uint8_t sector[512]; memset(sector, s + 1, 512); fwrite(sector, 1, 512, f); }
  fclose(f);
  const char *error = NULL;
  xh_disk_config ro = { 0 };
  strcpy(ro.path, path);
  xh_blk *disk = xh_blk_open(&ro, &error);
  CHECK(disk && xh_blk_bytes(disk) == 64 * 512 && !xh_blk_writable(disk));
  driver d = { .dev = xh_virtio_blk_create(0, 40, disk) };
  CHECK(d.dev != NULL);
  CHECK(R(&d, 8) == 2);
  W(&d, 0x14, 0);
  CHECK(R(&d, 0x10) & (1u << 5));                                              // F_RO, which NativeVirtioBlock requires
  W(&d, 0x14, 1);
  CHECK(R(&d, 0x10) & 1);                                                      // VERSION_1
  CHECK(driver_init(&d, 1u << 5, 1, GUEST_PA + 0x10000));
  CHECK(R(&d, 0x100) == 64 && R(&d, 0x104) == 0);
  struct { uint32_t type, reserved; uint64_t sector; } *req = xh_ram(GUEST_PA + 0x20000, 16);
  uint8_t *data = xh_ram(GUEST_PA + 0x21000, 1024), *status = xh_ram(GUEST_PA + 0x22000, 1);
  *req = (__typeof__(*req)){ 0, 0, 5 };
  *status = 0xff;
  CHECK(driver_send(&d, 0, (const uint64_t[][3]){ { GUEST_PA + 0x20000, 16, 0 }, { GUEST_PA + 0x21000, 1024, 1 }, { GUEST_PA + 0x22000, 1, 1 } }, 3, true) == 1025);
  CHECK(*status == 0 && data[0] == 6 && data[511] == 6 && data[512] == 7);
  CHECK(R(&d, 0x60) == 1);
  W(&d, 0x64, 1);
  CHECK(R(&d, 0x60) == 0);
  *req = (__typeof__(*req)){ 1, 0, 5 };                                        // a write to a read-only disk
  CHECK(driver_send(&d, 0, (const uint64_t[][3]){ { GUEST_PA + 0x20000, 16, 0 }, { GUEST_PA + 0x21000, 512, 0 }, { GUEST_PA + 0x22000, 1, 1 } }, 3, true) == 1 && *status == 1);
  *req = (__typeof__(*req)){ 0, 0, 64 };                                       // past the end
  CHECK(driver_send(&d, 0, (const uint64_t[][3]){ { GUEST_PA + 0x20000, 16, 0 }, { GUEST_PA + 0x21000, 512, 1 }, { GUEST_PA + 0x22000, 1, 1 } }, 3, true) == 1 && *status == 1);
  *req = (__typeof__(*req)){ 0, 0, 0 };                                        // a part outside guest memory: the chain is returned unused
  CHECK(driver_send(&d, 0, (const uint64_t[][3]){ { GUEST_PA + 0x20000, 16, 0 }, { 0x10, 512, 1 }, { GUEST_PA + 0x22000, 1, 1 } }, 3, true) == 0);
  // a driver that does not accept VERSION_1 is refused
  W(&d, 0x70, 0); W(&d, 0x70, 3); W(&d, 0x24, 1); W(&d, 0x20, 0); W(&d, 0x70, 11);
  CHECK(!(R(&d, 0x70) & 8));

  // the writable Data store: created sparse on the first open, seeded from an image, not from a tar
  xh_disk_config rw = { .writable = true, .data_store = true };
  snprintf(rw.path, sizeof rw.path, "%s/data.img", dir);
  strcpy(rw.seed, path);
  xh_blk *store = xh_blk_open(&rw, &error);
  CHECK(store && xh_blk_writable(store) && xh_blk_bytes(store) >= 64 * 512);
  uint8_t sector[512];
  CHECK(store && xh_blk_read(store, 3 * 512, sector, 512) == 0 && sector[0] == 4);       // the seed's content
  memset(sector, 0xee, 512);
  CHECK(store && xh_blk_write(store, 1 << 20, sector, 512) == 0 && xh_blk_flush(store) == 0);
  struct stat st;
  CHECK(stat(rw.path, &st) == 0 && (uint64_t)st.st_blocks * 512 < (16u << 20));           // sparse
  xh_blk_close(store);
  store = xh_blk_open(&rw, &error);                                                       // a second start keeps the data
  CHECK(store && xh_blk_read(store, 1 << 20, sector, 512) == 0 && sector[0] == 0xee);
  driver w = { .dev = xh_virtio_blk_create(0, 41, store) };
  W(&w, 0x14, 0);
  CHECK(!(R(&w, 0x10) & (1u << 5)) && driver_init(&w, 0, 1, GUEST_PA + 0x10000));
  *req = (__typeof__(*req)){ 1, 0, 9 };
  memset(data, 0x77, 512);
  CHECK(driver_send(&w, 0, (const uint64_t[][3]){ { GUEST_PA + 0x20000, 16, 0 }, { GUEST_PA + 0x21000, 512, 0 }, { GUEST_PA + 0x22000, 1, 1 } }, 3, true) == 1 && *status == 0);
  *req = (__typeof__(*req)){ 4, 0, 0 };                                        // flush
  CHECK(driver_send(&w, 0, (const uint64_t[][3]){ { GUEST_PA + 0x20000, 16, 0 }, { GUEST_PA + 0x22000, 1, 1 } }, 2, true) == 1 && *status == 0);
  CHECK(xh_blk_read(store, 9 * 512, sector, 512) == 0 && sector[5] == 0x77);
  // discard: offered by the writable disk only, with its limits in the configuration
  W(&w, 0x14, 0);
  CHECK(R(&w, 0x10) & (1u << 13));
  W(&d, 0x14, 0);
  CHECK(!(R(&d, 0x10) & (1u << 13)));
  CHECK(R(&w, 0x100 + 36) == (1u << 21) && R(&w, 0x100 + 40) == 64 && R(&w, 0x100 + 44) == 8);
  CHECK(R(&d, 0x100 + 36) == 0 && R(&d, 0x100 + 40) == 0 && R(&d, 0x100 + 44) == 0);
  // 3 MiB of data at 8 MiB, then the middle MiB is discarded: zeros there, the neighbours as written, blocks back
  uint8_t *big = malloc(3 << 20);
  memset(big, 0x5a, 3 << 20);
  CHECK(xh_blk_write(store, 8 << 20, big, 3 << 20) == 0 && xh_blk_flush(store) == 0);
  struct stat before, after;
  CHECK(stat(rw.path, &before) == 0);
  struct { uint64_t sector; uint32_t sectors, flags; } *range = (void *)data;
  *req = (__typeof__(*req)){ 11, 0, 0 };
  range[0] = (__typeof__(*range)){ (9u << 20) / 512, (1u << 20) / 512, 0 };
  *status = 0xff;
  CHECK(driver_send(&w, 0, (const uint64_t[][3]){ { GUEST_PA + 0x20000, 16, 0 }, { GUEST_PA + 0x21000, 16, 0 }, { GUEST_PA + 0x22000, 1, 1 } }, 3, true) == 1 && *status == 0);
  CHECK(xh_blk_discarded(store) == (1u << 20));
  // what the host got back is measured on the file: the MiB that was written (a file system may round by a block or two)
  CHECK(xh_blk_freed(store) >= (1u << 20) - 8192 && xh_blk_freed(store) <= (1u << 20));
  // the same range again: it is a hole now, so the guest's count goes up and the host gets nothing more
  uint64_t freed_once = xh_blk_freed(store);
  CHECK(xh_blk_discard(store, 9u << 20, 1u << 20) == 0 && xh_blk_discarded(store) == (2u << 20) && xh_blk_freed(store) == freed_once);
  CHECK(xh_blk_read(store, 8 << 20, big, 3 << 20) == 0);
  bool kept = true, zero = true;
  for (unsigned i = 0; i < (1u << 20); i++) { kept &= big[i] == 0x5a && big[(2u << 20) + i] == 0x5a; zero &= big[(1u << 20) + i] == 0; }
  CHECK(kept && zero);
  CHECK(xh_blk_flush(store) == 0 && stat(rw.path, &after) == 0 && (uint64_t)(before.st_blocks - after.st_blocks) * 512 >= (1u << 20) - 8192);
  CHECK((uint64_t)(before.st_blocks - after.st_blocks) * 512 == freed_once);              // the engine's figure is the file's
  CHECK(after.st_size == before.st_size);                                                 // the disk keeps its size
  // a range that is not on block bounds: only its whole blocks go, the bytes around them stay (two ranges in one request)
  memset(big, 0x33, 3 << 20);
  CHECK(xh_blk_write(store, 8 << 20, big, 3 << 20) == 0);
  range[0] = (__typeof__(*range)){ (8u << 20) / 512 + 1, 16, 0 };                           // sectors 1..16 of the first MiB: block 1 only
  range[1] = (__typeof__(*range)){ (10u << 20) / 512, 7, 0 };                              // less than a block: nothing
  CHECK(driver_send(&w, 0, (const uint64_t[][3]){ { GUEST_PA + 0x20000, 16, 0 }, { GUEST_PA + 0x21000, 32, 0 }, { GUEST_PA + 0x22000, 1, 1 } }, 3, true) == 1 && *status == 0);
  CHECK(xh_blk_read(store, 8 << 20, big, 3 << 20) == 0);
  kept = zero = true;
  for (unsigned i = 0; i < 4096; i++) { kept &= big[i] == 0x33 && big[8192 + i] == 0x33 && big[(2u << 20) + i] == 0x33; zero &= big[4096 + i] == 0; }
  CHECK(kept && zero);
  // refused: a flag, a range past the end, one over the limit, no range at all, a writable data part; the store is unchanged
  uint64_t given = xh_blk_discarded(store);
  range[0] = (__typeof__(*range)){ 0, 8, 1 };
  CHECK(driver_send(&w, 0, (const uint64_t[][3]){ { GUEST_PA + 0x20000, 16, 0 }, { GUEST_PA + 0x21000, 16, 0 }, { GUEST_PA + 0x22000, 1, 1 } }, 3, true) == 1 && *status == 2);
  range[0] = (__typeof__(*range)){ xh_blk_bytes(store) / 512 - 4, 8, 0 };
  CHECK(driver_send(&w, 0, (const uint64_t[][3]){ { GUEST_PA + 0x20000, 16, 0 }, { GUEST_PA + 0x21000, 16, 0 }, { GUEST_PA + 0x22000, 1, 1 } }, 3, true) == 1 && *status == 1);
  range[0] = (__typeof__(*range)){ 0, (1u << 21) + 8, 0 };
  CHECK(driver_send(&w, 0, (const uint64_t[][3]){ { GUEST_PA + 0x20000, 16, 0 }, { GUEST_PA + 0x21000, 16, 0 }, { GUEST_PA + 0x22000, 1, 1 } }, 3, true) == 1 && *status == 1);
  CHECK(driver_send(&w, 0, (const uint64_t[][3]){ { GUEST_PA + 0x20000, 16, 0 }, { GUEST_PA + 0x22000, 1, 1 } }, 2, true) == 1 && *status == 1);
  range[0] = (__typeof__(*range)){ 0, 8, 0 };
  CHECK(driver_send(&w, 0, (const uint64_t[][3]){ { GUEST_PA + 0x20000, 16, 0 }, { GUEST_PA + 0x21000, 16, 1 }, { GUEST_PA + 0x22000, 1, 1 } }, 3, true) == 1 && *status == 1);
  CHECK(driver_send(&w, 0, (const uint64_t[][3]){ { GUEST_PA + 0x20000, 16, 0 }, { GUEST_PA + 0x21000, 24, 0 }, { GUEST_PA + 0x22000, 1, 1 } }, 3, true) == 1 && *status == 1);
  CHECK(xh_blk_discarded(store) == given);
  CHECK(xh_blk_read(store, 9 * 512, sector, 512) == 0 && sector[5] == 0x77);              // sector 9, written earlier, is still there
  // a read-only disk: unsupported, and nothing is read back as changed
  CHECK(xh_blk_discard(disk, 0, 4096) == -1);
  free(big);
  xh_blk_close(store);
  snprintf(path, sizeof path, "%s/seed.tar", dir);
  f = fopen(path, "wb");
  uint8_t tar[8192] = { 0 };
  memcpy(tar + 257, "ustar", 5);
  memset(tar + 4096, 0x42, 512);
  fwrite(tar, 1, sizeof tar, f);
  fclose(f);
  xh_disk_config fresh = { .writable = true };
  snprintf(fresh.path, sizeof fresh.path, "%s/fresh.img", dir);
  strcpy(fresh.seed, path);
  store = xh_blk_open(&fresh, &error);
  CHECK(store && xh_blk_read(store, 4096, sector, 512) == 0 && sector[0] == 0);           // a tar seed is not a disk image
  // the empty container of a set whose OS cannot make one (iOS 7): blocks 5 and 0, over a store that still holds an old block
  static uint8_t record[2][8 + 4096];
  uint64_t number = 5, blocks = xh_blk_bytes(store) / 4096;
  memcpy(record[0], &number, 8);
  memset(record[0] + 8, 0x55, 4096);
  memcpy(record[1] + 8 + 32, "NXSB", 4);
  memcpy(record[1] + 8 + 40, &blocks, 8);
  snprintf(path, sizeof path, "%s/data.container", dir);
  f = fopen(path, "wb");
  fwrite(record, 1, sizeof record[0], f);                                                 // cut short: without block 0
  fclose(f);
  memset(sector, 0x77, 512);
  CHECK(xh_blk_write(store, 7 * 4096, sector, 512) == 0);
  CHECK(xh_blk_make_container(store, path, &error) == -1);
  CHECK(xh_blk_read(store, 7 * 4096, sector, 512) == 0 && sector[0] == 0x77);             // a bad file changes nothing
  f = fopen(path, "wb");
  fwrite(record, 1, sizeof record, f);
  fclose(f);
  CHECK(xh_blk_make_container(store, path, &error) == 1 && xh_blk_bytes(store) == blocks * 4096);
  CHECK(xh_blk_read(store, 7 * 4096, sector, 512) == 0 && sector[0] == 0);
  CHECK(xh_blk_read(store, 5 * 4096, sector, 512) == 0 && sector[0] == 0x55);
  CHECK(xh_blk_read(store, 0, sector, 512) == 0 && !memcmp(sector + 32, "NXSB", 4));
  memset(sector, 0x66, 512);
  CHECK(xh_blk_write(store, 5 * 4096, sector, 512) == 0 && xh_blk_make_container(store, path, &error) == 0);
  CHECK(xh_blk_read(store, 5 * 4096, sector, 512) == 0 && sector[0] == 0x66);             // a store with a container is left alone
  xh_blk_close(store);
}

static void test_virtio_gpu(void)
{
  fake_display = (xh_display){ .width = 8, .height = 4, .stride = 32, .pixels = calloc(4, 32) };
  driver d = { .dev = xh_virtio_gpu_create(0, 42, 8, 4) };
  CHECK(d.dev && R(&d, 8) == 16 && R(&d, 0x108) == 1 && driver_init(&d, 0, 2, GUEST_PA + 0x10000));
  uint32_t *cmd = xh_ram(GUEST_PA + 0x30000, 4096), *resp = xh_ram(GUEST_PA + 0x31000, 4096);
  uint32_t *pixels = xh_ram(GUEST_PA + 0x40000, 8 * 4 * 4);
#define SEND(words, resp_bytes) driver_send(&d, 0, (const uint64_t[][3]){ { GUEST_PA + 0x30000, (words) * 4, 0 }, { GUEST_PA + 0x31000, resp_bytes, 1 } }, 2, true)
  memset(cmd, 0, 4096);
  cmd[0] = 0x100;                                                              // GET_DISPLAY_INFO
  CHECK(SEND(6, 24 + 16 * 24) == 24 + 16 * 24 && resp[0] == 0x1101 && resp[8] == 8 && resp[9] == 4 && resp[10] == 1);
  cmd[0] = 0x101; cmd[6] = 1; cmd[7] = 67; cmd[8] = 8; cmd[9] = 4;             // RESOURCE_CREATE_2D id 1, R8G8B8A8, 8x4
  CHECK(SEND(10, 24) == 24 && resp[0] == 0x1100);
  CHECK(SEND(10, 24) == 24 && resp[0] == 0x1203);                              // the id is taken
  cmd[0] = 0x106; cmd[6] = 1; cmd[7] = 1; cmd[8] = (uint32_t)(GUEST_PA + 0x40000); cmd[9] = 0; cmd[10] = 8 * 4 * 4; cmd[11] = 0;   // ATTACH_BACKING
  CHECK(SEND(12, 24) == 24 && resp[0] == 0x1100);
  for (int i = 0; i < 32; i++) pixels[i] = 0xff000000u | (uint32_t)i << 16 | 0x80u << 8 | 0x11;      // bytes R=0x11, G=0x80, B=i, A=0xff
  cmd[0] = 0x105; cmd[6] = 0; cmd[7] = 0; cmd[8] = 8; cmd[9] = 4; cmd[10] = 0; cmd[11] = 0; cmd[12] = 1; cmd[13] = 0;              // TRANSFER_TO_HOST_2D
  CHECK(SEND(14, 24) == 24 && resp[0] == 0x1100);
  cmd[0] = 0x103; cmd[10] = 0; cmd[11] = 1;                                    // SET_SCANOUT rect, scanout 0, resource 1
  CHECK(SEND(12, 24) == 24 && resp[0] == 0x1100);
  cmd[11] = 9;
  CHECK(SEND(12, 24) == 24 && resp[0] == 0x1203);                              // no such resource
  cmd[10] = 3; cmd[11] = 1;
  CHECK(SEND(12, 24) == 24 && resp[0] == 0x1202);                              // no such scanout
  cmd[0] = 0x104; cmd[6] = 2; cmd[7] = 1; cmd[8] = 4; cmd[9] = 2; cmd[10] = 1; cmd[11] = 0;          // RESOURCE_FLUSH (2,1) 4x2
  cmd[1] = 1; cmd[2] = 0x55; cmd[3] = 0;                                       // with a fence
  CHECK(SEND(12, 24) == 24 && resp[0] == 0x1100 && resp[1] == 1 && resp[2] == 0x55);
  cmd[1] = 0;
  CHECK(flush_rect[0] == 2 && flush_rect[1] == 1 && flush_rect[2] == 4 && flush_rect[3] == 2 && ready_count == 1);
  const uint8_t *px = fake_display.pixels + 1 * 32 + 2 * 4;                    // pixel (2,1) = index 10: B,G,R,X
  CHECK(px[0] == 10 && px[1] == 0x80 && px[2] == 0x11);
  CHECK(fake_display.pixels[0] == 0 && fake_display.pixels[1 * 32 + 6 * 4] == 0);       // outside the flushed rectangle
  cmd[8] = 9;
  CHECK(SEND(12, 24) == 24 && resp[0] == 0x1205);                              // rectangle outside the resource
  // the second display on the 2D path: scanout 1 is refused with no monitor, taken with one, and a flush of its resource lands in the monitor's frame
  cmd[0] = 0x103; cmd[6] = 0; cmd[7] = 0; cmd[8] = 8; cmd[9] = 4; cmd[10] = 1; cmd[11] = 1;
  CHECK(SEND(12, 24) == 24 && resp[0] == 0x1202);
  fake_display2 = (xh_display){ .width = 8, .height = 4, .stride = 32, .pixels = calloc(4, 32) };
  fake_display2_hz = 60;
  CHECK(R(&d, 0x108) == 2);
  CHECK(SEND(12, 24) == 24 && resp[0] == 0x1100);
  cmd[10] = 2;
  CHECK(SEND(12, 24) == 24 && resp[0] == 0x1202);
  flush2_count = 0;
  cmd[0] = 0x104; cmd[6] = 2; cmd[7] = 1; cmd[8] = 4; cmd[9] = 2; cmd[10] = 1; cmd[11] = 0;
  CHECK(SEND(12, 24) == 24 && resp[0] == 0x1100 && flush2_count == 1 && flush2_rect[0] == 2 && flush2_rect[1] == 1 && flush2_rect[2] == 4 && flush2_rect[3] == 2);
  CHECK(fake_display2.pixels[1 * 32 + 2 * 4] == 10 && fake_display2.pixels[1 * 32 + 2 * 4 + 1] == 0x80 && fake_display2.pixels[1 * 32 + 2 * 4 + 2] == 0x11 && fake_display2.pixels[0] == 0);
  free(fake_display2.pixels);
  fake_display2 = (xh_display){ 0 };
  // a half-float 'RGhA' resource on the 2D path: 8 bytes a pixel in the backing, converted on TRANSFER, shown at the flush
  uint16_t *halves = xh_ram(GUEST_PA + 0x4c000, 4 * 2 * 8);
  memset(halves, 0, 4 * 2 * 8);
  halves[4 * 1 + 0] = 0x3c00; halves[4 * 1 + 1] = 0x3800; halves[4 * 1 + 2] = 0x0000; halves[4 * 1 + 3] = 0x3c00;   // pixel (1,0): R 1.0, G 0.5, B 0
  halves[4 * 6 + 2] = 0x4400; halves[4 * 6 + 0] = 0xbc00;                                                      // pixel (2,1): B 4.0 (clamped), R -1.0 (0)
  memset(cmd, 0, 64);
  cmd[0] = 0x101; cmd[6] = 30; cmd[7] = 0x52476841; cmd[8] = 4; cmd[9] = 2;   // RESOURCE_CREATE_2D id 30, 'RGhA', 4x2
  CHECK(SEND(10, 24) == 24 && resp[0] == 0x1100);
  cmd[6] = 31; cmd[7] = 0x52476842;
  CHECK(SEND(10, 24) == 24 && resp[0] == 0x1205);                              // a format it does not know
  cmd[0] = 0x106; cmd[6] = 30; cmd[7] = 1; cmd[8] = (uint32_t)(GUEST_PA + 0x4c000); cmd[9] = 0; cmd[10] = 4 * 2 * 8; cmd[11] = 0;
  CHECK(SEND(12, 24) == 24 && resp[0] == 0x1100);
  cmd[0] = 0x105; cmd[6] = 0; cmd[7] = 0; cmd[8] = 4; cmd[9] = 2; cmd[10] = 0; cmd[11] = 0; cmd[12] = 30; cmd[13] = 0;
  CHECK(SEND(14, 24) == 24 && resp[0] == 0x1100);
  cmd[0] = 0x103; cmd[6] = 0; cmd[7] = 0; cmd[8] = 4; cmd[9] = 2; cmd[10] = 0; cmd[11] = 30;
  CHECK(SEND(12, 24) == 24 && resp[0] == 0x1100);
  memset(fake_display.pixels, 0, 4 * 32);
  cmd[0] = 0x104; cmd[6] = 0; cmd[7] = 0; cmd[8] = 4; cmd[9] = 2; cmd[10] = 30; cmd[11] = 0;
  CHECK(SEND(12, 24) == 24 && resp[0] == 0x1100);
  px = fake_display.pixels + 1 * 4;                                            // (1,0): B,G,R,X
  CHECK(px[0] == 0 && px[1] == 128 && px[2] == 255 && px[3] == 255);
  px = fake_display.pixels + 1 * 32 + 2 * 4;                                   // (2,1)
  CHECK(px[0] == 255 && px[1] == 0 && px[2] == 0);
  cmd[0] = 0x105; cmd[6] = 0; cmd[7] = 0; cmd[8] = 4; cmd[9] = 2; cmd[10] = 8; cmd[11] = 0; cmd[12] = 30; cmd[13] = 0;
  CHECK(SEND(14, 24) == 24 && resp[0] == 0x1205);                              // an offset that runs past the backing
  cmd[0] = 0x102; cmd[6] = 30;                                                 // RESOURCE_UNREF
  CHECK(SEND(8, 24) == 24 && resp[0] == 0x1100);
  cmd[0] = 0x999;
  CHECK(SEND(6, 24) == 24 && resp[0] == 0x1200);
  cmd[0] = 0x102; cmd[6] = 1;                                                  // RESOURCE_UNREF
  CHECK(SEND(8, 24) == 24 && resp[0] == 0x1100);
  {
    // The boot framebuffer scanned out by the guest's display driver (the console) is shown but is not the guest's
    // first frame; the first surface of its own is.
    xh_virtio *boot_dev = xh_virtio_gpu_create(0x1000, 43, 8, 4);
    driver b = { .dev = boot_dev };
    uint64_t video = g_info.video[0];
    int before = ready_count;
    CHECK(boot_dev && driver_init(&b, 0, 2, GUEST_PA + 0x50000));
#define SENDB(words) driver_send(&b, 0, (const uint64_t[][3]){ { GUEST_PA + 0x30000, (words) * 4, 0 }, { GUEST_PA + 0x31000, 24, 1 } }, 2, true)
    for (uint32_t id = 1; id <= 2; id++) {
      uint64_t backing = GUEST_PA + 0x40000 + (id - 1) * 0x1000;
      if (id == 1) g_info.video[0] = backing;                                  // resource 1 is the boot framebuffer
      memset(cmd, 0, 4096);
      cmd[0] = 0x101; cmd[6] = id; cmd[7] = 2; cmd[8] = 8; cmd[9] = 4;         // RESOURCE_CREATE_2D, B8G8R8X8
      CHECK(SENDB(10) == 24 && resp[0] == 0x1100);
      cmd[0] = 0x106; cmd[6] = id; cmd[7] = 1; cmd[8] = (uint32_t)backing; cmd[9] = (uint32_t)(backing >> 32); cmd[10] = 8 * 4 * 4; cmd[11] = 0;
      CHECK(SENDB(12) == 24 && resp[0] == 0x1100);
      memset(cmd, 0, 4096);
      cmd[0] = 0x103; cmd[8] = 8; cmd[9] = 4; cmd[10] = 0; cmd[11] = id;       // SET_SCANOUT
      CHECK(SENDB(12) == 24 && resp[0] == 0x1100);
      cmd[0] = 0x104; cmd[10] = id; cmd[11] = 0;                               // RESOURCE_FLUSH
      flush_rect[2] = 0;
      CHECK(SENDB(12) == 24 && resp[0] == 0x1100 && flush_rect[2] == 8);
      CHECK(ready_count == before + (id == 2));
    }
#undef SENDB
    g_info.video[0] = video;
    memset(cmd, 0, 4096);
  }
  W(&d, 0x70, 0);                                                              // reset frees what is left
  free(fake_display.pixels);
  fake_display.pixels = NULL;
#undef SEND
}

// ---- virtio-gpu 3D: the device against a recording renderer, driven by generated command streams --------------------
#include "gpu3d.h"
#include <dirent.h>
#include <errno.h>
#include <sys/mman.h>
#include <sys/syscall.h>
static uint32_t rnd_seed;
static uint32_t rnd(void) { rnd_seed = rnd_seed * 1664525u + 1013904223u; return rnd_seed >> 8; }
static struct {
  unsigned contexts, blobs, submits, unrefs, attaches, fences;
  uint32_t live[8];                                  // context ids
  uint8_t last[256]; size_t last_size;               // the last SUBMIT_3D's bytes
  xh_gpu_entry entries[4]; unsigned nentries; uint64_t blob_id, blob_size; uint32_t blob_mem, blob_flags, blob_ctx;
  uint32_t host_blob[4]; unsigned nhost;             // HOST3D blobs: pool slot i
} fake;
// What the renderer was asked, in order (the lanes' and the reset's order checks): 'c' a context destroyed, 's' a submit
// (id = its context), 'u' a blob unref'd (id = the resource). The calls come one at a time, under the device's `cmd`.
static struct { char kind; uint32_t id; } fake_ev[512];
static unsigned fake_nev;
static void fake_event(char kind, uint32_t id) { if (fake_nev < 512) fake_ev[fake_nev++] = (typeof(fake_ev[0])){ kind, id }; }
static unsigned fake_capset_count(xh_gpu3d *b) { (void)b; return 1; }
static bool fake_capset_info(xh_gpu3d *b, unsigned i, uint32_t *id, uint32_t *version, uint32_t *size) { (void)b; if (i) return false; *id = 6; *version = 0; *size = 64; return true; }
static size_t fake_capset(xh_gpu3d *b, uint32_t id, uint32_t version, void *out, size_t max)
{
  (void)b; (void)version;
  if (id != 6 || max < 64) return 0;
  for (unsigned i = 0; i < 64; i++) ((uint8_t *)out)[i] = (uint8_t)(0xc0 + i);
  return 64;
}
static int fake_ctx_create(xh_gpu3d *b, uint32_t ctx, uint32_t capset, const char *name, size_t n)
{
  (void)b;
  if (capset != 6 || ctx == 99) return -ENOMEM;
  if ((n != 4 || memcmp(name, "test", 4)) && (n != 14 || memcmp(name, "xnu:backboardd", 14))) return -EINVAL;
  for (unsigned i = 0; i < 8; i++) if (!fake.live[i]) { fake.live[i] = ctx; fake.contexts++; return 0; }
  return -ENOMEM;
}
static void fake_ctx_destroy(xh_gpu3d *b, uint32_t ctx) { (void)b; fake_event('c', ctx); for (unsigned i = 0; i < 8; i++) if (fake.live[i] == ctx) { fake.live[i] = 0; fake.contexts--; } }
static int fake_submit(xh_gpu3d *b, uint32_t ctx, const void *commands, size_t size)
{
  (void)b;
  if (size >= 4 && !memcmp(commands, "\xad\xde\0\0", 4)) return -EINVAL;
  fake_event('s', ctx);
  fake.submits++;
  fake.last_size = size;
  memcpy(fake.last, commands, size < sizeof fake.last ? size : sizeof fake.last);
  return 0;
}
// Ring 0 is retired inside the call (the host's own timeline); ring 9 is refused; the others wait for the test.
static int fake_submit_fence(xh_gpu3d *b, uint32_t ctx, uint32_t ring, uint64_t fence)
{
  fake.fences++;
  if (ring == 9) return -EINVAL;
  if (ring == 0) b->retire(b->dev, ctx, ring, fence);
  return 0;
}
static volatile int fake_blob_held;                  // the lanes' test: blob 0x5105 (bit 0), 0x5106 (bit 1) made once their bit is 0
static volatile uint64_t fake_blob_in;               // the blob held in the fake now (0: none)
static int fake_create_blob(xh_gpu3d *b, uint32_t ctx, uint32_t res, uint32_t mem, uint32_t flags, uint64_t blob_id, uint64_t size, const xh_gpu_entry *entries, unsigned n)
{
  (void)b;
  if (blob_id == 0xbad) return -EINVAL;
  while ((blob_id == 0x5105 || blob_id == 0x5106) && (fake_blob_held & (1 << (blob_id - 0x5105)))) { fake_blob_in = blob_id; usleep(1000); }
  fake_blob_in = 0;
  fake.blobs++;
  fake.blob_ctx = ctx; fake.blob_mem = mem; fake.blob_flags = flags; fake.blob_id = blob_id; fake.blob_size = size;
  fake.nentries = n;
  if (n) memcpy(fake.entries, entries, (n < 4 ? n : 4) * sizeof *entries);
  if (mem == XH_GPU_BLOB_HOST3D && fake.nhost < 4) fake.host_blob[fake.nhost++] = res;
  return 0;
}
static int fake_map_blob(xh_gpu3d *b, uint32_t res, uint64_t *offset, uint32_t *info)
{
  (void)b;
  for (unsigned i = 0; i < fake.nhost; i++) if (fake.host_blob[i] == res) { *offset = 0x200000 + i * 0x4000; *info = XH_GPU_MAP_CACHE_CACHED; return 0; }
  return -EINVAL;
}
static int fake_attach(xh_gpu3d *b, uint32_t ctx, uint32_t res, bool on) { (void)b; (void)ctx; (void)res; fake.attaches += on ? 1 : 100; return 0; }
static void fake_unref(xh_gpu3d *b, uint32_t res) { (void)b; fake_event('u', res); fake.unrefs++; fake.blobs--; }

// Posts one command and lets the device's thread finish. Returns how many commands the device has returned since the last call.
// The bytes that follow the command (extra_bytes) are read from extra_pa.
static uint64_t extra_pa = GUEST_PA + 0x32000;
static unsigned gpu3d_send(driver *d, xh_virtio *dev, unsigned words, unsigned extra_bytes, unsigned resp_bytes)
{
  uint16_t *used = xh_ram(d->queue_pa[0] + 0x2000, 0x1000), seen = d->used_seen[0];
  if (extra_bytes) driver_send(d, 0, (const uint64_t[][3]){ { GUEST_PA + 0x30000, words * 4, 0 }, { extra_pa, extra_bytes, 0 }, { GUEST_PA + 0x31000, resp_bytes, 1 } }, 3, true);
  else driver_send(d, 0, (const uint64_t[][3]){ { GUEST_PA + 0x30000, words * 4, 0 }, { GUEST_PA + 0x31000, resp_bytes, 1 } }, 2, true);
  xh_virtio_gpu_idle(dev);
  unsigned n = (uint16_t)(used[1] - seen);           // driver_send takes an answer that came before it looked
  d->used_seen[0] = used[1];
  return n;
}

// The chunks of a blob over a memfd whose page N begins with the byte N: `want` chunks of pages[i] pages, the first
// page of each being first[i] and the following ones `step` pages apart. Closes and frees them.
// How many descriptors of this process are /dev/udmabuf itself (not the dma-bufs it makes): the device node is opened once
// and kept (gpu3d.c udmabuf_dev), so this goes from 0 to 1 at the first blob and stays there.
static unsigned udmabuf_nodes_open(void)
{
  unsigned found = 0;
  DIR *dir = opendir("/proc/self/fd");
  if (!dir) return ~0u;
  for (struct dirent *e; (e = readdir(dir));) {
    char path[300], target[64];
    snprintf(path, sizeof path, "/proc/self/fd/%s", e->d_name);
    ssize_t n = readlink(path, target, sizeof target - 1);
    if (n > 0 && (target[n] = 0, !strcmp(target, "/dev/udmabuf"))) found++;
  }
  closedir(dir);
  return found;
}

static bool chunks_are(int count, xh_gpu_chunk *chunks, int want, const uint8_t *pages, const uint8_t *first, unsigned step)
{
  bool ok = count == want;
  for (int i = 0; ok && i < count; i++) {
    uint64_t size = (uint64_t)pages[i] * 0x1000;
    uint8_t *view = chunks[i].size == size && lseek(chunks[i].fd, 0, SEEK_END) == (off_t)size ? mmap(NULL, size, PROT_READ, MAP_SHARED, chunks[i].fd, 0) : MAP_FAILED;
    if (view == MAP_FAILED) { ok = false; break; }
    for (unsigned p = 0; p < pages[i]; p++) if (view[p * 0x1000] != (uint8_t)(first[i] + p * step)) ok = false;
    munmap(view, size);
  }
  if (count > 0) xh_gpu3d_chunks_free(chunks, (unsigned)count);
  return ok;
}

static void test_virtio_gpu3d(void)
{
  static xh_gpu3d b = { .capset_count = fake_capset_count, .capset_info = fake_capset_info, .capset = fake_capset, .ctx_create = fake_ctx_create,
                        .ctx_destroy = fake_ctx_destroy, .submit = fake_submit, .submit_fence = fake_submit_fence, .create_blob = fake_create_blob,
                        .map_blob = fake_map_blob, .attach = fake_attach, .unref = fake_unref };
  fake_display = (xh_display){ .width = 8, .height = 4, .stride = 32, .pixels = calloc(4, 32) };
  ready_count = 0;
  driver d = { .dev = xh_virtio_gpu_create_3d(0, 43, 8, 4, &b) };
  xh_virtio *dev = d.dev;
  uint16_t *used = xh_ram(GUEST_PA + 0x10000 + 0x2000, 0x1000);
  CHECK(dev && b.retire && b.dev == dev);
  W(&d, 0x14, 0);
  CHECK(R(&d, 8) == 16 && (R(&d, 0x10) & 0x59) == 0x59 && R(&d, 0x108) == 1 && R(&d, 0x10c) == 1);       // VIRGL, BLOB, CONTEXT_INIT, GUEST_HANDLE; one capset
  CHECK(driver_init(&d, 0x59, 2, GUEST_PA + 0x10000));
  uint32_t *cmd = xh_ram(GUEST_PA + 0x30000, 4096), *resp = xh_ram(GUEST_PA + 0x31000, 4096), *extra = xh_ram(GUEST_PA + 0x32000, 4096);
#define G(words, resp_bytes) gpu3d_send(&d, dev, words, 0, resp_bytes)
#define GX(words, extra_bytes, resp_bytes) gpu3d_send(&d, dev, words, extra_bytes, resp_bytes)
#define CLEAR() (memset(cmd, 0, 4096), memset(resp, 0xee, 256))
  // capsets
  CLEAR(); cmd[0] = 0x108; cmd[6] = 0;
  CHECK(G(8, 40) == 1 && resp[0] == 0x1102 && resp[6] == 6 && resp[7] == 0 && resp[8] == 64);
  cmd[6] = 1;
  CHECK(G(8, 40) == 1 && resp[0] == 0x1102 && resp[6] == 0 && resp[8] == 0);                              // past the last: zeros
  CLEAR(); cmd[0] = 0x109; cmd[6] = 6;
  CHECK(G(8, 24 + 64) == 1 && resp[0] == 0x1103 && ((uint8_t *)resp)[24] == 0xc0 && ((uint8_t *)resp)[87] == 0xff);
  cmd[6] = 2;
  CHECK(G(8, 24 + 64) == 1 && resp[0] == 0x1205);                                                         // no such capset
  // contexts
  CLEAR(); cmd[0] = 0x200; cmd[4] = 5; cmd[6] = 4; cmd[7] = 6; memcpy(&cmd[8], "test", 4);
  CHECK(G(24, 24) == 1 && resp[0] == 0x1100 && fake.contexts == 1 && fake.live[0] == 5);
  CHECK(G(24, 24) == 1 && resp[0] == 0x1204 && fake.contexts == 1);                                       // the id is taken
  cmd[4] = 0;
  CHECK(G(24, 24) == 1 && resp[0] == 0x1204);
  cmd[4] = 99;
  CHECK(G(24, 24) == 1 && resp[0] == 0x1201 && fake.contexts == 1);                                       // the renderer has no memory
  cmd[4] = 6;
  CHECK(G(24, 24) == 1 && resp[0] == 0x1100 && fake.contexts == 2);
  // a context's shmem: a HOST3D blob, mapped from the pool
  CLEAR(); cmd[0] = 0x10c; cmd[4] = 5; cmd[6] = 10; cmd[7] = 2; cmd[8] = 1; cmd[9] = 0; cmd[10] = 0; cmd[12] = 16384;
  CHECK(G(14, 24) == 1 && resp[0] == 0x1100 && fake.blobs == 1 && fake.blob_ctx == 5 && fake.blob_mem == 2 && fake.blob_size == 16384 && fake.nentries == 0);
  CHECK(G(14, 24) == 1 && resp[0] == 0x1203 && fake.blobs == 1);                                          // the id is taken
  cmd[6] = 12; cmd[4] = 7;
  CHECK(G(14, 24) == 1 && resp[0] == 0x1204);                                                             // no such context
  cmd[4] = 5; cmd[9] = 1;
  CHECK(GX(14, 16, 24) == 1 && resp[0] == 0x1205);                                                        // a host blob has no guest pages
  CLEAR(); cmd[0] = 0x208; cmd[4] = 5; cmd[6] = 10;
  CHECK(G(10, 32) == 1 && resp[0] == 0x1106 && resp[6] == (0x80000000u | 1) && resp[7] == 0x200000);     // MAP_INFO_POOL | cached, pool offset
  cmd[6] = 77;
  CHECK(G(10, 32) == 1 && resp[0] == 0x1203);
  // a BO: the guest's pages (HOST3D_GUEST + CREATE_GUEST_HANDLE), two segments
  CLEAR(); cmd[0] = 0x10c; cmd[4] = 5; cmd[6] = 11; cmd[7] = 3; cmd[8] = 9; cmd[9] = 2; cmd[10] = 7; cmd[12] = 0x3000;
  uint64_t segs[4] = { GUEST_PA + 0x50000, 0x2000, GUEST_PA + 0x60000, 0x1000 };
  memcpy(extra, segs, sizeof segs);
  CHECK(GX(14, 32, 24) == 1 && resp[0] == 0x1100 && fake.blobs == 2 && fake.blob_mem == 3 && fake.blob_flags == 9 && fake.blob_id == 7 && fake.nentries == 2);
  CHECK(fake.entries[0].addr == GUEST_PA + 0x50000 && fake.entries[0].length == 0x2000 && fake.entries[1].addr == GUEST_PA + 0x60000 && fake.entries[1].length == 0x1000);
  CLEAR(); cmd[0] = 0x208; cmd[4] = 5; cmd[6] = 11;
  CHECK(G(10, 32) == 1 && resp[0] == 0x1205);                                                             // the guest's own pages are not in the pool
  CLEAR(); cmd[0] = 0x10c; cmd[4] = 5; cmd[6] = 13; cmd[7] = 3; cmd[8] = 9; cmd[9] = 2; cmd[10] = 8; cmd[12] = 0x3000;
  segs[1] = 0x1800; memcpy(extra, segs, sizeof segs);
  CHECK(GX(14, 32, 24) == 1 && resp[0] == 0x1205);                                                        // not whole pages
  segs[1] = 0x2000; segs[2] = 0x1000; memcpy(extra, segs, sizeof segs);
  CHECK(GX(14, 32, 24) == 1 && resp[0] == 0x1205);                                                        // not guest RAM
  segs[2] = GUEST_PA + 0x60000; cmd[12] = 0x4000; memcpy(extra, segs, sizeof segs);
  CHECK(GX(14, 32, 24) == 1 && resp[0] == 0x1205);                                                        // smaller than the blob
  cmd[12] = 0x3000;
  CHECK(GX(14, 16, 24) == 1 && resp[0] == 0x1205);                                                        // fewer segments than it says
  cmd[10] = 0xbad;
  CHECK(GX(14, 32, 24) == 1 && resp[0] == 0x1200 && fake.blobs == 2);                                     // the renderer refuses
  cmd[10] = 8;
  CHECK(GX(14, 32, 24) == 1 && resp[0] == 0x1100 && fake.blobs == 3);                                     // and the id is still free
  // The guest driver's blob sizes (MAX_BLOB_ENTRIES = (1 MiB - 56) / 16 = 65532 entries, the most a 1 MiB request holds): an 80 MiB blob of
  // single pages (20480 entries, refused while the limit was the display's 16384), 16385 (the old limit and one) and the largest request
  // are made; one entry more is refused. The entries are read from the second MiB of the test's RAM (extra_pa), all naming the same 16 pages.
  {
    const unsigned blobs0 = fake.blobs;
    uint64_t *ent = xh_ram(GUEST_PA + 0x100000, 65532 * 16);
    CHECK(ent != NULL);
    for (unsigned i = 0; ent && i < 65532; i++) { ent[2 * i] = GUEST_PA + 0x70000 + (i % 16) * 0x1000; ent[2 * i + 1] = 0x1000; }
    extra_pa = GUEST_PA + 0x100000;
    const unsigned counts[3] = { 20480, 16385, 65532 };
    for (unsigned k = 0; k < 3; k++) {
      CLEAR(); cmd[0] = 0x10c; cmd[4] = 5; cmd[6] = 20 + k; cmd[7] = 3; cmd[8] = 9; cmd[9] = counts[k]; cmd[10] = 20 + k; cmd[12] = counts[k] * 0x1000;
      CHECK(GX(14, counts[k] * 16, 24) == 1 && resp[0] == 0x1100 && fake.blobs == blobs0 + k + 1 && fake.nentries == counts[k] && fake.blob_size == counts[k] * 0x1000ull);
    }
    CLEAR(); cmd[0] = 0x10c; cmd[4] = 5; cmd[6] = 23; cmd[7] = 3; cmd[8] = 9; cmd[9] = 65533; cmd[10] = 23; cmd[12] = 65533 * 0x1000;
    CHECK(GX(14, 65532 * 16, 24) == 1 && resp[0] == 0x1205 && fake.blobs == blobs0 + 3);                    // one more than the request can hold
    extra_pa = GUEST_PA + 0x32000;
    for (unsigned k = 0; k < 3; k++) { CLEAR(); cmd[0] = 0x102; cmd[6] = 20 + k; CHECK(G(8, 24) == 1 && resp[0] == 0x1100); }
    CHECK(fake.blobs == blobs0);
  }
  // attach, detach
  CLEAR(); cmd[0] = 0x202; cmd[4] = 6; cmd[6] = 11;
  CHECK(G(8, 24) == 1 && resp[0] == 0x1100 && fake.attaches == 1);
  cmd[0] = 0x203;
  CHECK(G(8, 24) == 1 && resp[0] == 0x1100 && fake.attaches == 101);
  cmd[6] = 55;
  CHECK(G(8, 24) == 1 && resp[0] == 0x1203);
  // SUBMIT_3D: the stream reaches the renderer whole, also when it is a part of its own in the chain
  CLEAR(); cmd[0] = 0x207; cmd[4] = 5; cmd[6] = 12; cmd[8] = 0x11111111; cmd[9] = 0x22222222; cmd[10] = 0x33333333;
  CHECK(G(11, 24) == 1 && resp[0] == 0x1100 && resp[1] == 0 && fake.submits == 1 && fake.last_size == 12 && !memcmp(fake.last, &cmd[8], 12));
  for (unsigned i = 0; i < 50; i++) extra[i] = i * 0x01010101u;
  cmd[6] = 200;
  CHECK(GX(8, 200, 24) == 1 && resp[0] == 0x1100 && fake.submits == 2 && fake.last_size == 200 && !memcmp(fake.last, extra, 200));
  cmd[6] = 204;
  CHECK(GX(8, 200, 24) == 1 && resp[0] == 0x1205 && fake.submits == 2);                                   // longer than the chain
  cmd[6] = 0;
  CHECK(G(8, 24) == 1 && resp[0] == 0x1205);
  cmd[6] = 8; cmd[8] = 0xdead;
  CHECK(G(10, 24) == 1 && resp[0] == 0x1200 && fake.submits == 2);                                        // the renderer refuses the stream
  cmd[4] = 8; cmd[8] = 1;
  CHECK(G(10, 24) == 1 && resp[0] == 0x1204);
  // fences. On the context's ring 1: the command stays with the device until the ring passes the fence.
  CLEAR(); cmd[0] = 0x207; cmd[1] = 3; cmd[2] = 1; cmd[4] = 5; cmd[5] = 1; cmd[6] = 4; cmd[8] = 0xaa;
  uint16_t before = used[1];
  CHECK(G(9, 24) == 0 && fake.submits == 3 && fake.fences == 1 && used[1] == before);
  CHECK(resp[0] == 0x1100 && resp[1] == 3 && resp[2] == 1 && resp[4] == 5 && (resp[5] & 0xff) == 1);      // the response is written, the chain is held
  cmd[2] = 2;
  CHECK(G(9, 24) == 0 && fake.submits == 4);
  cmd[2] = 3;
  CHECK(G(9, 24) == 0 && fake.submits == 5);
  cmd[1] = 0; cmd[2] = 0;
  CHECK(G(9, 24) == 1 && fake.submits == 6);                                                              // an unfenced one passes the held ones
  b.retire(dev, 6, 1, 3);                                                                                 // another context's ring: nothing
  b.retire(dev, 5, 2, 3);                                                                                 // another ring: nothing
  CHECK(used[1] == d.used_seen[0]);
  b.retire(dev, 5, 1, 2);                                                                                 // fences 1 and 2 (the renderer may name only the latest)
  CHECK((uint16_t)(used[1] - d.used_seen[0]) == 2);
  b.retire(dev, 5, 1, 3);
  CHECK((uint16_t)(used[1] - d.used_seen[0]) == 3 && R(&d, 0x60) == 1);
  d.used_seen[0] = used[1];
  cmd[1] = 3; cmd[2] = 9; cmd[5] = 0;
  CHECK(G(9, 24) == 1 && resp[2] == 9);                                                                   // ring 0: retired inside the call
  cmd[5] = 9;
  CHECK(G(9, 24) == 1);                                                                                   // a fence the renderer refuses is not held
  cmd[1] = 1; cmd[2] = 0x77; cmd[5] = 0;
  CHECK(G(9, 24) == 1 && resp[1] == 1 && resp[2] == 0x77 && fake.fences == 5);                            // the device's own ring: at once, the renderer not asked
  // a fenced command of a context that is destroyed comes back
  cmd[1] = 3; cmd[2] = 4; cmd[5] = 1;
  CHECK(G(9, 24) == 0);
  CLEAR(); cmd[0] = 0x201; cmd[4] = 5;
  CHECK(G(6, 24) == 2 && resp[0] == 0x1100 && fake.contexts == 1 && fake.live[0] == 0);
  CHECK(G(6, 24) == 1 && resp[0] == 0x1204);
  // the display's surface: a guest blob as the scanout, its rows copied at the flush
  CLEAR(); cmd[0] = 0x10c; cmd[6] = 20; cmd[7] = 1; cmd[8] = 8; cmd[9] = 1; cmd[12] = 0x1000;
  segs[0] = GUEST_PA + 0x40000; segs[1] = 0x1000; memcpy(extra, segs, 16);
  CHECK(GX(14, 16, 24) == 1 && resp[0] == 0x1100 && fake.blob_mem == 1 && fake.blob_ctx == 0);
  uint32_t *pixels = xh_ram(GUEST_PA + 0x40000, 0x1000);
  for (int i = 0; i < 4 * 10; i++) pixels[i] = 0x00102000u | (uint32_t)i;                                 // BGRX, stride 40: B = index
  CLEAR(); cmd[0] = 0x10d; cmd[8] = 8; cmd[9] = 4; cmd[10] = 0; cmd[11] = 20; cmd[12] = 8; cmd[13] = 4; cmd[14] = 2; cmd[16] = 40;
  CHECK(G(24, 24) == 1 && resp[0] == 0x1100);
  cmd[16] = 16;
  CHECK(G(24, 24) == 1 && resp[0] == 0x1205);                                                             // a stride shorter than a row
  cmd[16] = 40; cmd[13] = 200;
  CHECK(G(24, 24) == 1 && resp[0] == 0x1205);                                                             // more rows than the blob holds
  cmd[13] = 4; cmd[11] = 11;
  CHECK(G(24, 24) == 1 && resp[0] == 0x1100);                                                             // any guest blob can be one
  cmd[11] = 10;
  CHECK(G(24, 24) == 1 && resp[0] == 0x1203);                                                             // not the renderer's own
  cmd[11] = 20;
  CHECK(G(24, 24) == 1 && resp[0] == 0x1100);
  CLEAR(); cmd[0] = 0x104; cmd[1] = 1; cmd[2] = 5; cmd[6] = 1; cmd[7] = 2; cmd[8] = 3; cmd[9] = 2; cmd[10] = 20;                    // flush (1,2) 3x2, fenced
  CHECK(G(12, 24) == 1 && resp[0] == 0x1100 && resp[2] == 5 && ready_count == 1);
  CHECK(flush_rect[0] == 1 && flush_rect[1] == 2 && flush_rect[2] == 3 && flush_rect[3] == 2);
  const uint8_t *px = fake_display.pixels + 2 * 32 + 1 * 4;
  CHECK(px[0] == 21 && px[1] == 0x20 && px[2] == 0x10 && fake_display.pixels[3 * 32 + 3 * 4] == 33 && fake_display.pixels[0] == 0 && fake_display.pixels[2 * 32 + 4 * 4] == 0);
  // the second display, scanout 1: with no monitor the device has one scanout and refuses a second; with one it has two modes
  CLEAR(); cmd[0] = 0x10d; cmd[8] = 8; cmd[9] = 4; cmd[10] = 1; cmd[11] = 20; cmd[12] = 8; cmd[13] = 4; cmd[14] = 2; cmd[16] = 40;
  CHECK(G(24, 24) == 1 && resp[0] == 0x1202);                                                              // no such scanout
  CLEAR(); cmd[0] = 0x100;
  CHECK(G(6, 24 + 16 * 24) == 1 && resp[0] == 0x1101 && resp[8] == 8 && resp[10] == 1 && resp[14] == 0 && resp[16] == 0);
  fake_display2 = (xh_display){ .width = 8, .height = 4, .stride = 32, .pixels = calloc(4, 32) };
  fake_display2_hz = 60;
  CHECK(R(&d, 0x108) == 2);
  CLEAR(); cmd[0] = 0x100;
  CHECK(G(6, 24 + 16 * 24) == 1 && resp[0] == 0x1101 && resp[8] == 8 && resp[9] == 4 && resp[10] == 1 && resp[14] == 8 && resp[15] == 4 && resp[16] == 1 && resp[17] == 0);
  // the monitor's hot plug: with none connected scanout 1 keeps its size and is disabled; a change sets events_read (the display
  // event) and the configuration interrupt; events_clear clears it; plugged in again, scanout 1 is enabled
  CHECK(fake_display2_changed && fake_display2_changed_arg == d.dev && R(&d, 0x100) == 0);
  W(&d, 0x064, R(&d, 0x060));
  fake_display2_connected = false;
  fake_display2_changed(fake_display2_changed_arg);
  CHECK(R(&d, 0x100) == 1 && (R(&d, 0x060) & 2));
  CLEAR(); cmd[0] = 0x100;
  CHECK(G(6, 24 + 16 * 24) == 1 && resp[0] == 0x1101 && resp[14] == 8 && resp[15] == 4 && resp[16] == 0);
  W(&d, 0x104, 1);
  W(&d, 0x064, 2);
  CHECK(R(&d, 0x100) == 0 && !(R(&d, 0x060) & 2));
  fake_display2_connected = true;
  fake_display2_changed(fake_display2_changed_arg);
  CHECK(R(&d, 0x100) == 1);
  W(&d, 0x104, 1);
  W(&d, 0x064, 2);
  CLEAR(); cmd[0] = 0x100;
  CHECK(G(6, 24 + 16 * 24) == 1 && resp[0] == 0x1101 && resp[16] == 1);
  CLEAR(); cmd[0] = 0x10d; cmd[8] = 8; cmd[9] = 4; cmd[10] = 1; cmd[11] = 20; cmd[12] = 8; cmd[13] = 4; cmd[14] = 2; cmd[16] = 40;
  CHECK(G(24, 24) == 1 && resp[0] == 0x1100);
  cmd[10] = 2;
  CHECK(G(24, 24) == 1 && resp[0] == 0x1202);                                                              // there is no scanout 2
  flush2_count = 0;
  CLEAR(); cmd[0] = 0x104; cmd[1] = 1; cmd[2] = 6; cmd[6] = 2; cmd[7] = 1; cmd[8] = 4; cmd[9] = 2; cmd[10] = 20;       // flush (2,1) 4x2 of the resource both scanouts show
  CHECK(G(12, 24) == 1 && resp[0] == 0x1100 && resp[2] == 6);
  CHECK(flush2_count == 1 && flush2_rect[0] == 2 && flush2_rect[1] == 1 && flush2_rect[2] == 4 && flush2_rect[3] == 2);
  CHECK(flush_rect[0] == 2 && flush_rect[1] == 1);                                                         // and scanout 0 got it too
  const uint8_t *p2 = fake_display2.pixels + 1 * 32 + 2 * 4;                                               // blob pixel 1 * 10 + 2 = 12
  CHECK(p2[0] == 12 && p2[1] == 0x20 && p2[2] == 0x10 && fake_display2.pixels[0] == 0);
  CLEAR(); cmd[0] = 0x10d; cmd[8] = 0; cmd[9] = 0; cmd[10] = 1; cmd[11] = 0;                               // scanout 1 off
  CHECK(G(24, 24) == 1 && resp[0] == 0x1100);
  flush2_count = 0;
  CLEAR(); cmd[0] = 0x104; cmd[1] = 1; cmd[2] = 7; cmd[6] = 0; cmd[7] = 0; cmd[8] = 4; cmd[9] = 2; cmd[10] = 20;
  CHECK(G(12, 24) == 1 && resp[0] == 0x1100 && flush2_count == 0);
  // a foldable (fold.c): the lit panel's scanout goes to the one output, the other one's flushes copy nothing
  {
    extern void xh_fold_stop(void);
    xh_fold_start(0);
#define SCANOUT1(id) do { CLEAR(); cmd[0] = 0x10d; cmd[8] = 8; cmd[9] = 4; cmd[10] = 1; cmd[11] = (id); cmd[12] = 8; cmd[13] = 4; cmd[14] = 2; cmd[16] = 40; CHECK(G(24, 24) == 1 && resp[0] == 0x1100); } while (0)
#define FLUSH() do { memset(flush_rect, 0, sizeof flush_rect); CLEAR(); cmd[0] = 0x104; cmd[1] = 1; cmd[2] = 7; cmd[6] = 2; cmd[7] = 1; cmd[8] = 4; cmd[9] = 2; cmd[10] = 20; CHECK(G(12, 24) == 1 && resp[0] == 0x1100); } while (0)
    FLUSH();                                                    // the cover, lit
    CHECK(flush_rect[0] == 2 && flush_rect[1] == 1);
    SCANOUT1(20);
    FLUSH();                                                    // the inner panel, dark
    CHECK(flush_rect[2] == 0 && flush2_count == 0 && xh_fold_lit() == 0);
    xh_fold_angle(18000);
    CHECK(xh_fold_lit() == 1);
    FLUSH();
    CHECK(flush_rect[0] == 2 && flush_rect[1] == 1 && flush2_count == 0);     // lit: on the output, no second one
    SCANOUT1(0);
    FLUSH();                                                    // the cover, dark now
    CHECK(flush_rect[2] == 0);
    xh_fold_stop();
#undef SCANOUT1
#undef FLUSH
  }
  free(fake_display2.pixels);
  fake_display2 = (xh_display){ 0 };
  // a frame big enough to be copied in bands on several threads: 320x240 over 75 guest pages in a shuffled order (rows
  // cross pages), a display stride wider than a row; every pixel lands where it belongs, in both byte orders
  {
    const xh_display small = fake_display;
    enum { FW = 320, FH = 240, PAGES = FW * FH * 4 / 0x1000, DSTRIDE = FW * 4 + 64 };
    fake_display = (xh_display){ .width = FW, .height = FH, .stride = DSTRIDE, .pixels = calloc(FH, DSTRIDE) };
    uint64_t big[PAGES * 2];
    unsigned slot[PAGES];
    for (unsigned i = 0; i < PAGES; i++) slot[i] = (i * 37 + 11) % PAGES;                                // 37 and 75 share no factor
    for (unsigned i = 0; i < PAGES; i++) { big[2 * i] = GUEST_PA + 0x80000 + (uint64_t)slot[i] * 0x1000; big[2 * i + 1] = 0x1000; }
    for (unsigned i = 0; i < PAGES; i++) {                                                               // pixel n: B = n, G = n >> 8, R = n >> 16 ^ 0x5a
      uint32_t *page = xh_ram(big[2 * i], 0x1000);
      for (unsigned k = 0; k < 0x400; k++) { uint32_t n = i * 0x400 + k; page[k] = (n & 0xffffu) | ((((n >> 16) ^ 0x5au) & 0xffu) << 16) | 0xcc000000u; }
    }
    CLEAR(); cmd[0] = 0x10c; cmd[6] = 30; cmd[7] = 1; cmd[8] = 8; cmd[9] = PAGES; cmd[12] = FW * FH * 4;
    memcpy(extra, big, sizeof big);
    CHECK(GX(14, sizeof big, 24) == 1 && resp[0] == 0x1100);
    static const uint32_t formats[] = { 2, 134 };                                                        // B,G,R,X as it is; R,G,B,X swapped
    for (unsigned f = 0; f < 2; f++) {
      memset(fake_display.pixels, 0, (size_t)FH * DSTRIDE);
      CLEAR(); cmd[0] = 0x10d; cmd[8] = FW; cmd[9] = FH; cmd[11] = 30; cmd[12] = FW; cmd[13] = FH; cmd[14] = formats[f]; cmd[16] = FW * 4;
      CHECK(G(24, 24) == 1 && resp[0] == 0x1100);
      CLEAR(); cmd[0] = 0x104; cmd[8] = FW; cmd[9] = FH; cmd[10] = 30;
      flush_rect[2] = 0;
      CHECK(G(12, 24) == 1 && resp[0] == 0x1100 && flush_rect[2] == FW && flush_rect[3] == FH);
      unsigned ok = 0;                                                                                   // many in a row: the copy's jobs move on
      for (unsigned k = 0; k < 40; k++) ok += G(12, 24) == 1 && resp[0] == 0x1100;
      CHECK(ok == 40);
      unsigned wrong = 0;
      for (unsigned y = 0; y < FH; y++)
        for (unsigned x = 0; x < FW; x++) {
          uint32_t n = y * FW + x, b = n & 0xff, g = n >> 8 & 0xff, r = ((n >> 16) ^ 0x5a) & 0xff;
          const uint8_t *q = fake_display.pixels + (size_t)y * DSTRIDE + x * 4;
          if (f == 1) { uint32_t t = b; b = r; r = t; }
          wrong += q[0] != b || q[1] != g || q[2] != r || q[3] != 0xcc;
        }
      for (unsigned y = 0; y < FH; y++) for (unsigned k = FW * 4; k < DSTRIDE; k++) wrong += fake_display.pixels[(size_t)y * DSTRIDE + k] != 0;
      CHECK(wrong == 0);
    }
    // the helper's own buffers: a flush of a small rectangle writes the whole frame into the buffer taken (they take turns,
    // so it holds an older frame), shows it, and leaves xnuhost's frame and its flush alone; with none free, nothing
    {
      enum { RSTRIDE = FW * 4 + 128 };
      fake_ring = (xh_display){ .width = FW, .height = FH, .stride = RSTRIDE, .pixels = calloc(FH, RSTRIDE) };
      fake_ring_mode = 1;
      memset(fake_display.pixels, 0, (size_t)FH * DSTRIDE);
      CLEAR(); cmd[0] = 0x10d; cmd[8] = FW; cmd[9] = FH; cmd[11] = 30; cmd[12] = FW; cmd[13] = FH; cmd[14] = 2; cmd[16] = FW * 4;
      CHECK(G(24, 24) == 1 && resp[0] == 0x1100);
      CLEAR(); cmd[0] = 0x104; cmd[6] = 5; cmd[7] = 6; cmd[8] = 10; cmd[9] = 10; cmd[10] = 30;
      flush_rect[2] = 0;
      CHECK(G(12, 24) == 1 && resp[0] == 0x1100 && ring_shown == 1 && ring_unshown == 0 && flush_rect[2] == 0);
      unsigned wrong = 0, untouched = 0;
      for (unsigned y = 0; y < FH; y++)
        for (unsigned x = 0; x < FW; x++) {
          uint32_t n = y * FW + x;
          const uint8_t *q = fake_ring.pixels + (size_t)y * RSTRIDE + x * 4;
          wrong += q[0] != (n & 0xff) || q[1] != (n >> 8 & 0xff) || q[2] != (((n >> 16) ^ 0x5a) & 0xff) || q[3] != 0xcc;
          untouched += fake_display.pixels[(size_t)y * DSTRIDE + x * 4 + 3] == 0;
        }
      CHECK(wrong == 0 && untouched == FW * FH);
      // a buffer the helper asked for as R,G,B,A: the same frame with B and R swapped
      fake_ring.rgbx = true;
      CHECK(G(12, 24) == 1 && resp[0] == 0x1100 && ring_shown == 2);
      wrong = 0;
      for (unsigned y = 0; y < FH; y++)
        for (unsigned x = 0; x < FW; x++) {
          uint32_t n = y * FW + x;
          const uint8_t *q = fake_ring.pixels + (size_t)y * RSTRIDE + x * 4;
          wrong += q[2] != (n & 0xff) || q[1] != (n >> 8 & 0xff) || q[0] != (((n >> 16) ^ 0x5a) & 0xff) || q[3] != 0xcc;
        }
      CHECK(wrong == 0);
      fake_ring.rgbx = false;
      ring_shown = 1;
      fake_ring_mode = -1;
      memset(fake_ring.pixels, 0, (size_t)FH * RSTRIDE);
      CHECK(G(12, 24) == 1 && resp[0] == 0x1100 && ring_shown == 1 && flush_rect[2] == 0 && fake_ring.pixels[0] == 0 && fake_display.pixels[3] == 0);
      fake_ring_mode = 0;
      free(fake_ring.pixels);
      fake_ring.pixels = NULL;
    }
    // 10-bit packed words ('w30r' XR and 'l10r' unorm): pixel n holds R = n, G = 7n + 3, B = 13n + 5 (mod 1024), so every one of the 1024 codes
    // goes through every channel (76800 pixels, 1024 divides none of the three cycles' gaps); alpha bits are noise. Shown opaque, in both byte
    // orders; the ring buffer's R,G,B order is the display's other path. The rule: XR code <= 384 -> 0, >= 894 -> 255, else (code - 384 + 1) / 2;
    // unorm (code * 255 + 511) / 1023.
    {
      enum { RSTRIDE = FW * 4 + 128 };
      for (unsigned i = 0; i < PAGES; i++) {
        uint32_t *page = xh_ram(big[2 * i], 0x1000);
        for (unsigned k = 0; k < 0x400; k++) {
          uint32_t n = i * 0x400 + k;
          page[k] = (n & 1023u) << 20 | ((7 * n + 3) & 1023u) << 10 | ((13 * n + 5) & 1023u) | (n * 2654435761u & 3u) << 30;
        }
      }
      static const uint32_t codes[] = { 0x77333072, 0x6c313072 };
      fake_ring = (xh_display){ .width = FW, .height = FH, .stride = RSTRIDE, .pixels = calloc(FH, RSTRIDE) };
      for (unsigned f = 0; f < 2; f++)
        for (unsigned order = 0; order < 2; order++) {
          fake_ring_mode = order;                                                                          // 0: the display's B,G,R,X; 1: the helper's ring, R,G,B,X
          fake_ring.rgbx = order == 1;
          xh_display *out = order ? &fake_ring : &fake_display;
          const unsigned stride = order ? RSTRIDE : DSTRIDE;
          memset(out->pixels, 0, (size_t)FH * stride);
          CLEAR(); cmd[0] = 0x10d; cmd[8] = FW; cmd[9] = FH; cmd[11] = 30; cmd[12] = FW; cmd[13] = FH; cmd[14] = codes[f]; cmd[16] = FW * 4;
          CHECK(G(24, 24) == 1 && resp[0] == 0x1100);
          CLEAR(); cmd[0] = 0x104; cmd[8] = FW; cmd[9] = FH; cmd[10] = 30;
          CHECK(G(12, 24) == 1 && resp[0] == 0x1100);
          unsigned wrong = 0;
          bool seen[3][256] = { { false } };
          for (unsigned y = 0; y < FH; y++)
            for (unsigned x = 0; x < FW; x++) {
              uint32_t n = y * FW + x, c[3] = { n & 1023u, (7 * n + 3) & 1023u, (13 * n + 5) & 1023u }, e[3];   // R, G, B codes
              for (int j = 0; j < 3; j++) e[j] = f == 0 ? (c[j] <= 384 ? 0 : c[j] >= 894 ? 255 : (c[j] - 384 + 1) / 2) : (c[j] * 255 + 511) / 1023;
              const uint8_t *q = out->pixels + (size_t)y * stride + x * 4;
              const unsigned red = order ? 0 : 2, blue = order ? 2 : 0;
              wrong += q[red] != e[0] || q[1] != e[1] || q[blue] != e[2] || q[3] != 255;
            }
          CHECK(wrong == 0);
          (void)seen;
        }
      fake_ring_mode = 0;
      fake_ring.rgbx = false;
      free(fake_ring.pixels);
      fake_ring.pixels = NULL;
      CLEAR(); cmd[0] = 0x10d; cmd[8] = FW; cmd[9] = FH; cmd[11] = 30; cmd[12] = FW; cmd[13] = FH; cmd[14] = 0x77333073; cmd[16] = FW * 4;
      CHECK(G(24, 24) == 1 && resp[0] == 0x1205);                                                          // the next four-character code is not one it knows
    }
    // back to the small scanout for what follows
    free(fake_display.pixels);
    fake_display = small;
    CLEAR(); cmd[0] = 0x10d; cmd[8] = 8; cmd[9] = 4; cmd[11] = 20; cmd[12] = 8; cmd[13] = 4; cmd[14] = 2; cmd[16] = 40;
    CHECK(G(24, 24) == 1 && resp[0] == 0x1100);
  }
  // the frame timeline on request: a request file naming 50 ms, commands meanwhile, the records written after it
  {
    char folder[] = "/tmp/xh-trace-XXXXXX", path[64], line[160];
    CHECK(mkdtemp(folder) != NULL);
    snprintf(path, sizeof path, "%s/frames-trace", folder);
    FILE *f = fopen(path, "w");
    CHECK(f && fputs("50\n", f) >= 0 && fclose(f) == 0);
    xh_virtio_gpu_trace_folder(folder);
    CLEAR(); cmd[0] = 0x104; cmd[8] = 8; cmd[9] = 4; cmd[10] = 20;
    CHECK(G(12, 24) == 1 && resp[0] == 0x1100);                                                           // starts it, recorded (its kick is not)
    CHECK(G(12, 24) == 1 && resp[0] == 0x1100);                                                           // a flush, recorded
    CLEAR(); cmd[0] = 0x207; cmd[1] = 3; cmd[2] = 0x55; cmd[4] = 6; cmd[5] = 1; cmd[6] = 4; cmd[8] = 0xaa;
    CHECK(G(9, 24) == 0);                                                                                 // a fenced submission (context 6, ring 1): held
    b.retire(dev, 6, 1, 0x55);
    CHECK((uint16_t)(used[1] - d.used_seen[0]) == 1);                                                     // given back at the retire
    d.used_seen[0] = used[1];
    usleep(60000);
    CLEAR(); cmd[0] = 0x104; cmd[8] = 8; cmd[9] = 4; cmd[10] = 20;
    CHECK(G(12, 24) == 1 && resp[0] == 0x1100);                                                           // past 50 ms: written out
    CHECK(access(path, F_OK) != 0);                                                                      // the request is gone
    snprintf(path, sizeof path, "%s/frames-trace.txt", folder);
    f = fopen(path, "r");
    unsigned flushes = 0, kicks = 0, header = 0, submits = 0, retires = 0, given = 0;
    while (f && fgets(line, sizeof line, f)) {
      unsigned long long t0, t1, fence;
      char kind, lane;
      unsigned type, ctx, status;
      if (line[0] == '#') { header++; continue; }
      if (sscanf(line, "%llu %c %llu %x %u %llu %c %x", &t0, &kind, &t1, &type, &ctx, &fence, &lane, &status) != 8) continue;
      if (kind == 'C' && type == 0x104 && t1 >= t0 && lane == 'f') flushes++;
      if (kind == 'C' && type == 0x207 && ctx == 6 && fence == 0x55 && lane == 's') submits++;
      if (kind == 'R' && ctx == 6 && fence == 0x55 && lane == '1') retires++;
      if (kind == 'G' && ctx == 6 && fence == 0x55) given++;
      if (kind == 'K') kicks++;
    }
    if (f) fclose(f);
    if (!(header == 1 && flushes == 2 && kicks >= 2)) printf("trace: header %u flushes %u kicks %u\n", header, flushes, kicks);
    CHECK(header == 1 && flushes == 2 && kicks >= 2);                                                     // the one that wrote it out is not in it
    CHECK(submits == 1 && retires == 1 && given == 1);
    unlink(path);
    xh_virtio_gpu_trace_folder(NULL);
    rmdir(folder);
  }
  // the 2D commands stay
  CLEAR(); cmd[0] = 0x100;
  CHECK(G(6, 24 + 16 * 24) == 1 && resp[0] == 0x1101 && resp[8] == 8 && resp[9] == 4);
  cmd[0] = 0x101; cmd[6] = 20; cmd[7] = 67; cmd[8] = 8; cmd[9] = 4;
  CHECK(G(10, 24) == 1 && resp[0] == 0x1203);                                                             // a blob has the id
  cmd[6] = 1;
  CHECK(G(10, 24) == 1 && resp[0] == 0x1100);
  // unref
  CLEAR(); cmd[0] = 0x102; cmd[6] = 11;
  unsigned blobs = fake.blobs;
  CHECK(G(8, 24) == 1 && resp[0] == 0x1100 && fake.blobs == blobs - 1);
  CHECK(G(8, 24) == 1 && resp[0] == 0x1203);
  cmd[6] = 1;
  CHECK(G(8, 24) == 1 && resp[0] == 0x1100);                                                              // the 2D resource

  // A generated stream: 4000 commands of every type and of none, with lengths, ids and flags drawn at random. The
  // device answers each one in order with a response or an error, never touches memory it should not (the sanitizers
  // watch), and its contexts stay the renderer's.
  rnd_seed = getenv("XNUHOST_TEST_SEED") ? (uint32_t)strtoul(getenv("XNUHOST_TEST_SEED"), NULL, 0) : 0x1234567;
#define RND() rnd()
  static const uint32_t types[] = { 0x100, 0x101, 0x102, 0x103, 0x104, 0x105, 0x106, 0x107, 0x108, 0x109, 0x10a, 0x10c, 0x10d, 0x200, 0x201, 0x202, 0x203, 0x207, 0x208, 0x209, 0x300, 0x999 };
  unsigned answered = 0, errors = 0, held = 0;
  for (unsigned i = 0; i < 4000; i++) {
    for (unsigned w = 0; w < 40; w++) { uint32_t r = RND(); cmd[w] = r % 7 ? RND() % 24 : r << 8; }
    for (unsigned w = 0; w < 64; w++) { uint32_t r = RND(), q = RND(); extra[w] = r % 3 == 0 ? q : w % 4 == 0 ? (uint32_t)(GUEST_PA + (q % 512) * 0x1000) : w % 4 == 2 ? (q % 4) * 0x1000 : 0; }
    cmd[0] = types[RND() % (sizeof types / sizeof *types)];
    cmd[1] = RND() % 4; cmd[4] = RND() % 10; cmd[5] = RND() % 3;
    if (cmd[0] == 0x200 && RND() % 2) { cmd[6] = 4; cmd[7] = 6; memcpy(&cmd[8], "test", 4); }
    if (cmd[0] == 0x10c) { cmd[6] = 30 + RND() % 20; cmd[7] = 1 + RND() % 3; cmd[9] = cmd[7] == 2 ? 0 : 1 + RND() % 3; cmd[11] = 0; cmd[12] = (1 + RND() % 3) * 0x1000; cmd[13] = 0; }
    if (cmd[0] == 0x102 || cmd[0] == 0x208 || cmd[0] == 0x202) cmd[6] = 30 + RND() % 20;
    if (cmd[0] == 0x207) cmd[6] = RND() % 80;
    unsigned words = 6 + RND() % 30, more = RND() % 3 ? 0 : (RND() % 64) * 4, room = RND() % 9 ? 24 + RND() % 200 : RND() % 24;
    memset(resp, 0xee, 24);
    unsigned n = more ? GX(words, more, room) : G(words, room);
    bool fenced = (cmd[1] & 3) == 3 && cmd[5] != 0;
    if (!n && fenced) {                                                                                   // held on a context's ring: retire it
      held++;
      b.retire(dev, cmd[4], cmd[5], cmd[2] | (uint64_t)cmd[3] << 32);
      n = (uint16_t)(used[1] - d.used_seen[0]);
      d.used_seen[0] = used[1];
    }
    if (n != 1) fprintf(stderr, "i %u n %u type %x flags %x ctx %u ring %u words %u more %u room %u\n", i, n, cmd[0], cmd[1], cmd[4], cmd[5], words, more, room);
    CHECK(n == 1);
    if (room < 24) continue;                                                                              // no room for a response: returned unused
    answered++;
    CHECK((resp[0] >= 0x1100 && resp[0] <= 0x1106) || (resp[0] >= 0x1200 && resp[0] <= 0x1205));
    if (resp[0] >= 0x1200) errors++;
    if (cmd[1] & 1) CHECK((resp[1] & 1) && resp[2] == cmd[2]);
    unsigned live = 0;
    for (unsigned c = 0; c < 8; c++) live += fake.live[c] != 0;
    CHECK(live == fake.contexts && live <= 8);
  }
  CHECK(answered > 3000 && errors > 500 && errors < answered && held > 5);
  // a reset forgets the contexts and the blobs, and the device starts again
  CLEAR(); cmd[0] = 0x200; cmd[4] = 3; cmd[6] = 4; cmd[7] = 6; memcpy(&cmd[8], "test", 4);
  G(24, 24);
  cmd[0] = 0x207; cmd[1] = 3; cmd[2] = 50; cmd[5] = 1; cmd[6] = 4;
  G(9, 24);                                                                                               // may be held across the reset
  CLEAR(); cmd[0] = 0x10c; cmd[4] = 3; cmd[6] = 900001; cmd[7] = 2; cmd[10] = 0x7001; cmd[12] = 4096;       // a blob, so the reset has one to unref
  CHECK(G(14, 24) == 1 && resp[0] == 0x1100);
  unsigned mark = fake_nev;
  W(&d, 0x70, 0);
  xh_virtio_gpu_idle(dev);
  CHECK(fake.contexts == 0 && fake.blobs == 0);
  // on a reset every context is destroyed before the first blob is unref'd (upstream c10334e6): draw contexts drain first
  {
    unsigned last_c = 0, first_u = 0, nc = 0, nu = 0;
    for (unsigned i = mark; i < fake_nev; i++) {
      if (fake_ev[i].kind == 'c') { last_c = i; nc++; }
      if (fake_ev[i].kind == 'u' && !nu++) first_u = i;
    }
    CHECK(nc > 0 && nu > 0 && last_c < first_u);
  }
  b.retire(dev, 3, 1, 50);                                                                                // late: its chain was the old queue's
  CHECK(driver_init(&d, 0x59, 2, GUEST_PA + 0x10000));
  CLEAR(); cmd[0] = 0x200; cmd[4] = 5; cmd[6] = 4; cmd[7] = 6; memcpy(&cmd[8], "test", 4);
  CHECK(G(24, 24) == 1 && resp[0] == 0x1100 && fake.contexts == 1);
  // the blob table grows: 30,000 guest blobs (a session reached 24,574 in the old 32,768 slots, and every create then
  // answered OUT_OF_MEMORY), each found, half released while the rest stay found, then all released
  {
    const uint32_t first = 100000, many = 30000;
    uint64_t seg[2] = { GUEST_PA + 0x50000, 0x1000 };
    unsigned made = 0, found = 0, gone = 0, kept = 0, freed = 0;
    CLEAR();
    memcpy(extra, seg, sizeof seg);
    for (uint32_t id = first; id < first + many; id++) {
      memset(cmd, 0, 14 * 4);
      cmd[0] = 0x10c; cmd[6] = id; cmd[7] = XH_GPU_BLOB_GUEST; cmd[8] = XH_GPU_BLOB_FLAG_GUEST_HANDLE; cmd[9] = 1; cmd[10] = id; cmd[12] = 0x1000;
      made += GX(14, 16, 24) == 1 && resp[0] == 0x1100;
    }
    CHECK(made == many && fake.blobs == many);
    for (uint32_t id = first; id < first + many; id++) {
      memset(cmd, 0, 10 * 4);
      cmd[0] = 0x209; cmd[6] = id;
      found += G(10, 24) == 1 && resp[0] == 0x1100;
    }
    CHECK(found == many);
    cmd[6] = first + many;
    CHECK(G(10, 24) == 1 && resp[0] == 0x1203);                                                           // never made
    for (uint32_t id = first; id < first + many; id += 2) {                                                // unref'd: its neighbours stay found
      memset(cmd, 0, 8 * 4);
      cmd[0] = 0x102; cmd[6] = id;
      freed += G(8, 24) == 1 && resp[0] == 0x1100;
    }
    for (uint32_t id = first; id < first + many; id++) {
      memset(cmd, 0, 10 * 4);
      cmd[0] = 0x209; cmd[6] = id;
      if (G(10, 24) != 1) continue;
      if ((id - first) % 2) kept += resp[0] == 0x1100; else gone += resp[0] == 0x1203;
    }
    CHECK(freed == many / 2 && kept == many / 2 && gone == many / 2 && fake.blobs == many / 2);
    for (uint32_t id = first + 1; id < first + many; id += 2) {
      memset(cmd, 0, 8 * 4);
      cmd[0] = 0x102; cmd[6] = id;
      freed += G(8, 24) == 1 && resp[0] == 0x1100;
    }
    CHECK(freed == many && fake.blobs == 0);
  }
  // a udmabuf over guest segments: refused without touching the device node when a segment is not the RAM's
  xh_gpu_entry outside = { .addr = 0x1000, .length = 0x1000 }, odd = { .addr = GUEST_PA + 0x800, .length = 0x1000 };
  errno = 0;
  CHECK(xh_gpu3d_udmabuf(-1, GUEST_PA, sizeof guest, &outside, 1) == -1 && errno == EINVAL);
  CHECK(xh_gpu3d_udmabuf(-1, GUEST_PA, sizeof guest, &odd, 1) == -1 && errno == EINVAL);
  CHECK(xh_gpu3d_udmabuf(-1, GUEST_PA, sizeof guest, &odd, 0) == -1);
  // and a real one where this host has /dev/udmabuf: three segments of a sealed memfd, two of them adjacent, read back
  // through the dma-buf in the blob's order; a memfd without the shrink seal is refused (mem.c seals the RAM for this)
  int node = open("/dev/udmabuf", O_RDWR | O_CLOEXEC);
  if (node >= 0) {
    close(node);
    int ram_fd = (int)syscall(SYS_memfd_create, "test-ram", 2u), bare = (int)syscall(SYS_memfd_create, "test-bare", 0u);
    CHECK(ram_fd >= 0 && bare >= 0 && ftruncate(ram_fd, 1 << 20) == 0 && ftruncate(bare, 1 << 20) == 0 && fcntl(ram_fd, 1033, 2) == 0);
    uint8_t *ram = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_SHARED, ram_fd, 0);
    CHECK(ram != MAP_FAILED);
    for (unsigned i = 0; i < 256; i++) ram[i * 0x1000] = (uint8_t)i;
    xh_gpu_entry three[3] = { { GUEST_PA + 0x9000, 0x1000, 0 }, { GUEST_PA + 0x20000, 0x1000, 0 }, { GUEST_PA + 0x21000, 0x2000, 0 } };
    CHECK(udmabuf_nodes_open() == 0);
    int buf = xh_gpu3d_udmabuf(ram_fd, GUEST_PA, 1 << 20, three, 3);
    CHECK(buf >= 0);
    CHECK(udmabuf_nodes_open() == 1);                                                                    // opened by the first blob and kept
    uint8_t *view = buf >= 0 ? mmap(NULL, 0x4000, PROT_READ | PROT_WRITE, MAP_SHARED, buf, 0) : MAP_FAILED;
    CHECK(view != MAP_FAILED && lseek(buf, 0, SEEK_END) == 0x4000);
    if (view != MAP_FAILED) {
      CHECK(view[0] == 9 && view[0x1000] == 0x20 && view[0x2000] == 0x21 && view[0x3000] == 0x22);
      view[0x1001] = 0x5a;                                                                               // the same pages, not a copy
      CHECK(ram[0x20001] == 0x5a);
      munmap(view, 0x4000);
    }
    if (buf >= 0) close(buf);
    errno = 0;
    CHECK(xh_gpu3d_udmabuf(bare, GUEST_PA, 1 << 20, three, 3) == -1 && errno == EINVAL);
    CHECK(udmabuf_nodes_open() == 1);                                                                    // the second blob opened nothing
    // A blob past udmabuf's limits is several udmabufs in a row. With the limits set to 8 pages and 3 runs:
    xh_gpu3d_udmabuf_set_limits(0x8000, 3);
    xh_gpu_chunk *chunks = NULL;
    // 20 pages in one run: 8 + 8 + 4, by size
    xh_gpu_entry run = { GUEST_PA + 100 * 0x1000, 20 * 0x1000, 0 };
    static const uint8_t run_pages[] = { 8, 8, 4 }, run_first[] = { 100, 108, 116 };
    int count = xh_gpu3d_udmabufs(ram_fd, GUEST_PA, 1 << 20, &run, 1, &chunks);
    CHECK(chunks_are(count, chunks, 3, run_pages, run_first, 1));
    // 7 pages, every second one: 3 + 3 + 1, by runs
    xh_gpu_entry apart[7];
    for (unsigned i = 0; i < 7; i++) apart[i] = (xh_gpu_entry){ GUEST_PA + (10 + 2 * i) * 0x1000, 0x1000, 0 };
    static const uint8_t apart_pages[] = { 3, 3, 1 }, apart_first[] = { 10, 16, 22 };
    count = xh_gpu3d_udmabufs(ram_fd, GUEST_PA, 1 << 20, apart, 7, &chunks);
    CHECK(chunks_are(count, chunks, 3, apart_pages, apart_first, 2));
    // two adjacent segments joined (4 pages, one run), then 6 pages: the second run is cut where the first udmabuf is full
    xh_gpu_entry mixed[3] = { { GUEST_PA + 30 * 0x1000, 0x2000, 0 }, { GUEST_PA + 32 * 0x1000, 0x2000, 0 }, { GUEST_PA + 40 * 0x1000, 0x6000, 0 } };
    count = xh_gpu3d_udmabufs(ram_fd, GUEST_PA, 1 << 20, mixed, 3, &chunks);
    CHECK(count == 2 && chunks[0].size == 0x8000 && chunks[1].size == 0x2000 && lseek(chunks[0].fd, 0, SEEK_END) == 0x8000 && lseek(chunks[1].fd, 0, SEEK_END) == 0x2000);
    if (count == 2) {
      uint8_t *a = mmap(NULL, 0x8000, PROT_READ, MAP_SHARED, chunks[0].fd, 0), *b2 = mmap(NULL, 0x2000, PROT_READ, MAP_SHARED, chunks[1].fd, 0);
      CHECK(a != MAP_FAILED && b2 != MAP_FAILED && a[0] == 30 && a[0x3000] == 33 && a[0x4000] == 40 && a[0x7000] == 43 && b2[0] == 44 && b2[0x1000] == 45);
      munmap(a, 0x8000); munmap(b2, 0x2000);
    }
    if (count > 0) xh_gpu3d_chunks_free(chunks, (unsigned)count);
    // exactly the limit is one udmabuf; one page more is not one
    xh_gpu_entry full = { GUEST_PA + 50 * 0x1000, 0x8000, 0 }, over = { GUEST_PA + 50 * 0x1000, 0x9000, 0 };
    buf = xh_gpu3d_udmabuf(ram_fd, GUEST_PA, 1 << 20, &full, 1);
    CHECK(buf >= 0 && lseek(buf, 0, SEEK_END) == 0x8000);
    if (buf >= 0) close(buf);
    errno = 0;
    CHECK(xh_gpu3d_udmabuf(ram_fd, GUEST_PA, 1 << 20, &over, 1) == -1 && errno == E2BIG);
    // a bad segment anywhere in the list: nothing is made
    xh_gpu_entry bad[2] = { { GUEST_PA + 0x1000, 0x1000, 0 }, { GUEST_PA + (1 << 20), 0x1000, 0 } };
    errno = 0;
    CHECK(xh_gpu3d_udmabufs(ram_fd, GUEST_PA, 1 << 20, bad, 2, &chunks) == -1 && errno == EINVAL && !chunks);
    // The limits in use without a setting: the kernel's, never above 64 MiB and 1024 runs (the phone's). 72 MiB in one
    // run is 64 + 8 on any host; 1100 separate pages are 1024 + 76.
    uint64_t bytes = 0;
    unsigned runs = 0;
    xh_gpu3d_udmabuf_set_limits(0, 0);
    xh_gpu3d_udmabuf_limits(&bytes, &runs);
    CHECK(bytes && bytes <= (64u << 20) && runs && runs <= 1024);
    int big_fd = (int)syscall(SYS_memfd_create, "test-big", 2u);
    CHECK(big_fd >= 0 && ftruncate(big_fd, 96 << 20) == 0 && fcntl(big_fd, 1033, 2) == 0);
    if (bytes == (64u << 20) && runs == 1024) {
      xh_gpu_entry big = { GUEST_PA + (8 << 20), 72 << 20, 0 };
      count = xh_gpu3d_udmabufs(big_fd, GUEST_PA, 96 << 20, &big, 1, &chunks);
      CHECK(count == 2 && chunks[0].size == (64u << 20) && chunks[1].size == (8u << 20) && lseek(chunks[0].fd, 0, SEEK_END) == (64 << 20) && lseek(chunks[1].fd, 0, SEEK_END) == (8 << 20));
      if (count == 2) {                                                                                  // the second begins where the first ends
        uint8_t *a = mmap(NULL, 64 << 20, PROT_READ | PROT_WRITE, MAP_SHARED, chunks[0].fd, 0), *b2 = mmap(NULL, 8 << 20, PROT_READ | PROT_WRITE, MAP_SHARED, chunks[1].fd, 0);
        uint8_t *all = mmap(NULL, 96 << 20, PROT_READ | PROT_WRITE, MAP_SHARED, big_fd, 0);
        CHECK(a != MAP_FAILED && b2 != MAP_FAILED && all != MAP_FAILED);
        a[(64 << 20) - 1] = 0x11; b2[0] = 0x22; b2[(8 << 20) - 1] = 0x33;
        CHECK(all[(72 << 20) - 1] == 0x11 && all[72 << 20] == 0x22 && all[(80 << 20) - 1] == 0x33);
        munmap(a, 64 << 20); munmap(b2, 8 << 20); munmap(all, 96 << 20);
      }
      if (count > 0) xh_gpu3d_chunks_free(chunks, (unsigned)count);
      static xh_gpu_entry many[1100];
      for (unsigned i = 0; i < 1100; i++) many[i] = (xh_gpu_entry){ GUEST_PA + (uint64_t)i * 0x2000, 0x1000, 0 };
      count = xh_gpu3d_udmabufs(big_fd, GUEST_PA, 96 << 20, many, 1100, &chunks);
      CHECK(count == 2 && chunks[0].size == 1024 * 0x1000 && chunks[1].size == 76 * 0x1000);
      if (count > 0) xh_gpu3d_chunks_free(chunks, (unsigned)count);
      printf("virtio-gpu 3D: blobs past udmabuf's limits (64 MiB, 1024 runs) split and checked on this host\n");
    } else printf("virtio-gpu 3D: this host's udmabuf limits are %llu MiB and %u runs: the 64 MiB split is not checked\n", (unsigned long long)(bytes >> 20), runs);
    close(big_fd);
    munmap(ram, 1 << 20); close(ram_fd); close(bare);
    printf("virtio-gpu 3D: udmabuf checked on this host\n");
  } else printf("virtio-gpu 3D: no /dev/udmabuf here (%s): the real import is not checked\n", strerror(errno));
  const char *why = NULL;
  CHECK(!xh_gpu3d_kgsl_open(-1, GUEST_PA, sizeof guest, guest, GUEST_PA, 8 << 20, NULL, &why) && why && *why);   // no drm2kgsl in the host build
  // The two lanes: a blob an app's context is still making does not hold back the render server's submission behind it.
  {
    CLEAR(); cmd[0] = 0x200; cmd[4] = 40; cmd[6] = 4; cmd[7] = 6; memcpy(&cmd[8], "test", 4);
    CHECK(G(24, 24) == 1 && resp[0] == 0x1100);
    CLEAR(); cmd[0] = 0x200; cmd[4] = 41; cmd[6] = 14; cmd[7] = 6; memcpy(&cmd[8], "xnu:backboardd", 14);
    CHECK(G(24, 24) == 1 && resp[0] == 0x1100);
    uint32_t *ca = xh_ram(GUEST_PA + 0x33000, 4096), *ra = xh_ram(GUEST_PA + 0x34000, 4096), *cb = xh_ram(GUEST_PA + 0x35000, 4096), *rb = xh_ram(GUEST_PA + 0x36000, 4096);
    uint32_t *cc = xh_ram(GUEST_PA + 0x37000, 4096), *rc = xh_ram(GUEST_PA + 0x38000, 4096);
    memset(ca, 0, 4096); memset(cb, 0, 4096); memset(cc, 0, 4096); memset(ra, 0xee, 64); memset(rb, 0xee, 64); memset(rc, 0xee, 64);
    ca[0] = 0x10c; ca[4] = 40; ca[6] = 600; ca[7] = 2; ca[10] = 0x5105; ca[12] = 16384;              // the app's blobs, held
    memcpy(cc, ca, 14 * 4); cc[6] = 601; cc[10] = 0x5106;
    cb[0] = 0x207; cb[4] = 41; cb[6] = 8; memcpy(&cb[8], "frame!!!", 8);                            // the render server's SUBMIT_3D
    uint16_t *used0 = xh_ram(d.queue_pa[0] + 0x2000, 0x1000), seen = d.used_seen[0];
    fake_blob_held = 3;
    driver_send(&d, 0, (const uint64_t[][3]){ { GUEST_PA + 0x33000, 14 * 4, 0 }, { GUEST_PA + 0x34000, 24, 1 } }, 2, true);
    driver_send(&d, 0, (const uint64_t[][3]){ { GUEST_PA + 0x37000, 14 * 4, 0 }, { GUEST_PA + 0x38000, 24, 1 } }, 2, true);
    driver_send_at(&d, 0, 2, (const uint64_t[][3]){ { GUEST_PA + 0x35000, 10 * 4, 0 }, { GUEST_PA + 0x36000, 24, 1 } }, 2, true);   // three chains at once: 0, 4, 2
    // The submit is answered while both blobs wait; or, when the slow lane took the first blob's turn before the submit
    // came, right after that one blob and before the second (the fast lane's turn at the lock), however the threads run.
    bool released = false;
    for (int i = 0; i < 20000 && rb[0] != 0x1100; i++) {
      if (!released && fake_blob_in == 0x5105 && xh_virtio_gpu_fast_waiting(dev)) { fake_blob_held = 2; released = true; }
      usleep(1000);
    }
    CHECK(rb[0] == 0x1100 && rc[0] == 0xeeeeeeee && (released || ra[0] == 0xeeeeeeee));
    fake_blob_held = 0;
    xh_virtio_gpu_idle(dev);
    CHECK(ra[0] == 0x1100 && rc[0] == 0x1100 && (uint16_t)(used0[1] - seen) == 3);
    d.used_seen[0] = used0[1];
    CLEAR(); cmd[0] = 0x201; cmd[4] = 40;
    CHECK(G(6, 24) == 1 && resp[0] == 0x1100);
    cmd[4] = 41;
    CHECK(G(6, 24) == 1 && resp[0] == 0x1100);
  }
  // A ctx-0 unref and the slow lane (upstream c10334e6). The chains of one ring are posted together, so the slow lane (it
  // starts nothing while the fast lane has commands to serve) has run none of them when the unref's lane is decided.
  {
    CLEAR(); cmd[0] = 0x200; cmd[4] = 40; cmd[6] = 4; cmd[7] = 6; memcpy(&cmd[8], "test", 4);
    CHECK(G(24, 24) == 1 && resp[0] == 0x1100);
    CLEAR(); cmd[0] = 0x200; cmd[4] = 41; cmd[6] = 14; cmd[7] = 6; memcpy(&cmd[8], "xnu:backboardd", 14);
    CHECK(G(24, 24) == 1 && resp[0] == 0x1100);
    // blob 700 made by the slow context, blob 710 by the render server's
    CLEAR(); cmd[0] = 0x10c; cmd[4] = 40; cmd[6] = 700; cmd[7] = 2; cmd[10] = 0x5200; cmd[12] = 4096;
    CHECK(G(14, 24) == 1 && resp[0] == 0x1100);
    CLEAR(); cmd[0] = 0x10c; cmd[4] = 41; cmd[6] = 710; cmd[7] = 2; cmd[10] = 0x5300; cmd[12] = 4096;
    CHECK(G(14, 24) == 1 && resp[0] == 0x1100);
    uint32_t *c3[4], *r3[4];
    for (unsigned i = 0; i < 4; i++) { c3[i] = xh_ram(GUEST_PA + 0x33000 + i * 0x2000, 4096); r3[i] = xh_ram(GUEST_PA + 0x34000 + i * 0x2000, 4096); }
#define LANE_CLEAR() do { for (unsigned i = 0; i < 4; i++) { memset(c3[i], 0, 4096); memset(r3[i], 0xee, 64); } } while (0)
#define LANE_POST(i, words, first, kick) driver_send_at(&d, 0, first, (const uint64_t[][3]){ { GUEST_PA + 0x33000 + (i) * 0x2000, (words) * 4, 0 }, { GUEST_PA + 0x34000 + (i) * 0x2000, 24, 1 } }, 2, kick)
    uint16_t *used0 = xh_ram(d.queue_pa[0] + 0x2000, 0x1000);
    // (1) a slow submit, then the unref of the slow context's blob: the submit comes first, though the slow lane is held
    LANE_CLEAR();
    c3[0][0] = 0x10c; c3[0][4] = 40; c3[0][6] = 701; c3[0][7] = 2; c3[0][10] = 0x5105; c3[0][12] = 4096;   // held
    c3[1][0] = 0x207; c3[1][4] = 40; c3[1][6] = 8; memcpy(&c3[1][8], "slowdraw", 8);
    c3[2][0] = 0x102; c3[2][6] = 700;                                                                       // RESOURCE_UNREF, ctx 0
    uint16_t seen = d.used_seen[0];
    fake_blob_held = 1; fake_nev = 0;
    LANE_POST(0, 14, 0, false); LANE_POST(1, 10, 2, false); LANE_POST(2, 8, 4, true);
    for (int i = 0; i < 5000 && fake_blob_in != 0x5105; i++) usleep(1000);
    usleep(50000);                                                                                          // the unref, were it on the fast lane, has run by now
    fake_blob_held = 0;
    xh_virtio_gpu_idle(dev);
    CHECK((uint16_t)(used0[1] - seen) == 3 && r3[0][0] == 0x1100 && r3[1][0] == 0x1100 && r3[2][0] == 0x1100);
    d.used_seen[0] = used0[1];
    unsigned at_s = 99, at_u = 99;
    for (unsigned i = 0; i < fake_nev; i++) {
      if (fake_ev[i].kind == 's' && fake_ev[i].id == 40 && at_s == 99) at_s = i;
      if (fake_ev[i].kind == 'u' && fake_ev[i].id == 700) at_u = i;
    }
    CHECK(at_s != 99 && at_u != 99 && at_s < at_u);
    // (2) the unref of a blob only the render server made does not wait for the slow lane, which is held in its create
    LANE_CLEAR();
    c3[0][0] = 0x10c; c3[0][4] = 40; c3[0][6] = 720; c3[0][7] = 2; c3[0][10] = 0x5105; c3[0][12] = 4096;   // held
    c3[1][0] = 0x102; c3[1][6] = 710;
    seen = d.used_seen[0];
    fake_blob_held = 1;
    LANE_POST(0, 14, 0, false); LANE_POST(1, 8, 2, true);
    for (int i = 0; i < 5000 && r3[1][0] != 0x1100; i++) usleep(1000);
    CHECK(r3[1][0] == 0x1100 && r3[0][0] == 0xeeeeeeee);                                                    // answered, the create still held
    fake_blob_held = 0;
    xh_virtio_gpu_idle(dev);
    CHECK((uint16_t)(used0[1] - seen) == 2 && r3[0][0] == 0x1100);
    d.used_seen[0] = used0[1];
    // (3) the unref of a blob whose slow create is still in the queue: the blob does not outlive it, and the render server's
    // submit behind it is answered at once (on the fast lane the unref would be answered INVALID_RESOURCE_ID and run again
    // once the slow lane caught up: that holds the fast lane back, with the create held, and the submit behind it too)
    unsigned blobs_before = fake.blobs;
    LANE_CLEAR();
    c3[0][0] = 0x10c; c3[0][4] = 40; c3[0][6] = 730; c3[0][7] = 2; c3[0][10] = 0x5105; c3[0][12] = 4096;   // held
    c3[1][0] = 0x102; c3[1][6] = 730;
    c3[2][0] = 0x207; c3[2][4] = 41; c3[2][6] = 8; memcpy(&c3[2][8], "frame!!!", 8);
    seen = d.used_seen[0];
    fake_blob_held = 1;
    LANE_POST(0, 14, 0, false); LANE_POST(1, 8, 2, false); LANE_POST(2, 10, 4, true);
    for (int i = 0; i < 5000 && r3[2][0] != 0x1100; i++) usleep(1000);
    CHECK(r3[2][0] == 0x1100 && r3[0][0] == 0xeeeeeeee);                                                    // the submit answered, the create still held
    for (int i = 0; i < 5000 && fake_blob_in != 0x5105; i++) usleep(1000);
    fake_blob_held = 0;
    xh_virtio_gpu_idle(dev);
    CHECK((uint16_t)(used0[1] - seen) == 3 && r3[0][0] == 0x1100 && r3[1][0] == 0x1100 && fake.blobs == blobs_before);
    d.used_seen[0] = used0[1];
#undef LANE_POST
#undef LANE_CLEAR
    CLEAR(); cmd[0] = 0x201; cmd[4] = 40;
    CHECK(G(6, 24) == 1 && resp[0] == 0x1100);
    cmd[4] = 41;
    CHECK(G(6, 24) == 1 && resp[0] == 0x1100);
  }
#undef G
#undef GX
#undef CLEAR
#undef RND
}

static void test_virtio_input(void)
{
  driver d = { .dev = xh_virtio_input_create(0, 43) };
  CHECK(d.dev && R(&d, 8) == 18);
  xh_virtio_input_set_abs(d.dev, 0x35, 0, 1439, 10);
  xh_virtio_input_set_abs(d.dev, 0x36, 0, 3119, 10);
  xh_virtio_mmio_write(d.dev, 0x100, 1, 0x12);                                 // select ABS_INFO
  xh_virtio_mmio_write(d.dev, 0x101, 1, 0x36);
  CHECK(xh_virtio_mmio_read(d.dev, 0x102, 1) == 20 && xh_virtio_mmio_read(d.dev, 0x108 + 4, 4) == 3119);
  xh_virtio_mmio_write(d.dev, 0x100, 1, 0x11);                                 // EV_BITS of EV_ABS
  xh_virtio_mmio_write(d.dev, 0x101, 1, 3);
  CHECK(xh_virtio_mmio_read(d.dev, 0x102, 1) == 7 && (xh_virtio_mmio_read(d.dev, 0x108 + 6, 1) & 0x60) == 0x60);
  xh_virtio_mmio_write(d.dev, 0x101, 1, 1);                                    // EV_KEY: volume down is key 114
  CHECK(xh_virtio_mmio_read(d.dev, 0x108 + 14, 1) & (1 << 2));
  xh_virtio_mmio_write(d.dev, 0x100, 1, 1);
  CHECK(xh_virtio_mmio_read(d.dev, 0x108, 4) == 0x69656e4f);                   // "Onei"
  CHECK(driver_init(&d, 0, 2, GUEST_PA + 0x10000));
  // events before the guest posts buffers are kept, and handed over at the report boundary
  xh_virtio_input_event(d.dev, 3, 0x35, 700);
  xh_virtio_input_event(d.dev, 3, 0x36, 1500);
  xh_virtio_input_event(d.dev, 0, 0, 0);
  uint16_t *used = xh_ram(d.queue_pa[0] + 0x2000, 16);
  CHECK(used[1] == 0);
  for (unsigned i = 0; i < 4; i++)
    driver_send(&d, 0, (const uint64_t[][3]){ { GUEST_PA + 0x50000 + i * 8, 8, 1 } }, 1, i == 3);
  CHECK(used[1] == 3);
  struct { uint16_t type, code; int32_t value; } *ev = xh_ram(GUEST_PA + 0x50000, 32);
  CHECK(ev[0].type == 3 && ev[0].code == 0x35 && ev[0].value == 700 && ev[1].value == 1500 && ev[2].type == 0);
  xh_virtio_input_event(d.dev, 1, 116, 1);                                     // the power key, no report yet
  CHECK(used[1] == 3);
  xh_virtio_input_event(d.dev, 0, 0, 0);
  CHECK(used[1] == 4 && ev[3].type == 1 && ev[3].code == 116);                 // only one buffer was left: the report waits
  driver_send(&d, 0, (const uint64_t[][3]){ { GUEST_PA + 0x50000, 8, 1 } }, 1, true);
  CHECK(used[1] == 5 && ev[0].type == 0);
}

// input.c's filter of one device: what reaches the guest, the scan time, SYN_DROPPED.
typedef struct { uint16_t type, code; int32_t value; } test_ev;
// The events the device wrote since the last call, in order; each buffer is posted again (8 in the queue).
static unsigned input_take(driver *d, test_ev *out, unsigned max)
{
  uint16_t *used = xh_ram(d->queue_pa[0] + 0x2000, 0x1000);
  struct vdesc *desc = xh_ram(d->queue_pa[0], 0x1000);
  unsigned n = 0;
  for (bool more = true; more;) {
    more = false;
    while (d->used_seen[0] != used[1] && n < max) {
      uint32_t id = ((uint32_t *)(used + 2))[2 * (d->used_seen[0] % 8)];
      uint64_t addr = desc[id].addr;
      memcpy(&out[n++], xh_ram(addr, 8), 8);
      d->used_seen[0]++;
      driver_send(d, 0, (const uint64_t[][3]){ { addr, 8, 1 } }, 1, false);
      more = true;
    }
    W(d, 0x50, 0);                                                              // the kick hands over what waited
  }
  return n;
}

static bool wake_dark;
static unsigned wake_asked;
static bool wake_hook(void) { wake_asked++; return wake_dark; }
// What the guest got since the last take: how many key events of @code.
static unsigned count_code(driver *d, test_ev *got, uint16_t code)
{
  unsigned n = input_take(d, got, 32), c = 0;
  for (unsigned i = 0; i < n; i++) c += got[i].type == 1 && got[i].code == code;
  return c;
}
static xh_input_state fake_state;
static int fake_read_state(xh_input_source *s, xh_input_state *state) { (void)s; *state = fake_state; return 0; }

static void test_input_filter(void)
{
  driver d = { .dev = xh_virtio_input_create(0, 45) };
  CHECK(d.dev && driver_init(&d, 0, 2, GUEST_PA + 0x10000));
  for (unsigned i = 0; i < 8; i++) driver_send(&d, 0, (const uint64_t[][3]){ { GUEST_PA + 0x50000 + i * 8, 8, 1 } }, 1, false);
  W(&d, 0x50, 0);
  test_ev got[32];
  const uint64_t hz = 19200000, counter = 1000000000;
  const int64_t now = 100000000000;
  xh_input_source s;
  xh_input_source_init(&s, d.dev, "touch", true);
  s.read_state = fake_read_state;
  // A touch-down, read 2 ms after its scan: the frame and then its scan time, 38400 ticks before the counter now.
  const xh_input_ev down[] = { { now - 2000000, 3, 0x2f, 0 }, { now - 2000000, 3, 0x39, 5 }, { now - 2000000, 3, 0x35, 700 },
                               { now - 2000000, 3, 0x36, 1500 }, { now - 2000000, 1, 0x14a, 1 }, { now - 2000000, 4, 5, 77 }, { now - 2000000, 0, 0, 0 } };
  xh_input_feed(&s, down, 7, now, counter, hz);
  unsigned n = input_take(&d, got, 32);
  CHECK(n == 7 && got[0].code == 0x2f && got[1].code == 0x39 && got[1].value == 5 && got[2].value == 700 && got[3].value == 1500 &&
        got[4].type == 1 && got[4].code == 0x14a && got[4].value == 1);                  // the device's own MSC is not passed on
  CHECK(got[5].type == 4 && got[5].code == 5 && (uint32_t)got[5].value == (uint32_t)(counter - 38400) && got[6].type == 0 && got[6].code == 0);
  CHECK(s.timing.frames == 1 && s.timing.began == 1 && s.sent_id[0] == 5 && s.timing.read_min_ns == 2000000);
  // A move 8 ms later: only what changed.
  const xh_input_ev move[] = { { now + 6000000, 3, 0x35, 710 }, { now + 6000000, 0, 0, 0 } };
  xh_input_feed(&s, move, 2, now + 6500000, counter, hz);
  n = input_take(&d, got, 32);
  CHECK(n == 3 && got[0].value == 710 && got[1].type == 4 && got[2].type == 0 && s.timing.frames == 2 && s.timing.gap_min_ns == 8000000);
  // Dropped events: the rest of that frame is ignored, the state is read again. Slot 0's finger lifted in the drop, slot 1
  // holds a new one: a frame of the lift (the gesture ends there), then a frame with the new contact.
  memset(&fake_state, 0, sizeof fake_state);
  for (unsigned i = 0; i < XH_INPUT_SLOTS; i++) fake_state.id[i] = -1;
  fake_state.id[1] = 9; fake_state.x[1] = 100; fake_state.y[1] = 200; fake_state.slot = 1;
  const xh_input_ev drop[] = { { now, 0, 3, 0 }, { now, 3, 0x35, 720 }, { now, 3, 0x39, -1 }, { now, 0, 0, 0 } };
  xh_input_feed(&s, drop, 4, now + 20000000, counter, hz);
  n = input_take(&d, got, 32);
  CHECK(n == 5 + 8 && got[0].code == 0x2f && got[0].value == 0 && got[1].code == 0x39 && got[1].value == -1 && got[2].code == 0x14a &&
        got[2].value == 0 && got[3].type == 4 && got[4].type == 0);
  CHECK(got[5].code == 0x2f && got[5].value == 1 && got[6].code == 0x39 && got[6].value == 9 && got[7].value == 100 && got[8].value == 200 &&
        got[9].code == 0x2f && got[9].value == 1 && got[10].code == 0x14a && got[10].value == 1 && got[11].type == 4 && got[12].type == 0);
  CHECK(s.drops == 1 && !s.dropping && s.sent_id[0] == -1 && s.sent_id[1] == 9 && s.timing.frames == 1 && s.timing.began == 1);
  // The lift: the gesture is logged and the counts start again; a frame with nothing down is no gesture.
  const xh_input_ev lift[] = { { now + 30000000, 3, 0x39, -1 }, { now + 30000000, 1, 0x14a, 0 }, { now + 30000000, 0, 0, 0 },
                               { now + 40000000, 1, 0x14a, 0 }, { now + 40000000, 0, 0, 0 } };
  xh_input_feed(&s, lift, 5, now + 41000000, counter, hz);
  n = input_take(&d, got, 32);
  CHECK(n == 4 + 3 && got[0].code == 0x39 && got[0].value == -1 && s.timing.frames == 0 && s.sent_id[1] == -1);
  // A touch-down on a still screen (no guest frame for 120 ms) is timed to the next frame shown.
  xh_input_frame_shown();
  usleep(120000);
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  const int64_t real = (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
  const xh_input_ev tap[] = { { real, 3, 0x39, 11 }, { real, 3, 0x35, 5 }, { real, 0, 0, 0 } };
  xh_input_feed(&s, tap, 3, real, counter, hz);
  CHECK(s.timing.still && s.timing.frames == 1);
  xh_input_frame_shown();
  const xh_input_ev up[] = { { real + 1, 3, 0x39, -1 }, { real + 1, 0, 0, 0 } };
  xh_input_feed(&s, up, 2, real + 2, counter, hz);
  CHECK(!s.timing.frames);
  input_take(&d, got, 32);
  // The touch IC's double tap (KEY_WAKEUP 143): nothing while the source does not take it, nothing while the panel is lit,
  // one side-key press and release while it is dark, none again within 0.8 s, one again after that. A repeat (2) and the
  // release (0) never count.
  {
    const int64_t t0 = now + 5000000000;
    const xh_input_ev dtap[] = { { t0, 1, 143, 1 }, { t0, 0, 0, 0 }, { t0, 1, 143, 2 }, { t0, 1, 143, 0 }, { t0, 0, 0, 0 } };
    wake_asked = 0; wake_dark = true;
    xh_input_wake_gesture = wake_hook;
    xh_input_feed(&s, dtap, 5, t0, counter, hz);                       // the source does not take the key
    CHECK(count_code(&d, got, 116) == 0 && wake_asked == 0);
    s.wake = true;
    xh_input_wake_gesture = NULL;                                      // no hook: off
    xh_input_feed(&s, dtap, 5, t0, counter, hz);
    CHECK(count_code(&d, got, 116) == 0);
    xh_input_wake_gesture = wake_hook;
    wake_dark = false;                                                 // the panel is lit
    xh_input_feed(&s, dtap, 5, t0, counter, hz);
    CHECK(count_code(&d, got, 116) == 0 && wake_asked == 1 && s.wakes == 0);
    wake_dark = true;
    xh_input_feed(&s, dtap, 5, t0 + 1000000, counter, hz);            // dark: one press, one release
    unsigned nk = input_take(&d, got, 32), press = 0, release = 0, at_press = 99, at_release = 99;
    for (unsigned i = 0; i < nk; i++)
      if (got[i].type == 1 && got[i].code == 116) { if (got[i].value == 1) { press++; at_press = i; } else if (got[i].value == 0) { release++; at_release = i; } }
    CHECK(press == 1 && release == 1 && at_press < at_release && s.wakes == 1);
    CHECK(at_press + 1 < nk && got[at_press + 1].type == 0 && at_release + 1 < nk && got[at_release + 1].type == 0);   // each in its own report
    xh_input_feed(&s, dtap, 5, t0 + 1000000 + 799000000, counter, hz);  // again within 0.8 s: dropped, the hook is not even asked
    CHECK(count_code(&d, got, 116) == 0 && wake_asked == 2 && s.wakes == 1);
    xh_input_feed(&s, dtap, 5, t0 + 1000000 + 800000000, counter, hz);  // 0.8 s later: once more
    CHECK(count_code(&d, got, 116) == 2 && s.wakes == 2);
    const xh_input_ev other[] = { { t0, 1, 143, 2 }, { t0, 1, 143, 0 }, { t0, 0, 0, 0 } };
    xh_input_feed(&s, other, 3, t0 + 9000000000, counter, hz);         // a repeat and a release alone: nothing
    CHECK(count_code(&d, got, 116) == 0 && s.wakes == 2);
    xh_input_wake_gesture = NULL;
    s.wake = false;
  }
  // A key device: the side keys pass, other keys and touch codes do not; after a drop the keys are read again.
  xh_input_source k;
  xh_input_source_init(&k, d.dev, "keys", false);
  k.read_state = fake_read_state;
  const xh_input_ev press[] = { { now, 1, 116, 1 }, { now, 1, 30, 1 }, { now, 3, 0x35, 3 }, { now, 1, 172, 1 }, { now, 0, 0, 0 } };
  xh_input_feed(&k, press, 5, now, counter, hz);
  n = input_take(&d, got, 32);
  CHECK(n == 3 && got[0].code == 116 && got[0].value == 1 && got[1].code == 172 && got[2].type == 0 && k.sent_keys == 4);
  // visionOS's crown: the signed count of steps passes as it is, twice the same too, and nothing counts as held.
  const xh_input_ev turn[] = { { now, 1, XH_CROWN_CODE, -12 }, { now, 1, XH_CROWN_CODE, -12 }, { now, 1, XH_CROWN_CODE, 36 }, { now, 0, 0, 0 } };
  xh_input_feed(&k, turn, 4, now, counter, hz);
  n = input_take(&d, got, 32);
  CHECK(XH_CROWN_CODE == 0x2e7 && n == 4 && got[0].type == 1 && got[0].code == 0x2e7 && got[0].value == -12 && got[1].value == -12 &&
        got[2].value == 36 && got[3].type == 0 && k.sent_keys == 4);
  fake_state.keys = 2;                                                          // power up, volume up down: both changed
  const xh_input_ev kdrop[] = { { now, 0, 3, 0 }, { now, 1, 116, 0 }, { now, 0, 0, 0 } };
  xh_input_feed(&k, kdrop, 3, now, counter, hz);
  n = input_take(&d, got, 32);
  CHECK(n == 3 && got[0].code == 115 && got[0].value == 1 && got[1].code == 116 && got[1].value == 0 && got[2].type == 0 && k.sent_keys == 2);
  // rotate=: the panel's positions turned with the picture. 90 (Android's ROTATION_90, the phone's top to the left): the
  // picture's X is the panel's Y, its Y runs back across the panel's X; 180 and 270 likewise; other axes as they are.
  xh_input_source t;
  xh_input_source_init(&t, d.dev, "touch", true);
  xh_input_source_turned(&t, 1, 0, 4095, 0, 4095);
  uint16_t code = 0x35;
  int32_t value = 700;
  xh_input_turn(&t, &code, &value);
  CHECK(code == 0x36 && value == 3395);
  code = 0x36, value = 1500;
  xh_input_turn(&t, &code, &value);
  CHECK(code == 0x35 && value == 1500);
  code = 0x39, value = 5;
  xh_input_turn(&t, &code, &value);
  CHECK(code == 0x39 && value == 5);
  xh_input_source_turned(&t, 3, 0, 4095, 10, 20);
  code = 0x35, value = 700;
  xh_input_turn(&t, &code, &value);
  CHECK(code == 0x36 && value == 700);
  code = 0x36, value = 12;
  xh_input_turn(&t, &code, &value);
  CHECK(code == 0x35 && value == 18);
  xh_input_source_turned(&t, 2, 0, 4095, 10, 20);
  code = 0x35, value = 700;
  xh_input_turn(&t, &code, &value);
  CHECK(code == 0x35 && value == 3395);
  code = 0x36, value = 12;
  xh_input_turn(&t, &code, &value);
  CHECK(code == 0x36 && value == 18);
  // Through the filter: a touch-down reaches the guest turned, its slot and id as they were; then the lift.
  xh_input_source_turned(&t, 1, 0, 4095, 0, 4095);
  const xh_input_ev tdown[] = { { now, 3, 0x2f, 0 }, { now, 3, 0x39, 9 }, { now, 3, 0x35, 700 }, { now, 3, 0x36, 1500 },
                                { now, 1, 0x14a, 1 }, { now, 0, 0, 0 } };
  xh_input_feed(&t, tdown, 6, now, counter, hz);
  n = input_take(&d, got, 32);
  bool turned_x = false, turned_y = false, id = false;
  for (unsigned i = 0; i < n; i++) {
    if (got[i].type == 3 && got[i].code == 0x35) turned_x = got[i].value == 1500;
    if (got[i].type == 3 && got[i].code == 0x36) turned_y = got[i].value == 3395;
    if (got[i].type == 3 && got[i].code == 0x39) id = got[i].value == 9;
  }
  CHECK(turned_x && turned_y && id && t.sent_id[0] == 9);
  const xh_input_ev tup[] = { { now, 3, 0x39, -1 }, { now, 1, 0x14a, 0 }, { now, 0, 0, 0 } };
  xh_input_feed(&t, tup, 3, now, counter, hz);
  input_take(&d, got, 32);
  CHECK(t.sent_id[0] == -1);
}

// The keyboard device (keyboard=1): its configuration (the guest's transport takes it for a keyboard), a keyboard's keys
// from a key source as reports of their own, repeats not passed on, the side keys still on the touch device, release.
static void test_input_keyboard(void)
{
  driver t = { .dev = xh_virtio_input_create(0, 46) }, k = { .dev = xh_virtio_input_create_keyboard(0, 47) };
  CHECK(t.dev && k.dev && R(&k, 8) == 18);
  xh_virtio_mmio_write(k.dev, 0x100, 1, 1);                                     // the name
  CHECK(xh_virtio_mmio_read(k.dev, 0x102, 1) == 15 && xh_virtio_mmio_read(k.dev, 0x108 + 7, 4) == 0x6279656b);   // "keyb"
  xh_virtio_mmio_write(k.dev, 0x100, 1, 0x11);                                  // EV_BITS of EV_KEY: KEY_ENTER 28, KEY_A 30
  xh_virtio_mmio_write(k.dev, 0x101, 1, 1);
  CHECK(xh_virtio_mmio_read(k.dev, 0x102, 1) == 32 && (xh_virtio_mmio_read(k.dev, 0x108 + 3, 1) & 0x50) == 0x50);
  xh_virtio_mmio_write(k.dev, 0x101, 1, 3);                                     // no axes
  CHECK(xh_virtio_mmio_read(k.dev, 0x102, 1) == 0);
  xh_virtio_mmio_write(k.dev, 0x100, 1, 0x10);                                  // no INPUT_PROP_DIRECT
  CHECK(xh_virtio_mmio_read(k.dev, 0x102, 1) == 0);
  CHECK(driver_init(&t, 0, 2, GUEST_PA + 0x10000) && driver_init(&k, 0, 2, GUEST_PA + 0x30000));
  for (unsigned i = 0; i < 8; i++) {
    driver_send(&t, 0, (const uint64_t[][3]){ { GUEST_PA + 0x50000 + i * 8, 8, 1 } }, 1, false);
    driver_send(&k, 0, (const uint64_t[][3]){ { GUEST_PA + 0x58000 + i * 8, 8, 1 } }, 1, false);
  }
  W(&t, 0x50, 0);
  W(&k, 0x50, 0);
  xh_input_keyboard = k.dev;
  test_ev got[32];
  const uint64_t hz = 19200000, counter = 1000000000;
  const int64_t now = 100000000000;
  xh_input_source s;
  xh_input_source_init(&s, t.dev, "keyboard", false);
  // A source that is not a keyboard (the phone's own key device) keeps its other keys to itself.
  const xh_input_ev own[] = { { now, 1, 30, 1 }, { now, 0, 0, 0 } };
  xh_input_feed(&s, own, 2, now, counter, hz);
  CHECK(input_take(&k, got, 32) == 0 && input_take(&t, got, 32) == 1);
  s.keyboard = true;
  // A down, its repeat, the volume key, a second key down, the first up.
  const xh_input_ev keys[] = { { now, 1, 30, 1 }, { now, 0, 0, 0 }, { now, 1, 30, 2 }, { now, 0, 0, 0 }, { now, 1, 115, 1 }, { now, 0, 0, 0 },
                               { now, 1, 42, 1 }, { now, 1, 30, 0 }, { now, 0, 0, 0 } };
  xh_input_feed(&s, keys, 9, now, counter, hz);
  unsigned n = input_take(&k, got, 32);
  CHECK(n == 6 && got[0].type == 1 && got[0].code == 30 && got[0].value == 1 && got[1].type == 0 && got[2].code == 42 && got[2].value == 1 &&
        got[4].code == 30 && got[4].value == 0 && got[5].type == 0);
  n = input_take(&t, got, 32);
  CHECK(n == 2 && got[0].code == 115 && got[0].value == 1 && got[1].type == 0);       // the side key stays there; key frames send nothing
  // A second up of the same key sends nothing; the client goes: what it holds (42) is released.
  const xh_input_ev again[] = { { now, 1, 30, 0 }, { now, 0, 0, 0 } };
  xh_input_feed(&s, again, 2, now, counter, hz);
  CHECK(input_take(&k, got, 32) == 0 && input_take(&t, got, 32) == 0);
  CHECK(xh_input_keys_up(&s) == 1 && input_take(&k, got, 32) == 2 && got[0].code == 42 && got[0].value == 0 && xh_input_keys_up(&s) == 0);
  // Without a keyboard device a keyboard's keys go nowhere, as before.
  xh_input_keyboard = NULL;
  xh_input_feed(&s, keys, 2, now, counter, hz);
  CHECK(input_take(&t, got, 32) == 1 && got[0].type == 0);
}

// The pointer device (mouse=1): its configuration, the driven call, the socket's absolute pointer in frame pixels scaled
// to the device's range, buttons and wheel as one report, a relative mouse's cursor kept and clamped, the release.
static unsigned mouse_taken;
static void count_driven(void) { mouse_taken++; }

static void test_input_mouse(void)
{
  driver t = { .dev = xh_virtio_input_create(0, 48) }, m = { .dev = xh_virtio_input_create_mouse(0, 49, count_driven) };
  CHECK(t.dev && m.dev);
  xh_virtio_mmio_write(m.dev, 0x100, 1, 0x11);                                  // EV_BITS of EV_KEY: the three buttons
  xh_virtio_mmio_write(m.dev, 0x101, 1, 1);
  CHECK(xh_virtio_mmio_read(m.dev, 0x102, 1) == 35 && xh_virtio_mmio_read(m.dev, 0x108 + 34, 1) == 7 && xh_virtio_mmio_read(m.dev, 0x108 + 3, 1) == 0);
  xh_virtio_mmio_write(m.dev, 0x101, 1, 2);                                     // EV_REL: the wheel
  CHECK(xh_virtio_mmio_read(m.dev, 0x102, 1) == 2 && xh_virtio_mmio_read(m.dev, 0x108 + 1, 1) == 1);
  xh_virtio_mmio_write(m.dev, 0x101, 1, 3);                                     // EV_ABS: RX and RY only
  CHECK(xh_virtio_mmio_read(m.dev, 0x102, 1) == 1 && xh_virtio_mmio_read(m.dev, 0x108, 1) == 0x18);
  xh_virtio_mmio_write(m.dev, 0x100, 1, 0x12);
  xh_virtio_mmio_write(m.dev, 0x101, 1, 4);
  CHECK(xh_virtio_mmio_read(m.dev, 0x102, 1) == 20 && xh_virtio_mmio_read(m.dev, 0x108 + 4, 4) == XH_MOUSE_RANGE);
  CHECK(mouse_taken == 0);
  CHECK(driver_init(&t, 0, 2, GUEST_PA + 0x10000) && driver_init(&m, 0, 2, GUEST_PA + 0x30000));
  for (unsigned i = 0; i < 8; i++) {
    driver_send(&t, 0, (const uint64_t[][3]){ { GUEST_PA + 0x50000 + i * 8, 8, 1 } }, 1, false);
    driver_send(&m, 0, (const uint64_t[][3]){ { GUEST_PA + 0x58000 + i * 8, 8, 1 } }, 1, false);
  }
  W(&t, 0x50, 0);
  W(&m, 0x50, 0);
  W(&m, 0x50, 0);
  CHECK(mouse_taken == 1);                                                      // once
  xh_input_mouse = m.dev;
  test_ev got[32];
  const uint64_t hz = 19200000, counter = 1000000000;
  const int64_t now = 100000000000;
  xh_input_source s;
  xh_input_source_init(&s, t.dev, "socket", true);
  xh_input_source_pointer(&s, 1440, 3120);
  const xh_input_ev click[] = { { now, 3, 0, 1439 }, { now, 3, 1, 1560 }, { now, 1, 0x110, 1 }, { now, 2, 8, -1 }, { now, 0, 0, 0 } };
  xh_input_feed(&s, click, 5, now, counter, hz);
  unsigned n = input_take(&m, got, 32);
  CHECK(n == 5 && got[0].type == 3 && got[0].code == 3 && got[0].value == XH_MOUSE_RANGE && got[1].code == 4 &&
        got[1].value == (int32_t)(1560ll * XH_MOUSE_RANGE / 3119) && got[2].type == 1 && got[2].code == 0x110 && got[2].value == 1 &&
        got[3].type == 2 && got[3].code == 8 && got[3].value == -1 && got[4].type == 0);
  CHECK(input_take(&t, got, 32) == 0);                                          // nothing for the touch screen
  // A move with the button held sends no key again; a touch in the same source still goes to the touch screen.
  const xh_input_ev move[] = { { now, 3, 0, 0 }, { now, 0, 0, 0 } };
  xh_input_feed(&s, move, 2, now, counter, hz);
  CHECK(input_take(&m, got, 32) == 3 && got[0].value == 0 && got[2].type == 0);
  CHECK(xh_input_keys_up(&s) == 1);
  n = input_take(&m, got, 32);
  CHECK(n == 4 && got[2].type == 1 && got[2].code == 0x110 && got[2].value == 0 && xh_input_keys_up(&s) == 0);
  const xh_input_ev touch[] = { { now, 3, 0x2f, 0 }, { now, 3, 0x39, 4 }, { now, 3, 0x35, 10 }, { now, 0, 0, 0 } };
  xh_input_feed(&s, touch, 4, now, counter, hz);
  CHECK(input_take(&m, got, 32) == 0 && input_take(&t, got, 32) == 5);
  // A relative mouse: starts in the middle, moves, stops at the edge.
  xh_input_source r;
  xh_input_source_init(&r, t.dev, "mouse", false);
  xh_input_source_pointer(&r, 1001, 2001);
  const xh_input_ev rel[] = { { now, 2, 0, 100 }, { now, 2, 1, -2000000 }, { now, 0, 0, 0 } };
  xh_input_feed(&r, rel, 3, now, counter, hz);
  n = input_take(&m, got, 32);
  CHECK(n == 3 && got[0].value == (int32_t)(600ll * XH_MOUSE_RANGE / 1000) && got[1].value == 0 && r.pointer_x == 600 && r.pointer_y == 0);
  // With a second display: the device says REL_X and REL_Y too, and a report carries the motion, which does not stop at the frame's
  // edge, beside the position (which does).
  driver v = { .dev = xh_virtio_input_create_mouse(0, 50, count_driven) };
  CHECK(v.dev);
  xh_virtio_input_mouse_set_relative(v.dev);
  xh_virtio_mmio_write(v.dev, 0x100, 1, 0x11);
  xh_virtio_mmio_write(v.dev, 0x101, 1, 2);
  CHECK(xh_virtio_mmio_read(v.dev, 0x102, 1) == 2 && xh_virtio_mmio_read(v.dev, 0x108, 1) == 3 && xh_virtio_mmio_read(v.dev, 0x108 + 1, 1) == 1);
  CHECK(driver_init(&v, 0, 2, GUEST_PA + 0x60000));
  for (unsigned i = 0; i < 8; i++) driver_send(&v, 0, (const uint64_t[][3]){ { GUEST_PA + 0x68000 + i * 8, 8, 1 } }, 1, false);
  W(&v, 0x50, 0);
  xh_input_mouse = v.dev;
  xh_input_mouse_relative = true;
  xh_input_source w;
  xh_input_source_init(&w, t.dev, "mouse", false);
  xh_input_source_pointer(&w, 1001, 2001);
  const xh_input_ev over[] = { { now, 2, 0, 700 }, { now, 2, 0, 50 }, { now, 0, 0, 0 } };
  xh_input_feed(&w, over, 3, now, counter, hz);
  n = input_take(&v, got, 32);
  CHECK(n == 4 && got[0].code == 3 && got[0].value == XH_MOUSE_RANGE && got[1].code == 4 && got[2].type == 2 && got[2].code == 0 && got[2].value == 750 &&
        got[3].type == 0 && w.pointer_x == 1000);
  const xh_input_ev up[] = { { now, 2, 1, -3 }, { now, 0, 0, 0 } };
  xh_input_feed(&w, up, 2, now, counter, hz);
  n = input_take(&v, got, 32);
  CHECK(n == 4 && got[2].type == 2 && got[2].code == 1 && got[2].value == -3 && got[3].type == 0);     // the motion alone: no old dx again
  const xh_input_ev place[] = { { now, 3, 0, 990 }, { now, 0, 0, 0 } };                            // a position: the motion is the difference
  xh_input_feed(&w, place, 2, now, counter, hz);
  n = input_take(&v, got, 32);
  CHECK(n == 4 && got[2].type == 2 && got[2].code == 0 && got[2].value == -10 && w.pointer_x == 990);
  xh_input_mouse_relative = false;
  xh_input_feed(&w, up, 2, now, counter, hz);
  CHECK(input_take(&v, got, 32) == 3);                                          // without it: the position alone, as before
  // Without a pointer device the same events go nowhere.
  xh_input_mouse = NULL;
  xh_input_feed(&r, rel, 3, now, counter, hz);
  CHECK(input_take(&m, got, 32) == 0 && input_take(&t, got, 32) == 1 && r.pointer_x == 600);
}

// The panel as a trackpad (asoft-trackpad=): touches of a pad source through input.c's filter to the mouse device (and Shift to the
// keyboard), the switch to direct touch and back, side keys, SYN_DROPPED, the release.
static void test_input_trackpad(void)
{
  driver t = { .dev = xh_virtio_input_create(0, 51) }, m = { .dev = xh_virtio_input_create_mouse(0, 52, count_driven) },
         k = { .dev = xh_virtio_input_create_keyboard(0, 53) };
  CHECK(t.dev && m.dev && k.dev);
  xh_virtio_input_mouse_set_relative(m.dev);
  CHECK(driver_init(&t, 0, 2, GUEST_PA + 0x10000) && driver_init(&m, 0, 2, GUEST_PA + 0x30000) && driver_init(&k, 0, 2, GUEST_PA + 0x60000));
  for (unsigned i = 0; i < 8; i++) {
    driver_send(&t, 0, (const uint64_t[][3]){ { GUEST_PA + 0x50000 + i * 8, 8, 1 } }, 1, false);
    driver_send(&m, 0, (const uint64_t[][3]){ { GUEST_PA + 0x58000 + i * 8, 8, 1 } }, 1, false);
    driver_send(&k, 0, (const uint64_t[][3]){ { GUEST_PA + 0x68000 + i * 8, 8, 1 } }, 1, false);
  }
  W(&t, 0x50, 0);
  W(&m, 0x50, 0);
  W(&k, 0x50, 0);
  xh_input_mouse = m.dev;
  xh_input_mouse_relative = true;
  xh_input_keyboard = k.dev;
  xh_input_set_trackpad_speed(100);
  xh_input_set_trackpad(true);
  test_ev got[64];
  const uint64_t hz = 19200000, counter = 1000000000;
  int64_t now = 200000000000;
  const int64_t ms = 1000000;
  // The S25 held sideways (rotate=90): a 4096 x 4096 panel under a 3120 x 1440 picture, X along the panel's Y.
  xh_input_source s;
  xh_input_source_init(&s, t.dev, "touch", true);
  s.read_state = fake_read_state;
  xh_input_source_turned(&s, 1, 0, 4095, 0, 4095);
  xh_input_source_pad(&s, 0, 4095, 0, 4095, 3120, 1440);
#define FEED(...) do { const xh_input_ev ev_[] = { __VA_ARGS__ }; xh_input_feed(&s, ev_, sizeof ev_ / sizeof *ev_, now, counter, hz); now += 8 * ms; } while (0)
  // One finger moves along the panel's Y (the picture's +X), then along its X (the picture's -Y): the mouse moves, the touch screen hears nothing.
  FEED({ now, 3, 0x2f, 0 }, { now, 3, 0x39, 1 }, { now, 3, 0x35, 2000 }, { now, 3, 0x36, 1000 }, { now, 1, 0x14a, 1 }, { now, 0, 0, 0 });
  CHECK(input_take(&m, got, 64) == 0);
  FEED({ now, 3, 0x36, 1400 }, { now, 0, 0, 0 });
  unsigned n = input_take(&m, got, 64);
  CHECK(n == 2 && got[0].type == 2 && got[0].code == 0 && got[0].value == 248 && got[1].type == 0);
  FEED({ now, 3, 0x35, 2400 }, { now, 0, 0, 0 });
  n = input_take(&m, got, 64);
  CHECK(n == 2 && got[0].type == 2 && got[0].code == 1 && got[0].value == -114 && got[1].type == 0);
  now += 600 * ms;
  FEED({ now, 3, 0x39, -1 }, { now, 1, 0x14a, 0 }, { now, 0, 0, 0 });
  CHECK(input_take(&m, got, 64) == 0 && input_take(&t, got, 64) == 0 && s.sent_id[0] == -1 && !s.gesture);
  // A tap: the left button, down and up.
  now += 600 * ms;
  FEED({ now, 3, 0x39, 2 }, { now, 1, 0x14a, 1 }, { now, 0, 0, 0 });
  FEED({ now, 3, 0x39, -1 }, { now, 1, 0x14a, 0 }, { now, 0, 0, 0 });
  n = input_take(&m, got, 64);
  CHECK(n == 4 && got[0].type == 1 && got[0].code == 0x110 && got[0].value == 1 && got[2].code == 0x110 && got[2].value == 0);
  // Touched again at once, held, then moved: a drag (the button held), which a side key's frame does not disturb.
  now += 50 * ms;
  FEED({ now, 3, 0x39, 3 }, { now, 1, 0x14a, 1 }, { now, 0, 0, 0 });
  now += 200 * ms;
  FEED({ now, 3, 0x36, 1800 }, { now, 0, 0, 0 });
  n = input_take(&m, got, 64);
  CHECK(n == 4 && got[0].code == 0x110 && got[0].value == 1 && got[2].type == 2 && got[2].code == 0 && s.tp_buttons == 1);
  FEED({ now, 1, 115, 1 }, { now, 0, 0, 0 });
  n = input_take(&t, got, 64);
  CHECK(n == 3 && got[0].code == 115 && got[1].type == 4 && got[2].type == 0 && input_take(&m, got, 64) == 0);
  FEED({ now, 1, 115, 0 }, { now, 0, 0, 0 });
  input_take(&t, got, 64);
  // The client goes (xh_input_keys_up): the button is released, without a click of its own.
  CHECK(xh_input_keys_up(&s) == 1 && !s.tp_buttons && !s.gesture);
  n = input_take(&m, got, 64);
  CHECK(n == 2 && got[0].code == 0x110 && got[0].value == 0 && got[1].type == 0 && xh_input_keys_up(&s) == 0);
  // Two fingers sideways: Shift on the keyboard, then the wheel; Shift is let go with the fingers.
  now += 600 * ms;
  FEED({ now, 3, 0x2f, 0 }, { now, 3, 0x39, 4 }, { now, 3, 0x35, 2000 }, { now, 3, 0x36, 1000 },
       { now, 3, 0x2f, 1 }, { now, 3, 0x39, 5 }, { now, 3, 0x35, 3000 }, { now, 3, 0x36, 1000 }, { now, 0, 0, 0 });
  FEED({ now, 3, 0x2f, 0 }, { now, 3, 0x36, 1300 }, { now, 3, 0x2f, 1 }, { now, 3, 0x36, 1300 }, { now, 0, 0, 0 });
  n = input_take(&k, got, 64);
  CHECK(n == 2 && got[0].type == 1 && got[0].code == 42 && got[0].value == 1 && got[1].type == 0 && input_take(&m, got, 64) == 0);
  FEED({ now, 3, 0x2f, 0 }, { now, 3, 0x36, 1600 }, { now, 3, 0x2f, 1 }, { now, 3, 0x36, 1600 }, { now, 0, 0, 0 });
  n = input_take(&m, got, 64);
  CHECK(n == 2 && got[0].type == 2 && got[0].code == 8 && got[0].value < 0);
  FEED({ now, 3, 0x2f, 0 }, { now, 3, 0x39, -1 }, { now, 3, 0x2f, 1 }, { now, 3, 0x39, -1 }, { now, 1, 0x14a, 0 }, { now, 0, 0, 0 });
  n = input_take(&k, got, 64);
  CHECK(n == 2 && got[0].code == 42 && got[0].value == 0 && input_take(&m, got, 64) == 0 && !s.tp_shift && input_take(&t, got, 64) == 0);
  // The switch to direct touch, from a source that may (the app's socket): the next contact goes to the touch screen, in its slot
  // even when the device does not name it again (slot 1 was the last one; the guest was never told).
  s.control = true;
  FEED({ now, 4, XH_MSC_TRACKPAD, 0 }, { now, 0, 0, 0 });
  CHECK(!xh_input_trackpad() && input_take(&t, got, 64) == 0);
  FEED({ now, 3, 0x39, 7 }, { now, 3, 0x35, 100 }, { now, 3, 0x36, 200 }, { now, 1, 0x14a, 1 }, { now, 0, 0, 0 });
  n = input_take(&t, got, 64);
  CHECK(n == 7 && got[0].code == 0x2f && got[0].value == 1 && got[1].code == 0x39 && got[1].value == 7 && got[2].code == 0x36 && got[2].value == 3995 &&
        got[3].code == 0x35 && got[3].value == 200 && got[4].code == 0x14a && s.sent_id[1] == 7);
  // Switched back while that finger is down: it stays a touch until it lifts.
  xh_input_set_trackpad(true);
  FEED({ now, 3, 0x36, 600 }, { now, 0, 0, 0 });
  CHECK(input_take(&t, got, 64) == 3 && input_take(&m, got, 64) == 0);
  FEED({ now, 3, 0x39, -1 }, { now, 1, 0x14a, 0 }, { now, 0, 0, 0 });
  CHECK(input_take(&t, got, 64) == 4 && s.sent_id[1] == -1 && !s.gesture);
  // Events dropped during a trackpad gesture: the touch screen gets no contact of it, and nothing moves until the fingers are up.
  now += 600 * ms;
  FEED({ now, 3, 0x39, 8 }, { now, 1, 0x14a, 1 }, { now, 0, 0, 0 });
  memset(&fake_state, 0, sizeof fake_state);
  for (unsigned i = 0; i < XH_INPUT_SLOTS; i++) fake_state.id[i] = -1;
  fake_state.id[1] = 8; fake_state.x[1] = 1000; fake_state.y[1] = 1000; fake_state.slot = 1;
  FEED({ now, 0, 3, 0 }, { now, 0, 0, 0 });
  n = input_take(&t, got, 64);
  CHECK(n == 2 && got[0].type == 4 && got[1].type == 0 && s.drops == 1);
  FEED({ now, 3, 0x36, 2000 }, { now, 0, 0, 0 });
  CHECK(input_take(&m, got, 64) == 0 && input_take(&t, got, 64) == 0);
  FEED({ now, 3, 0x39, -1 }, { now, 1, 0x14a, 0 }, { now, 0, 0, 0 });
  CHECK(input_take(&m, got, 64) == 0 && input_take(&t, got, 64) == 0 && !s.gesture);
  // Without the relative mouse the panel stays a touch screen.
  xh_input_mouse_relative = false;
  FEED({ now, 3, 0x39, 9 }, { now, 1, 0x14a, 1 }, { now, 0, 0, 0 });
  CHECK(input_take(&t, got, 64) > 0 && input_take(&m, got, 64) == 0);
  FEED({ now, 3, 0x39, -1 }, { now, 1, 0x14a, 0 }, { now, 0, 0, 0 });
  input_take(&t, got, 64);
#undef FEED
  xh_input_set_trackpad(false);
  xh_input_mouse = NULL;
  xh_input_keyboard = NULL;
}

// The keyboard on the screen inside input.c's filter (xh_osk_*): its fingers stay out of what the guest gets, its keys go to the
// keyboard device, and the guest's touches and the trackpad go on as before.
static bool has_event(const test_ev *got, unsigned n, uint16_t type, uint16_t code, int32_t value)
{
  for (unsigned i = 0; i < n; i++)
    if (got[i].type == type && got[i].code == code && got[i].value == value) return true;
  return false;
}

static const xh_osk_key *osk_key(const xh_osk *o, uint16_t code, uint8_t kind)
{
  for (unsigned i = 0; i < o->nkeys; i++)
    if (o->key[i].code == code && o->key[i].kind == kind) return &o->key[i];
  printf("test_input_osk: no key %u\n", code);
  exit(2);
}

static void test_input_osk(void)
{
  driver t = { .dev = xh_virtio_input_create(0, 61) }, m = { .dev = xh_virtio_input_create_mouse(0, 62, count_driven) },
         k = { .dev = xh_virtio_input_create_keyboard(0, 63) };
  CHECK(t.dev && m.dev && k.dev);
  xh_virtio_input_mouse_set_relative(m.dev);
  CHECK(driver_init(&t, 0, 2, GUEST_PA + 0x10000) && driver_init(&m, 0, 2, GUEST_PA + 0x30000) && driver_init(&k, 0, 2, GUEST_PA + 0x60000));
  for (unsigned i = 0; i < 8; i++) {
    driver_send(&t, 0, (const uint64_t[][3]){ { GUEST_PA + 0x50000 + i * 8, 8, 1 } }, 1, false);
    driver_send(&m, 0, (const uint64_t[][3]){ { GUEST_PA + 0x58000 + i * 8, 8, 1 } }, 1, false);
    driver_send(&k, 0, (const uint64_t[][3]){ { GUEST_PA + 0x68000 + i * 8, 8, 1 } }, 1, false);
  }
  W(&t, 0x50, 0);
  W(&m, 0x50, 0);
  W(&k, 0x50, 0);
  xh_input_mouse = m.dev;
  xh_input_mouse_relative = true;
  xh_input_keyboard = k.dev;
  xh_input_trackpad_switchable = true;
  xh_input_set_trackpad_speed(100);
  xh_input_set_trackpad(false);
  xh_osk_start(3120, 1440, true, 'b', 0);
  CHECK(xh_osk_on());
  static xh_osk ref;                            // the same layout, to find the keys
  xh_osk_init(&ref, 3120, 1440, true);
#define KEY_AT(code_, kind_) osk_key(&ref, (code_), (kind_))
#define X_OF(k_) ((k_)->x + (k_)->w / 2)
#define Y_OF(k_) ((k_)->y + (k_)->h / 2)
  test_ev got[64];
  const uint64_t hz = 19200000, counter = 1000000000;
  int64_t now = 400000000000;
  const int64_t ms = 1000000;
  xh_input_source s;
  xh_input_source_init(&s, t.dev, "touch", true);
  s.read_state = fake_read_state;
  xh_input_source_pad(&s, 0, 3119, 0, 1439, 3120, 1440);
#define FEED(...) do { const xh_input_ev ev_[] = { __VA_ARGS__ }; xh_input_feed(&s, ev_, sizeof ev_ / sizeof *ev_, now, counter, hz); now += 30 * ms; } while (0)
#define DOWN(slot_, id_, x_, y_) FEED({ now, 3, 0x2f, (slot_) }, { now, 3, 0x39, (id_) }, { now, 3, 0x35, (x_) }, { now, 3, 0x36, (y_) }, { now, 1, 0x14a, 1 }, { now, 0, 0, 0 })
#define UP(slot_) FEED({ now, 3, 0x2f, (slot_) }, { now, 3, 0x39, -1 }, { now, 0, 0, 0 })
  // Hidden: a touch is the guest's, as without the keyboard.
  DOWN(0, 1, 1000, 500);
  unsigned n = input_take(&t, got, 64);
  CHECK(has_event(got, n, 3, 0x39, 1) && has_event(got, n, 3, 0x35, 1000) && has_event(got, n, 3, 0x36, 500) && has_event(got, n, 1, 0x14a, 1));
  CHECK(n && got[n - 1].type == 0 && got[n - 2].type == 4);
  UP(0);
  n = input_take(&t, got, 64);
  CHECK(has_event(got, n, 3, 0x39, -1) && has_event(got, n, 1, 0x14a, 0) && input_take(&k, got, 64) == 0);
  // No display helper yet: nobody draws the keyboard, so its button is not there and the touch is the guest's.
  DOWN(0, 20, ref.button_x + 50, ref.button_y + 50);
  n = input_take(&t, got, 64);
  CHECK(has_event(got, n, 3, 0x39, 20));
  UP(0);
  n = input_take(&t, got, 64);
  static char none[16384];
  CHECK(has_event(got, n, 3, 0x39, -1) && xh_osk_state(none, sizeof none) && !strstr(none, "panel "));
  xh_osk_helper(true);
  // The floating button: nothing of it for the guest, and it shows the keyboard.
  DOWN(0, 2, ref.button_x + 50, ref.button_y + 50);
  CHECK(input_take(&t, got, 64) == 0);
  UP(0);
  static char state[16384];
  CHECK(input_take(&t, got, 64) == 0 && xh_osk_state(state, sizeof state) && strstr(state, "panel "));
  // A key: down and up on the keyboard device only.
  const xh_osk_key *a = KEY_AT(30, XH_OSK_PLAIN), *cmd = KEY_AT(125, XH_OSK_MOD), *mode = KEY_AT(0, XH_OSK_MODE);
  DOWN(0, 3, X_OF(a), Y_OF(a));
  n = input_take(&k, got, 64);
  CHECK(n == 2 && got[0].type == 1 && got[0].code == 30 && got[0].value == 1 && got[1].type == 0 && input_take(&t, got, 64) == 0);
  UP(0);
  n = input_take(&k, got, 64);
  CHECK(n == 2 && got[0].code == 30 && got[0].value == 0 && input_take(&t, got, 64) == 0);
  // Taps as `sendevent` makes them (one tracking id every time, no slot event, seconds apart), on keys all over the keyboard: each is
  // a down and an up on the keyboard device, and the guest's touch device hears nothing of any of them.
  static const int tapped[] = { 49, 24, 20, 18, 31, 57 };
  for (unsigned i = 0; i < sizeof tapped / sizeof *tapped; i++) {
    const xh_osk_key *q = KEY_AT(tapped[i], XH_OSK_PLAIN);
    now += 6000 * ms;
    FEED({ now, 3, 0x39, 77 }, { now, 3, 0x35, X_OF(q) }, { now, 3, 0x36, Y_OF(q) }, { now, 1, 0x14a, 1 }, { now, 0, 0, 0 });
    n = input_take(&k, got, 64);
    CHECK(n == 2 && got[0].code == tapped[i] && got[0].value == 1 && input_take(&t, got, 64) == 0);
    now += 80 * ms;
    FEED({ now, 3, 0x39, -1 }, { now, 1, 0x14a, 0 }, { now, 0, 0, 0 });
    n = input_take(&k, got, 64);
    CHECK(n == 2 && got[0].code == tapped[i] && got[0].value == 0 && input_take(&t, got, 64) == 0);
  }
  // Command held on the screen, and a finger on the picture above: a chord. The guest's touch never hears of the keyboard's slot.
  DOWN(1, 4, X_OF(cmd), Y_OF(cmd));
  DOWN(0, 5, 1500, 200);
  n = input_take(&t, got, 64);
  CHECK(has_event(got, n, 3, 0x39, 5) && !has_event(got, n, 3, 0x39, 4) && !has_event(got, n, 3, 0x2f, 1) && has_event(got, n, 1, 0x14a, 1));
  n = input_take(&k, got, 64);
  CHECK(n == 2 && got[0].code == 125 && got[0].value == 1);
  UP(0);
  n = input_take(&t, got, 64);
  CHECK(has_event(got, n, 3, 0x39, -1) && has_event(got, n, 1, 0x14a, 0) && input_take(&k, got, 64) == 0);    // still held
  UP(1);
  n = input_take(&k, got, 64);
  CHECK(n == 2 && got[0].code == 125 && got[0].value == 0 && input_take(&t, got, 64) == 0);
  // Command tapped latches; a tap on the picture is a Command click, and lets it go after the lift.
  now += 1000 * ms;
  DOWN(0, 6, X_OF(cmd), Y_OF(cmd));
  UP(0);
  n = input_take(&k, got, 64);
  CHECK(n == 2 && got[0].code == 125 && got[0].value == 1);
  // The same slot, the same X as the key: the kernel would not repeat X, the guest still gets it.
  FEED({ now, 3, 0x2f, 0 }, { now, 3, 0x39, 7 }, { now, 3, 0x36, 300 }, { now, 1, 0x14a, 1 }, { now, 0, 0, 0 });
  n = input_take(&t, got, 64);
  CHECK(has_event(got, n, 3, 0x39, 7) && has_event(got, n, 3, 0x35, X_OF(cmd)) && has_event(got, n, 3, 0x36, 300));
  CHECK(input_take(&k, got, 64) == 0);
  UP(0);
  n = input_take(&k, got, 64);
  CHECK(n == 2 && got[0].code == 125 && got[0].value == 0);
  input_take(&t, got, 64);
  // A moving finger of the guest's beside a resting one on a key: only what changed.
  DOWN(1, 8, X_OF(a), Y_OF(a));
  DOWN(0, 9, 800, 300);
  input_take(&t, got, 64);
  FEED({ now, 3, 0x2f, 0 }, { now, 3, 0x35, 900 }, { now, 0, 0, 0 });
  n = input_take(&t, got, 64);
  CHECK(n == 3 && got[0].code == 0x35 && got[0].value == 900 && got[1].type == 4 && got[2].type == 0);
  // A frame in which only the keyboard's finger moves: nothing for the touch device.
  FEED({ now, 3, 0x2f, 1 }, { now, 3, 0x35, X_OF(a) + 5 }, { now, 0, 0, 0 });
  CHECK(input_take(&t, got, 64) == 0);
  UP(0);
  UP(1);
  input_take(&t, got, 64);
  input_take(&k, got, 64);
  // The mode key switches to the trackpad. There a finger on a key moves no pointer, one on the picture does.
  DOWN(0, 10, X_OF(mode), Y_OF(mode));
  UP(0);
  CHECK(xh_input_trackpad() && input_take(&t, got, 64) == 0 && input_take(&m, got, 64) == 0 && input_take(&k, got, 64) == 0);
  DOWN(0, 11, X_OF(cmd), Y_OF(cmd));
  FEED({ now, 3, 0x2f, 0 }, { now, 3, 0x35, X_OF(cmd) + 100 }, { now, 0, 0, 0 });
  CHECK(input_take(&m, got, 64) == 0);
  DOWN(1, 12, 1000, 300);
  FEED({ now, 3, 0x2f, 1 }, { now, 3, 0x35, 1200 }, { now, 0, 0, 0 });
  n = input_take(&m, got, 64);
  CHECK(n >= 2 && got[0].type == 2 && got[0].code == 0 && got[0].value > 0 && input_take(&t, got, 64) == 0);
  UP(1);
  UP(0);
  input_take(&m, got, 64);
  n = input_take(&k, got, 64);                  // held while a finger moved on the picture: let go, not latched
  CHECK(has_event(got, n, 1, 125, 1) && has_event(got, n, 1, 125, 0));
  // A trackpad tap with Command latched: the click, then Command up.
  now += 1000 * ms;
  DOWN(0, 13, X_OF(cmd), Y_OF(cmd));
  UP(0);
  input_take(&k, got, 64);
  now += 600 * ms;
  DOWN(0, 14, 1000, 300);
  UP(0);
  n = input_take(&m, got, 64);
  CHECK(has_event(got, n, 1, 0x110, 1) && has_event(got, n, 1, 0x110, 0));
  n = input_take(&k, got, 64);
  CHECK(n == 2 && got[0].code == 125 && got[0].value == 0);
  xh_input_set_trackpad(false);
  // Dropped events: the state read again. A finger on a key and one on the picture; the key's lifted in the drop.
  now += 600 * ms;
  DOWN(1, 15, X_OF(a), Y_OF(a));
  DOWN(0, 16, 700, 200);
  input_take(&t, got, 64);
  input_take(&k, got, 64);
  memset(&fake_state, 0, sizeof fake_state);
  for (unsigned i = 0; i < XH_INPUT_SLOTS; i++) fake_state.id[i] = -1;
  fake_state.id[0] = 16; fake_state.x[0] = 750; fake_state.y[0] = 200; fake_state.slot = 0;
  FEED({ now, 0, 3, 0 }, { now, 0, 0, 0 });
  n = input_take(&k, got, 64);
  CHECK(n == 2 && got[0].code == 30 && got[0].value == 0);
  n = input_take(&t, got, 64);
  CHECK(has_event(got, n, 3, 0x35, 750) && !has_event(got, n, 3, 0x39, -1) && s.sent_id[0] == 16 && s.sent_id[1] == -1);
  // The source goes (the app was killed): what the keyboard holds is let go, and the guest's finger is lifted by the caller.
  UP(0);
  now += 1000 * ms;
  DOWN(1, 17, X_OF(cmd), Y_OF(cmd));
  DOWN(0, 18, X_OF(a), Y_OF(a));
  input_take(&k, got, 64);
  xh_input_keys_up(&s);
  n = input_take(&k, got, 64);
  CHECK(has_event(got, n, 1, 30, 0) && has_event(got, n, 1, 125, 0));
  UP(0);
  UP(1);
  CHECK(input_take(&k, got, 64) == 0);
  input_take(&t, got, 64);
  // The helper dies with the keyboard up and Command latched: the modifier comes up, the keyboard is gone, the touches are
  // the guest's again.
  now += 1000 * ms;
  DOWN(0, 19, X_OF(cmd), Y_OF(cmd));
  UP(0);
  input_take(&k, got, 64);
  input_take(&t, got, 64);
  xh_osk_helper(false);
  n = input_take(&k, got, 64);
  CHECK(n == 2 && got[0].code == 125 && got[0].value == 0);
  CHECK(xh_osk_state(none, sizeof none) && !strstr(none, "panel "));
  DOWN(0, 21, X_OF(a), Y_OF(a));
  n = input_take(&t, got, 64);
  CHECK(has_event(got, n, 3, 0x39, 21) && input_take(&k, got, 64) == 0);
  UP(0);
  input_take(&t, got, 64);
#if defined(__linux__)
  // The link: a helper that connects to <session>/osk.sock is told the state and the keyboard takes touches; one that leaves
  // gives them back.
  char dir[] = "/tmp/asoft-osk-XXXXXX";
  CHECK(mkdtemp(dir) && xh_osk_bind(dir) == 0);
  struct sockaddr_un at = { .sun_family = AF_UNIX };
  snprintf(at.sun_path, sizeof at.sun_path, "%s/osk.sock", dir);
  const int helper = socket(AF_UNIX, SOCK_SEQPACKET, 0);
  const struct timeval limit = { .tv_sec = 5 };
  setsockopt(helper, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
  // The helper looks for the socket when the display's hello reaches it, before the keyboard is served: its connection
  // waits, and is told the state once xnuhost listens.
  CHECK(connect(helper, (struct sockaddr *)&at, sizeof at) == 0);
  CHECK(xh_osk_listen(dir) == 0);
  ssize_t got_n = recv(helper, none, sizeof none - 1, 0);
  CHECK(got_n > 0 && !strncmp(none, "asoft-osk 1 3120 1440 0 ", 24));
  now += 1000 * ms;
  DOWN(0, 22, ref.button_x + 50, ref.button_y + 50);
  UP(0);
  CHECK(input_take(&t, got, 64) == 0);
  // (the state of the pressed button may arrive first: the link sends whenever the state is stale)
  bool panel = false;
  for (unsigned i = 0; i < 4 && !panel; i++) {
    got_n = recv(helper, none, sizeof none - 1, 0);
    none[got_n > 0 ? got_n : 0] = 0;
    panel = got_n > 0 && strstr(none, "panel ");
  }
  CHECK(panel);
  close(helper);
  bool gone = false;
  for (unsigned i = 0; i < 500 && !gone; i++) {
    usleep(10000);
    gone = xh_osk_state(none, sizeof none) && !strstr(none, "panel ");
  }
  CHECK(gone);
#endif
#undef DOWN
#undef UP
#undef FEED
#undef KEY_AT
#undef X_OF
#undef Y_OF
  xh_osk_stop();
  CHECK(!xh_osk_on());
  xh_input_trackpad_switchable = false;
  xh_input_mouse = NULL;
  xh_input_mouse_relative = false;
  xh_input_keyboard = NULL;
}

// The scripted event source (input_script.c): the file's lines as steps.
static void test_input_script(void)
{
  xh_input_step *s = NULL;
  unsigned n = 0, bad = 0;
  CHECK(!xh_input_script_parse("# a panel\nabs 0x35 0 1439 10\n\nabs 0x36 0 3119\nready\nwait 250\ntap 700 1500 40  # a tap\nkey 116\nrepeat 2\n", &s, &n, &bad));
  // 2 axes, ready, wait, tap (6 events, wait, 3 events), key (2 events, wait, 2 events), repeat
  CHECK(n == 2 + 1 + 1 + 10 + 5 + 1 && s[0].kind == XH_STEP_ABS && s[0].code == 0x35 && s[0].max == 1439 && s[0].value == 10 && s[1].value == 0);
  CHECK(s[2].kind == XH_STEP_READY && s[3].kind == XH_STEP_WAIT && s[3].value == 250);
  CHECK(s[4].type == 3 && s[4].code == 0x2f && s[5].code == 0x39 && s[5].value == 1 && s[6].code == 0x35 && s[6].value == 700 &&
        s[7].code == 0x36 && s[7].value == 1500 && s[8].type == 1 && s[8].code == 0x14a && s[8].value == 1 && s[9].type == 0);
  CHECK(s[10].kind == XH_STEP_WAIT && s[10].value == 40 && s[11].code == 0x39 && s[11].value == -1 && s[12].value == 0 && s[13].type == 0);
  CHECK(s[14].type == 1 && s[14].code == 116 && s[14].value == 1 && s[16].kind == XH_STEP_WAIT && s[16].value == 100 && s[17].value == 0);
  CHECK(s[19].kind == XH_STEP_REPEAT && s[19].value == 2);
  free(s);
  CHECK(!xh_input_script_parse("swipe 100 3000 100 1000 160\nrepeat\n", &s, &n, &bad) && n == 6 + 10 * 4 + 3 + 1 && s[n - 1].value == -1 &&
        s[6].kind == XH_STEP_WAIT && s[6].value == 16 && s[8].code == 0x36 && s[8].value == 2800 && s[44].value == 1000);
  free(s);
  CHECK(xh_input_script_parse("wait 5\n\nev 3 0x35\n", &s, &n, &bad) == -1 && bad == 3);
  CHECK(xh_input_script_parse("abs 0x40 0 10\n", &s, &n, &bad) == -1 && bad == 1);
  CHECK(xh_input_script_parse("tap 1 2 x\n", &s, &n, &bad) == -1);
  driver d = { .dev = xh_virtio_input_create(0, 44) };
  CHECK(d.dev && !xh_virtio_ready(d.dev) && driver_init(&d, 0, 2, GUEST_PA + 0x10000) && xh_virtio_ready(d.dev));
}

// ---- the seccomp filter, run as the kernel would ------------------------------------------------
static uint32_t bpf_run(const struct xs_filter_insn *f, unsigned n, uint32_t nr, uint64_t ip, const uint64_t args[6], uint32_t arch)
{
  struct { uint32_t nr, arch; uint64_t ip, args[6]; } data = { nr, arch, ip, { args[0], args[1], args[2], args[3], args[4], args[5] } };
  uint32_t a = 0;
  for (unsigned pc = 0; pc < n; pc++) {
    switch (f[pc].code) {
    case 0x20: memcpy(&a, (uint8_t *)&data + f[pc].k, 4); break;
    case 0x15: pc += a == f[pc].k ? f[pc].jt : f[pc].jf; break;
    case 0x35: pc += a >= f[pc].k ? f[pc].jt : f[pc].jf; break;
    case 0x06: return f[pc].k;
    default: return 0xdead;
    }
  }
  return 0xdead;
}

static void test_filter(void)
{
  struct xs_filter_insn f[XS_FILTER_MAX];
  const uint64_t lo = 0x7e00000000ull, hi = lo + 3000, none[6] = { 0 };
  unsigned n = xh_task_filter(f, lo, hi, 5, 6, -1, -1);
  CHECK(n > 0 && n <= XS_FILTER_MAX);
  enum { TRAP = 0x00030000, ALLOW = 0x7fff0000, KILL = (int)0x80000000 };
  const uint32_t arm = 0xc00000b7;
  // iOS code: every system call traps, whatever Linux number x8 happens to hold
  CHECK(bpf_run(f, n, 98, 0x100004000ull, none, arm) == TRAP);
  CHECK(bpf_run(f, n, 222, 0x180001234ull, none, arm) == TRAP);
  CHECK(bpf_run(f, n, 93, lo - 4, none, arm) == TRAP);
  CHECK(bpf_run(f, n, 93, hi, none, arm) == TRAP);
  CHECK(bpf_run(f, n, 93, 0x7f00000010ull, none, arm) == TRAP);                 // same low word, other high word
  // the stub: its own calls pass
  CHECK(bpf_run(f, n, 98, lo + 0x100, none, arm) == (uint32_t)ALLOW);           // futex
  CHECK(bpf_run(f, n, 139, lo + 0x10, none, arm) == (uint32_t)ALLOW);           // rt_sigreturn
  CHECK(bpf_run(f, n, 220, hi - 4, none, arm) == (uint32_t)ALLOW);              // clone
  CHECK(bpf_run(f, n, 226, lo + 8, none, arm) == (uint32_t)ALLOW);              // mprotect
  // ... but nothing else from there (a jump into the stub's svc with a chosen x8)
  CHECK(bpf_run(f, n, 221, lo + 0x100, none, arm) == TRAP);                     // execve
  CHECK(bpf_run(f, n, 56, lo + 0x100, none, arm) == TRAP);                      // openat
  CHECK(bpf_run(f, n, 129, lo + 0x100, none, arm) == TRAP);                     // kill
  // mmap from the stub: only the two memfds or anonymous memory
  CHECK(bpf_run(f, n, 222, lo + 0x100, (const uint64_t[6]){ 0, 0, 0, 0, 9, 0 }, arm) == TRAP);
  {                                                                              // asoft-cache-file: the system image's descriptor too, one instruction more
    struct xs_filter_insn g[XS_FILTER_MAX];
    const unsigned m = xh_task_filter(g, lo, hi, 5, 6, 9, -1);
    CHECK(m == n + 1 && bpf_run(g, m, 222, lo + 0x100, (const uint64_t[6]){ 0, 0, 0, 0, 9, 0 }, arm) == (uint32_t)ALLOW);
    CHECK(bpf_run(g, m, 222, 0x180001234ull, (const uint64_t[6]){ 0, 0, 0, 0, 9, 0 }, arm) == TRAP);
    CHECK(bpf_run(g, m, 222, lo + 0x100, (const uint64_t[6]){ 0, 0, 0, 0, 10, 0 }, arm) == TRAP && bpf_run(g, m, 98, lo + 0x100, none, arm) == (uint32_t)ALLOW);
    CHECK(bpf_run(g, m, 56, lo + 0x100, none, arm) == TRAP && bpf_run(g, m, 98, 0x100004000ull, none, arm) == TRAP);
  }
  CHECK(bpf_run(f, n, 222, lo + 0x100, (const uint64_t[6]){ 0, 0, 0, 0, 5, 0 }, arm) == (uint32_t)ALLOW);
  CHECK(bpf_run(f, n, 222, lo + 0x100, (const uint64_t[6]){ 0, 0, 0, 0, 6, 0 }, arm) == (uint32_t)ALLOW);
  CHECK(bpf_run(f, n, 222, lo + 0x100, (const uint64_t[6]){ 0, 0, 0, 0, 0xffffffffffffffffull, 0 }, arm) == (uint32_t)ALLOW);
  CHECK(bpf_run(f, n, 222, lo + 0x100, (const uint64_t[6]){ 0, 0, 0, 0, 7, 0 }, arm) == TRAP);
  CHECK(bpf_run(f, n, 98, lo + 0x100, none, 0xc000003e) == (uint32_t)KILL);     // another architecture's call
  // the islands' memfd: one instruction more, and nothing else passes
  const unsigned with = xh_task_filter(f, lo, hi, 5, 6, -1, 7);
  CHECK(with == n + 1);
  CHECK(bpf_run(f, with, 222, lo + 0x100, (const uint64_t[6]){ 0, 0, 0, 0, 7, 0 }, arm) == (uint32_t)ALLOW);
  CHECK(bpf_run(f, with, 222, lo + 0x100, (const uint64_t[6]){ 0, 0, 0, 0, 8, 0 }, arm) == TRAP);
  CHECK(bpf_run(f, with, 222, lo + 0x100, (const uint64_t[6]){ 0, 0, 0, 0, 5, 0 }, arm) == (uint32_t)ALLOW);
  CHECK(bpf_run(f, with, 222, 0x100004000ull, (const uint64_t[6]){ 0, 0, 0, 0, 7, 0 }, arm) == TRAP);
  CHECK(xh_task_filter(f, lo, hi, 5, 6, 8, 7) == n + 2);       // the system image and the islands together
  CHECK(bpf_run(f, n + 2, 222, lo + 0x100, (const uint64_t[6]){ 0, 0, 0, 0, 7, 0 }, arm) == (uint32_t)ALLOW);
  CHECK(bpf_run(f, n + 2, 222, lo + 0x100, (const uint64_t[6]){ 0, 0, 0, 0, 8, 0 }, arm) == (uint32_t)ALLOW);
  CHECK(bpf_run(f, n + 2, 222, lo + 0x100, (const uint64_t[6]){ 0, 0, 0, 0, 9, 0 }, arm) == TRAP);
  CHECK(xh_task_filter(f, lo, hi, 5, 6, -1, 7) == with);
  CHECK(bpf_run(f, with, 98, lo + 0x100, none, arm) == (uint32_t)ALLOW && bpf_run(f, with, 221, lo + 0x100, none, arm) == TRAP);
  CHECK(xh_task_filter(f, 0xfffff000ull, 0x100001000ull, 5, 6, -1, -1) == 0);           // text across a 4 GiB line
}

// The values of a thread's to_host word (stub_abi.h): the acknowledgement of the deferred maps is its own value, so the
// host's FUTEX_WAIT(to_host, the value it read) cannot miss it (OneiOS 1700e0ef).
// ---- the deferred queue's joins (stub_abi.h xs_queue_join, host-overhead 2026-11-15; the map rules 2026-11-29) ----
static struct xs_op qop(uint32_t kind, uint64_t va, uint64_t size, uint32_t prot, uint64_t offset)
{
  return (struct xs_op){ .op = kind, .prot = prot, .va = va, .size = size, .offset = offset };
}

static bool qeq(const struct xs_op *a, const struct xs_op *b)
{
  return a->op == b->op && a->prot == b->prot && a->va == b->va && a->size == b->size && a->offset == b->offset;
}

static void test_queue_join(void)
{
  const uint64_t P = 0x4000;
  struct xs_op last = qop(XS_OP_MAP, 0x100000, P, 3, 0x8000), op, want;
  // the next page of the same file range, same protection: one map of two pages
  op = qop(XS_OP_MAP, 0x100000 + P, P, 3, 0x8000 + P);
  want = qop(XS_OP_MAP, 0x100000, 2 * P, 3, 0x8000);
  CHECK(xs_queue_join(&last, &op) && qeq(&last, &want));
  // the next page with another protection, or another file page, or a gap: two entries
  op = qop(XS_OP_MAP, 0x100000 + 2 * P, P, 1, 0x8000 + 2 * P);
  CHECK(!xs_queue_join(&last, &op) && last.size == 2 * P);
  op = qop(XS_OP_MAP, 0x100000 + 2 * P, P, 3, 0x40000);
  CHECK(!xs_queue_join(&last, &op));
  op = qop(XS_OP_MAP, 0x100000 + 3 * P, P, 3, 0x8000 + 3 * P);
  CHECK(!xs_queue_join(&last, &op));
  // descending adjacent ranges, including a third page; wrong prot/offset, gap, or overlap stays separate
  last = qop(XS_OP_MAP, 0x100000 + 2 * P, P, 3, 0x8000 + 2 * P);
  op = qop(XS_OP_MAP, 0x100000 + P, P, 3, 0x8000 + P);
  want = qop(XS_OP_MAP, 0x100000 + P, 2 * P, 3, 0x8000 + P);
  CHECK(xs_queue_join(&last, &op) && qeq(&last, &want));
  op = qop(XS_OP_MAP, 0x100000, P, 1, 0x8000);
  CHECK(!xs_queue_join(&last, &op) && last.size == 2 * P);
  op = qop(XS_OP_MAP, 0x100000, P, 3, 0x40000);
  CHECK(!xs_queue_join(&last, &op));
  op = qop(XS_OP_MAP, 0x100000 - P, P, 3, 0x8000 - P);
  CHECK(!xs_queue_join(&last, &op));
  op = qop(XS_OP_MAP, 0x100000, 2 * P, 3, 0x8000);
  CHECK(!xs_queue_join(&last, &op));
  op = qop(XS_OP_MAP, 0x100000, P, 3, 0x8000);
  want = qop(XS_OP_MAP, 0x100000, 3 * P, 3, 0x8000);
  CHECK(xs_queue_join(&last, &op) && qeq(&last, &want));
  // overflow boundaries never coalesce
  last = qop(XS_OP_MAP, UINT64_MAX - P + 1, P, 3, UINT64_MAX - P + 1);
  op = qop(XS_OP_MAP, 0, P, 3, 0);
  CHECK(!xs_queue_join(&last, &op));
  last = qop(XS_OP_MAP, 0, P, 3, 0);
  op = qop(XS_OP_MAP, UINT64_MAX - P + 1, P, 3, UINT64_MAX - P + 1);
  CHECK(!xs_queue_join(&last, &op));
  // the same range mapped again: the later map
  last = qop(XS_OP_MAP, 0x200000, P, 1, 0x1000 * 4);
  op = qop(XS_OP_MAP, 0x200000, P, 3, 0x40000);
  CHECK(xs_queue_join(&last, &op) && last.prot == 3 && last.offset == 0x40000 && last.size == P);
  // unmaps: adjacent below and above, overlapping, apart
  last = qop(XS_OP_UNMAP, 0x300000, P, 0, 0);
  op = qop(XS_OP_UNMAP, 0x300000 + P, P, 0, 0);
  CHECK(xs_queue_join(&last, &op) && last.va == 0x300000 && last.size == 2 * P);
  op = qop(XS_OP_UNMAP, 0x300000 - P, P, 0, 0);
  CHECK(xs_queue_join(&last, &op) && last.va == 0x300000 - P && last.size == 3 * P);
  op = qop(XS_OP_UNMAP, 0x300000, 4 * P, 0, 0);
  CHECK(xs_queue_join(&last, &op) && last.va == 0x300000 - P && last.size == 5 * P);
  op = qop(XS_OP_UNMAP, 0x300000 + 6 * P, P, 0, 0);
  CHECK(!xs_queue_join(&last, &op) && last.size == 5 * P);
  // unmap then map of the same page (a fault that changed the entry): the map alone, which replaces the old page
  last = qop(XS_OP_UNMAP, 0x400000, P, 0, 0);
  op = qop(XS_OP_MAP, 0x400000, P, 3, 0x10000);
  CHECK(xs_queue_join(&last, &op) && last.op == XS_OP_MAP && last.offset == 0x10000 && last.prot == 3);
  // map then unmap of the same page: the unmap alone; of another size: both
  op = qop(XS_OP_UNMAP, 0x400000, P, 0, 0);
  CHECK(xs_queue_join(&last, &op) && last.op == XS_OP_UNMAP && last.va == 0x400000 && last.size == P);
  last = qop(XS_OP_MAP, 0x400000, P, 3, 0x10000);
  op = qop(XS_OP_UNMAP, 0x400000, 2 * P, 0, 0);
  CHECK(!xs_queue_join(&last, &op) && last.op == XS_OP_MAP);
  // unmap then map of a part of it: both (the rest must still go)
  last = qop(XS_OP_UNMAP, 0x500000, 2 * P, 0, 0);
  op = qop(XS_OP_MAP, 0x500000, P, 3, 0);
  CHECK(!xs_queue_join(&last, &op) && last.op == XS_OP_UNMAP && last.size == 2 * P);
  // a protect or a clone never joins
  last = qop(XS_OP_PROTECT, 0x600000, P, 1, 0);
  op = qop(XS_OP_PROTECT, 0x600000 + P, P, 1, 0);
  CHECK(!xs_queue_join(&last, &op));
  op = qop(XS_OP_UNMAP, 0x600000, P, 0, 0);
  CHECK(!xs_queue_join(&last, &op));
  // a map inside the map before it, same protection and the file offset that part has there: joined, the entry unchanged;
  // every start, size, file offset and protection against a map of 8 pages, joined exactly when the rule says
  const uint64_t PAGE = 4096;
  for (uint64_t start = 0; start < 8; start++)
    for (uint64_t size = 1; size <= 8; size++)
      for (uint64_t offset = 0; offset < 16; offset++)
        for (uint32_t prot = 1; prot <= 3; prot++) {
          struct xs_op a = qop(XS_OP_MAP, 0x100000, 8 * PAGE, 3, 8 * PAGE), b = qop(XS_OP_MAP, a.va + start * PAGE, size * PAGE, prot, offset * PAGE);
          const struct xs_op old = a;
          const bool same = start == 0 && size == 8, contained = start + size <= 8 && offset == 8 + start && prot == 3;
          const bool merged = xs_queue_join(&a, &b);
          CHECK(merged == (same || contained));
          CHECK(qeq(&a, same ? &b : &old));
        }
}

// depac (src/depac.c, PACLESS-IOS27.md): a text page of arm64e code on a host without pointer authentication
static bool test_depac_load(uint64_t addr, unsigned size, uint64_t *v, void *ctx) { (void)ctx; (void)size; *v = *(uint64_t *)(uintptr_t)addr; return true; }
static void test_depac(void)
{
  CHECK(xh_plain_arm64_userland(XH_IOS16_BUILD) && xh_plain_arm64_userland(XH_IOS7_BUILD) && !xh_plain_arm64_userland("24B119") && !xh_plain_arm64_userland("24S118") && !xh_plain_arm64_userland("") && !xh_plain_arm64_userland(NULL));
  uint32_t text[10] = { 0xd503233f /* paciasp */, 0xdac10020 /* pacia x0, x1 */, 0xd73f0820 /* blraa x1, x0 */, 0xd65f0bff /* retaa */, 0xf8201441 /* ldraa x1, [x2, #8] */,
                        0xf8bfc020 /* ldapr x0, [x1] */, 0xf87ffc41 /* ldraa x1, [x2, #-8]! (pre-index range: ldr) */, 0xf8600c41 /* ldraa x1, [x2, #-4096]!: no plain word */,
                        0xd53bd060 /* mrs x0, TPIDRRO_EL0 */, 0xdac143e5 /* xpaci x5 */ };
  xh_text_fixup_depac = false;
  CHECK(xh_text_fixup(text, sizeof text) == 1 && text[0] == 0xd503233f && text[1] == 0xdac10020 && text[8] == 0xd53bd040);   // off: only the TPIDR fixup
  text[8] = 0xd53bd060;
  xh_text_fixup_depac = true;
  uint32_t changed = xh_text_fixup(text, sizeof text);
  xh_text_fixup_depac = false;
  CHECK(changed == 9 && text[0] == 0xd503201f && text[1] == 0xd503201f && text[2] == 0xd63f0020 && text[3] == 0xd65f03c0 && text[4] == 0xf9400441 &&
        text[5] == 0xc8dffc20 && text[6] == 0xf85f8c41 && text[7] == 0xf8600c41 && text[8] == 0xd53bd040 && text[9] == 0xd503201f);
  // the one the page cannot carry is emulated: ldraa x1, [x2, #-4096]! (xh_sysreg_emulate's depac_emulate)
  uint64_t cell[2] = { 0x1122334455667788ull, 0 }, x[32] = { 0 }, pc = 0x1000;
  uint32_t ldra = 0xf8600c41;
  x[2] = (uint64_t)(uintptr_t)&cell[0] + 4096;
  CHECK(depac_emulate(ldra, x, &pc, test_depac_load, NULL) && pc == 0x1004 && x[1] == cell[0] && x[2] == (uint64_t)(uintptr_t)&cell[0]);
  x[0] = 0x2000; x[1] = 0x5000; x[30] = 0x77;
  CHECK(depac_emulate(0xd73f0820 /* blraa x1, x0 */, x, &pc, test_depac_load, NULL) && pc == 0x5000 && x[30] == 0x1008);
  CHECK(depac_emulate(0xd65f0bff /* retaa */, x, &pc, test_depac_load, NULL) && pc == 0x1008);
  CHECK(!depac_emulate(0xd503201f, x, &pc, test_depac_load, NULL));   // a plain nop is not ours
  pc = 0x1000;
  CHECK(depac_emulate(0xd503233f, x, &pc, test_depac_load, NULL) && pc == 0x1004);   // paciasp: a nop
  // a collection image: a thin MH_EXECUTE with one __TEXT_EXEC,__text of 4 words
  uint8_t img[512] = { 0 };
  uint32_t *h = (uint32_t *)img;
  h[0] = 0xfeedfacf; h[3] = 2; h[4] = 1; h[5] = 72 + 80;
  uint32_t *seg = (uint32_t *)(img + 32);
  seg[0] = 0x19; seg[1] = 72 + 80; seg[15] = 5; seg[16] = 1;                  // initprot r-x, one section
  uint32_t *sect = (uint32_t *)(img + 32 + 72);
  memcpy(sect, "__text", 7); sect[10] = 0; sect[11] = 0;
  sect[10] = 4 * 4; sect[12] = 256;                                          // size (64-bit at +40: words 10,11), offset (+48: word 12)
  sect[16] = 0x80000400;
  uint32_t *code = (uint32_t *)(img + 256);
  code[0] = 0xdac10020; code[1] = 0xd65f0fff; code[2] = 0xd503201f; code[3] = 0xd61f0800 | (5 << 5) | 31;
  uint64_t traps = 99;
  CHECK(xh_depac_macho(img, sizeof img, &traps) == 3 && traps == 0 && code[0] == 0xd503201f && code[1] == 0xd65f03c0 && code[3] == (0xd61f0000u | (5 << 5)));
  // corecrypto's integrity seal: SHA-256 and HMAC-SHA256 with the one-byte key 0 (known answers from Python's hashlib / hmac)
  static const uint8_t sha_abc[32] = { 0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23, 0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad }, hmac_abc300[32] = { 0xd0, 0x4d, 0xc0, 0xa9, 0x27, 0xa7, 0xa9, 0x15, 0x37, 0xca, 0xbe, 0x35, 0xa4, 0x90, 0xb0, 0xae, 0x49, 0xbd, 0xd7, 0xd0, 0x01, 0x93, 0xb5, 0xba, 0x65, 0x21, 0x26, 0xe2, 0xb7, 0x3e, 0xd4, 0x12 };
  uint8_t digest[32], long_text[300];
  for (unsigned i = 0; i < 300; i++) long_text[i] = "abc"[i % 3];
  depac_sha256((const uint8_t *)"abc", 3, digest);
  CHECK(!memcmp(digest, sha_abc, 32));
  depac_fips_hmac(long_text, 300, digest);
  CHECK(!memcmp(digest, hmac_abc300, 32));
  xh_config c;
  xh_config_defaults(&c);
  CHECK(c.depac == -1 && xh_config_set(&c, "depac", "on") == 0 && c.depac == 1 && xh_config_set(&c, "depac", "auto") == 0 && c.depac == -1);
}


// x1 (src/x1.c): the arm64e.x1 instructions (PAuth_LR, CPA, CSSC). Every constant here is llvm-mc's (-mattr=+cssc,+pauth-lr,+cpa,+pauth).
static uint64_t x1_rng_state = 0x243f6a8885a308d3ull;
static uint64_t x1_rng(void) { x1_rng_state ^= x1_rng_state << 13; x1_rng_state ^= x1_rng_state >> 7; x1_rng_state ^= x1_rng_state << 17; return x1_rng_state; }
static uint64_t x1_value(void)     // edge values, small ones and random ones
{
  static const uint64_t edge[] = { 0, 1, 2, ~0ull, 0x7f, 0x80, 0xff, 0x100, 0x7fffffffull, 0x80000000ull, 0x80000001ull, 0xffffffffull, 0x100000000ull, 0xffffffff00000000ull,
                                   0xffffffff80000000ull, 0x7fffffffffffffffull, 0x8000000000000000ull, 0x8000000000000001ull, 0x5555555555555555ull, 0xffffffffffffff80ull };
  const uint64_t r = x1_rng();
  if ((r & 3) == 0) return edge[(r >> 2) % (sizeof edge / sizeof *edge)];
  if ((r & 3) == 1) return 1ull << ((r >> 2) & 63);
  return x1_rng();
}

// The text fixup's word as it was before x1 (x1 off must not change anything).
static uint32_t textfix_before_x1(uint32_t w, bool svc, bool depac)
{
  if (svc && w == 0xd4001001u) return XH_SVC_MARK;
  if (depac) { uint32_t plain; if (depac_rewrite(w, &plain) == DEPAC_REWRITTEN) return plain; }
  if ((w & 0xffffffe0u) == 0xd53bd060u) return 0xd53bd040u | (w & 31);
  if ((w & 0xffffffe0u) == 0xd53bd040u) return 0xd2800000u | (w & 31);
  if ((w & 0xffffffe0u) == 0xd51bd040u) return 0xd503201fu;
  return w;
}

static const struct { uint32_t insn, plain, depac; x1_class cls; } x1_words[] = {
  { 0xdac1a3fe, 0xd503233f, 0xd503201f, X1_SIGN }, { 0xdac183fe, 0xd503233f, 0xd503201f, X1_SIGN },                 // paciasppc pacnbiasppc
  { 0xdac1a7fe, 0xd503237f, 0xd503201f, X1_SIGN }, { 0xdac187fe, 0xd503237f, 0xd503201f, X1_SIGN },                 // pacibsppc pacnbibsppc
  { 0xdac18bfe, 0xd503211f, 0xd503201f, X1_PAC171615 }, { 0xdac18ffe, 0xd503215f, 0xd503201f, X1_PAC171615 },
  { 0xdac1bbfe, 0xd503219f, 0xd503201f, X1_AUT171615 }, { 0xdac1bffe, 0xd50321df, 0xd503201f, X1_AUT171615 },
  { 0xf380003f, 0xd50323bf, 0xd503201f, X1_AUTSPPC }, { 0xf39fffff, 0xd50323bf, 0xd503201f, X1_AUTSPPC },           // autiasppc #-4, #-262140
  { 0xf3a0003f, 0xd50323ff, 0xd503201f, X1_AUTSPPC }, { 0xdac190be, 0xd50323bf, 0xd503201f, X1_AUTSPPC },           // autibsppc #-4, autiasppc x5
  { 0xdac194be, 0xd50323ff, 0xd503201f, X1_AUTSPPC },                                                               // autibsppc x5
  { 0x5500003f, 0xd65f0bff, 0xd65f03c0, X1_RETSPPC }, { 0x553fffff, 0xd65f0fff, 0xd65f03c0, X1_RETSPPC },           // retaasppc #-4, retabsppc #-262140
  { 0xd65f0be5, 0xd65f0bff, 0xd65f03c0, X1_RETSPPC }, { 0xd65f0fe5, 0xd65f0fff, 0xd65f03c0, X1_RETSPPC },           // retaasppc x5, retabsppc x5
  { 0x9a032041, 0x8b030041, 0x8b030041, X1_ADDPT }, { 0x9a033c41, 0x8b031c41, 0x8b031c41, X1_ADDPT },               // addpt x1, x2, x3{, lsl #7}
  { 0xda032441, 0xcb030441, 0xcb030441, X1_SUBPT },                                                                 // subpt x1, x2, x3, lsl #1
  { 0x9a03305f, 0x8b23705f, 0x8b23705f, X1_ADDPT }, { 0xda0323e1, 0xcb2363e1, 0xcb2363e1, X1_SUBPT },               // addpt sp, x2, x3, lsl #4; subpt x1, sp, x3
  { 0x9b631041, 0x9b031041, 0x9b031041, X1_MADDPT }, { 0x9b639041, 0x9b039041, 0x9b039041, X1_MSUBPT },
};
// no one-word form: CSSC, and addpt/subpt with SP and lsl #5..7
static const struct { uint32_t insn; x1_class cls; } x1_trapped[] = {
  { 0x5ac02041, X1_ABS }, { 0xdac02041, X1_ABS }, { 0x5ac01c41, X1_CNT }, { 0xdac01c41, X1_CNT }, { 0x5ac01841, X1_CTZ }, { 0xdac01841, X1_CTZ },
  { 0x1ac36041, X1_SMAX }, { 0x9ac36041, X1_SMAX }, { 0x1ac36841, X1_SMIN }, { 0x9ac36841, X1_SMIN }, { 0x1ac36441, X1_UMAX }, { 0x9ac36441, X1_UMAX },
  { 0x1ac36c41, X1_UMIN }, { 0x9ac36c41, X1_UMIN }, { 0x11c3fc41, X1_SMAX }, { 0x91c1fc41, X1_SMAX }, { 0x91ca0041, X1_SMIN }, { 0x91c7fc41, X1_UMAX },
  { 0x91cc0441, X1_UMIN }, { 0x11c81441, X1_SMIN }, { 0x11c41441, X1_UMAX }, { 0x11cc1441, X1_UMIN }, { 0x9a03345f, X1_ADDPT }, { 0xda0337e1, X1_SUBPT },
};
// words that must stay nobody's (or depac's): retaa retab paciasp pacibsp autiasp autibsp pacia madd msub add sub add-ext adc smulh umulh udiv lslv rbit clz cls rev nop ret b.eq subs movk
static const uint32_t x1_ordinary[] = { 0xd65f0bff, 0xd65f0fff, 0xd503233f, 0xd503237f, 0xd50323bf, 0xd50323ff, 0xdac10020, 0x9b031041, 0x9b039041, 0x8b030041, 0xcb030441, 0x8b23705f,
  0x9a030041, 0x9b437c41, 0x9bc37c41, 0x9ac30841, 0x9ac32041, 0xdac00041, 0xdac01041, 0xdac01441, 0xdac00c41, 0xd503201f, 0xd65f03c0, 0x54000000, 0xf1000421, 0xf2800001 };

// The expected result of a CSSC operation, in plain C.
static uint64_t x1_reference(x1_class c, bool wide, uint64_t a, uint64_t b)
{
  if (!wide) { a = (uint32_t)a; b = (uint32_t)b; }
  const int64_t sa = wide ? (int64_t)a : (int64_t)(int32_t)a, sb = wide ? (int64_t)b : (int64_t)(int32_t)b;
  uint64_t r = 0;
  switch (c) {
    case X1_ABS: r = sa < 0 ? 0 - (uint64_t)sa : (uint64_t)sa; break;
    case X1_CNT: for (unsigned i = 0; i < 64; i++) r += (a >> i) & 1; break;
    case X1_CTZ: while (r < (wide ? 64u : 32u) && !((a >> r) & 1)) r++; break;
    case X1_SMAX: r = sa > sb ? a : b; break;
    case X1_SMIN: r = sa < sb ? a : b; break;
    case X1_UMAX: r = a > b ? a : b; break;
    case X1_UMIN: r = a < b ? a : b; break;
    default: break;
  }
  return wide ? r : (uint32_t)r;
}

// A stand-in for the CPU's keys: a "signature" in the top bits from the key, the value and the modifier; off: pacia returns its input.
static bool x1_keys_off;
static uint64_t x1_test_sign(bool key_b, uint64_t value, uint64_t modifier)
{
  if (x1_keys_off) return value;
  const uint64_t plain = value & 0x0000ffffffffffffull;
  return plain | ((((plain * 31) ^ (modifier * 17) ^ (key_b ? 0x5a5a : 0x1234)) | 1) << 48);
}
static bool x1_test_auth(bool key_b, uint64_t value, uint64_t modifier, uint64_t *out)
{
  const uint64_t plain = value & 0x0000ffffffffffffull;
  if (x1_test_sign(key_b, plain, modifier) != value) return false;
  *out = plain;
  return true;
}
// Each PAuth_LR word without depac against what its one-word rewrite does.
static void test_x1_signing(void)
{
  for (unsigned off = 0; off < 2; off++) {
    x1_keys_off = off;
    for (unsigned i = 0; i < sizeof x1_words / sizeof *x1_words; i++) {
      if (x1_words[i].cls > X1_RETSPPC) continue;
      const uint32_t insn = x1_words[i].insn, plain = x1_words[i].plain;
      const bool key_b = plain == 0xd503237f || plain == 0xd503215f || plain == 0xd50321df || plain == 0xd50323ff || plain == 0xd65f0fff;
      const x1_class c = x1_words[i].cls;
      uint64_t x[32], want[32], pc = 0x4000, wpc = 0x4004;
      for (unsigned r = 0; r < 32; r++) x[r] = 0x100000000ull + (x1_rng() & 0xfffffffc);
      // for the checking forms, x30 and x17 hold what the signing form would have left
      if (c == X1_AUTSPPC || c == X1_RETSPPC) x[30] = x1_test_sign(key_b, x[30], x[31]);
      if (c == X1_AUT171615) x[17] = x1_test_sign(key_b, x[17], x[16]);
      memcpy(want, x, sizeof x);
      if (c == X1_SIGN) want[30] = x1_test_sign(key_b, x[30], x[31]);
      else if (c == X1_PAC171615) want[17] = x1_test_sign(key_b, x[17], x[16]);
      else if (c == X1_AUT171615) want[17] = x[17] & 0x0000ffffffffffffull;
      else if (c == X1_AUTSPPC) want[30] = x[30] & 0x0000ffffffffffffull;
      else wpc = x[30] & 0x0000ffffffffffffull;                             // ret: x30 is not written
      CHECK(x1_emulate(insn, false, x1_test_sign, x1_test_auth, x, &pc) && pc == wpc && !memcmp(x, want, sizeof x));
      // a wrong signature (another modifier) is refused and nothing changes; with the keys off there is nothing to be wrong
      if (!off && (c == X1_AUTSPPC || c == X1_RETSPPC || c == X1_AUT171615)) {
        x[30] = x1_test_sign(key_b, 0x100001000ull, x[31] + 16);
        x[17] = x1_test_sign(key_b, 0x100001000ull, x[16] + 1);
        memcpy(want, x, sizeof x);
        pc = 0x4000;
        CHECK(!x1_emulate(insn, false, x1_test_sign, x1_test_auth, x, &pc) && pc == 0x4000 && !memcmp(x, want, sizeof x));
      }
    }
  }
  x1_keys_off = false;

  // header pages with x1 and no depac: svc and TPIDR fixed, the x1 words left; a dylib of the shared cache fixed whole
  uint32_t page[1024];
  for (unsigned kind = 0; kind < 3; kind++) {                  // a Mach-O header, a cache dylib's header, a listed page with no code range
    for (unsigned i = 0; i < 1024; i++) page[i] = 0xd503201f;
    if (kind < 2) { page[0] = 0xfeedfacf; page[6] = kind ? 0x80000000u : 0; }
    page[100] = 0xdac1a3fe; page[101] = 0xd53bd063;
    uint8_t map[sizeof(depac_map_header) + sizeof(depac_map_entry)];
    depac_map_header h = { DEPAC_MAP_MAGIC, DEPAC_MAP_VERSION, 4096, 1, 0, 0, { DEPAC_MAP_X1 | DEPAC_MAP_NO_DEPAC, 0 } };
    depac_map_entry e = { xh_codemap_hash(page, sizeof page), (uint32_t)sizeof map, 0 };
    if (kind == 2) {
      memcpy(map, &h, sizeof h); memcpy(map + sizeof h, &e, sizeof e);
      const char *error = NULL;
      CHECK(xh_codemap_load(map, sizeof map, &error) == 0 && xh_codemap_mode() == (DEPAC_MAP_X1 | DEPAC_MAP_NO_DEPAC));
    }
    xh_text_fixup_x1 = true;
    xh_text_fixup(page, sizeof page);
    xh_text_fixup_x1 = false;
    CHECK(page[101] == 0xd53bd043 && page[100] == (kind == 1 ? 0xd503233f : 0xdac1a3fe));
    if (kind == 2) {
      h.count = 0;                                              // unload: the later tests load their own
      static uint8_t empty[sizeof(depac_map_header)];
      h.reserved[0] = 0; memcpy(empty, &h, sizeof h);
      CHECK(xh_codemap_load(empty, sizeof empty, NULL) == 0 && xh_codemap_mode() == 0);
      h.reserved[0] = 4; memcpy(map, &h, sizeof h);
      const char *error = NULL;
      CHECK(xh_codemap_load(map, sizeof map, &error) != 0 && error && !strcmp(error, "unknown mode"));
    }
  }
}

static void test_x1(void)
{
  test_x1_signing();
  // (a) every rewrite, depac off and on
  for (unsigned i = 0; i < sizeof x1_words / sizeof *x1_words; i++) {
    uint32_t a = 0, b = 0;
    const bool ok = x1_classify(x1_words[i].insn) == x1_words[i].cls && x1_rewrite(x1_words[i].insn, false, &a) == X1_REWRITTEN && a == x1_words[i].plain &&
                    x1_rewrite(x1_words[i].insn, true, &b) == X1_REWRITTEN && b == x1_words[i].depac && depac_classify(x1_words[i].insn) == DEPAC_NONE;
    CHECK(ok);
    if (!ok) printf("  x1 word 0x%08x: 0x%08x 0x%08x\n", x1_words[i].insn, a, b);
    CHECK(xh_textfix_word(x1_words[i].insn, false, false, true) == x1_words[i].plain && xh_textfix_word(x1_words[i].insn, false, true, true) == x1_words[i].depac);
  }
  for (unsigned i = 0; i < sizeof x1_trapped / sizeof *x1_trapped; i++) {
    uint32_t out = 0x12345678;
    const uint32_t w = x1_trapped[i].insn;
    const bool ok = x1_classify(w) == x1_trapped[i].cls && x1_rewrite(w, false, &out) == X1_TRAP && x1_rewrite(w, true, &out) == X1_TRAP && out == 0x12345678 &&
                    depac_classify(w) == DEPAC_NONE && xh_textfix_word(w, true, true, true) == w;
    CHECK(ok);
    if (!ok) printf("  x1 trapped word 0x%08x\n", w);
  }
  for (unsigned i = 0; i < X1_CLASSES; i++) CHECK(strcmp(x1_class_name((x1_class)i), "?"));

  // (b) emulation: PAuth_LR
  uint64_t x[32], want[32], pc;
  for (unsigned i = 0; i < sizeof x1_words / sizeof *x1_words; i++) {
    if (x1_words[i].cls > X1_RETSPPC) continue;
    for (unsigned r = 0; r < 32; r++) x[r] = want[r] = x1_rng();
    pc = 0x4000;
    CHECK(!x1_emulate(x1_words[i].insn, false, NULL, NULL, x, &pc) && pc == 0x4000 && !memcmp(x, want, sizeof x));       // C cannot sign or authenticate
    CHECK(x1_emulate(x1_words[i].insn, true, NULL, NULL, x, &pc) && pc == (x1_words[i].cls == X1_RETSPPC ? want[30] : 0x4004) && !memcmp(x, want, sizeof x));
  }
  for (unsigned i = 0; i < sizeof x1_ordinary / sizeof *x1_ordinary; i++) {
    uint32_t out;
    pc = 0x4000;
    CHECK(x1_classify(x1_ordinary[i]) == X1_NONE && x1_rewrite(x1_ordinary[i], true, &out) == X1_KEEP && !x1_emulate(x1_ordinary[i], true, NULL, NULL, x, &pc) && pc == 0x4000);
  }

  // (b) emulation: CSSC and CPA with random operands (register 31 included, rd == rn often) against plain C
  static const uint32_t one_source[3] = { 0x5ac02000, 0x5ac01c00, 0x5ac01800 };
  static const x1_class one_class[3] = { X1_ABS, X1_CNT, X1_CTZ };
  static const uint32_t two_reg[4] = { 0x1ac06000, 0x1ac06400, 0x1ac06800, 0x1ac06c00 }, two_imm[4] = { 0x11c00000, 0x11c40000, 0x11c80000, 0x11cc0000 };
  static const x1_class two_class[4] = { X1_SMAX, X1_UMAX, X1_SMIN, X1_UMIN };
  unsigned bad = 0, forms[5] = { 0 };
  for (unsigned n = 0; n < 600000; n++) {
    uint32_t rd = x1_rng() & 31, rn = x1_rng() & 31, rm = x1_rng() & 31, ra = x1_rng() & 31;
    if (!(x1_rng() & 7)) rd = 31;
    if (!(x1_rng() & 7)) rn = 31;
    if (!(x1_rng() & 7)) rm = 31;
    if (!(x1_rng() & 3)) rd = rn;
    const bool wide = x1_rng() & 1;
    for (unsigned r = 0; r < 32; r++) x[r] = x1_value();
    if (!(x1_rng() & 7)) x[rm] = x[rn];
    memcpy(want, x, sizeof x);
    const unsigned form = x1_rng() % 5, op = x1_rng() & 3, shift = x1_rng() & 7, imm = x1_rng() & 0xff;
    const uint64_t zn = rn == 31 ? 0 : x[rn], zm = rm == 31 ? 0 : x[rm];
    uint32_t insn;
    forms[form]++;
    if (form == 0) {                          // abs cnt ctz
      const unsigned o = op % 3;
      insn = one_source[o] | (wide ? 1u << 31 : 0) | rn << 5 | rd;
      if (rd != 31) want[rd] = x1_reference(one_class[o], wide, zn, 0);
    } else if (form == 1) {                   // max/min, registers
      insn = two_reg[op] | (wide ? 1u << 31 : 0) | rm << 16 | rn << 5 | rd;
      if (rd != 31) want[rd] = x1_reference(two_class[op], wide, zn, zm);
    } else if (form == 2) {                   // max/min, imm8: signed for smax and smin
      insn = two_imm[op] | (wide ? 1u << 31 : 0) | imm << 10 | rn << 5 | rd;
      const bool is_signed = two_class[op] == X1_SMAX || two_class[op] == X1_SMIN;
      if (rd != 31) want[rd] = x1_reference(two_class[op], wide, zn, is_signed ? (uint64_t)(int64_t)(int8_t)imm : imm);
    } else if (form == 3) {                   // addpt subpt: rd and rn may be SP
      insn = ((op & 1) ? 0xda002000u : 0x9a002000u) | rm << 16 | shift << 10 | rn << 5 | rd;
      want[rd] = (op & 1) ? x[rn] - (zm << shift) : x[rn] + (zm << shift);
    } else {                                  // maddpt msubpt
      insn = ((op & 1) ? 0x9b608000u : 0x9b600000u) | rm << 16 | ra << 10 | rn << 5 | rd;
      const uint64_t za = ra == 31 ? 0 : x[ra];
      if (rd != 31) want[rd] = (op & 1) ? za - zn * zm : za + zn * zm;
    }
    pc = 0x1000;
    if (!x1_emulate(insn, x1_rng() & 1, NULL, NULL, x, &pc) || pc != 0x1004 || memcmp(x, want, sizeof x)) {
      if (bad++ < 5) printf("  x1_emulate 0x%08x: x%u = 0x%llx, want 0x%llx\n", insn, rd, (unsigned long long)x[rd], (unsigned long long)want[rd]);
    }
  }
  CHECK(bad == 0);
  for (unsigned i = 0; i < 5; i++) CHECK(forms[i] > 100000);

  // (c) no word belongs to both: all of the dp1 and ret groups, then 50M words, half of them one bit or one field away from a known one
  unsigned both = 0;
  uint64_t n_x1 = 0, n_depac = 0;
  for (uint32_t w = 0xdac00000u; w <= 0xdac1ffffu; w++) both += x1_classify(w) != X1_NONE && depac_classify(w) != DEPAC_NONE;
  for (uint32_t w = 0xd65f0000u; w <= 0xd65fffffu; w++) both += x1_classify(w) != X1_NONE && depac_classify(w) != DEPAC_NONE;
  CHECK(both == 0 && x1_classify(0xd65f0bff) == X1_NONE && x1_classify(0xd65f0fff) == X1_NONE);
  static const uint32_t seeds[] = { 0xd503201f, 0xdac10000, 0x9ac03000, 0xd61f0800, 0xd63f0800, 0xd65f0bff, 0xf8200400, 0xf8600c00, 0x38bfc000,
                                    0xdac1a3fe, 0xf380001f, 0xdac1901e, 0x5500001f, 0xd65f0be0, 0x9a002000, 0x9b600000, 0x5ac02000, 0x1ac06000, 0x11c00000 };
  uint32_t s = 2463534242u;
  for (unsigned n = 0; n < 50000000u; n++) {
    s ^= s << 13; s ^= s >> 17; s ^= s << 5;
    uint32_t w = s;
    if (n & 1) w = seeds[(s >> 8) % (sizeof seeds / sizeof *seeds)] ^ (s & (n & 2 ? 0x001f03ffu : 1u << (s >> 27)));
    const bool a = x1_classify(w) != X1_NONE, b = depac_classify(w) != DEPAC_NONE;
    both += a && b;
    n_x1 += a; n_depac += b;
  }
  CHECK(both == 0 && n_x1 > 100000 && n_depac > 100000);

  // (d) x1 off: the fixup's word is what it was before, for every word, x1's own included
  unsigned differ = 0;
  for (unsigned n = 0; n < 4000000u; n++) {
    s ^= s << 13; s ^= s >> 17; s ^= s << 5;
    uint32_t w = n & 1 ? x1_words[s % (sizeof x1_words / sizeof *x1_words)].insn : s;
    if ((n & 7) == 2) w = 0xd53bd040u | (s & 0x3f);
    if ((n & 0xffff) == 4) w = 0xd4001001u;
    for (unsigned m = 0; m < 4; m++) differ += xh_textfix_word(w, m & 1, m & 2, false) != textfix_before_x1(w, m & 1, m & 2);
  }
  CHECK(differ == 0);

  // the page fixup, depac off and on; without x1 the x1 words stay
  const uint32_t page_in[6] = { 0xdac1a3fe /* paciasppc */, 0x9a032041 /* addpt */, 0x5ac01841 /* ctz */, 0xd65f0be5 /* retaasppc x5 */, 0xd503233f /* paciasp */, 0xd53bd060 };
  uint32_t page[6];
  for (unsigned m = 0; m < 4; m++) {
    memcpy(page, page_in, sizeof page);
    xh_text_fixup_depac = m & 1; xh_text_fixup_x1 = m & 2;
    const uint32_t n = xh_text_fixup(page, sizeof page);
    xh_text_fixup_depac = xh_text_fixup_x1 = false;
    CHECK(page[2] == 0x5ac01841 && page[5] == 0xd53bd040);
    if (m == 0) CHECK(n == 1 && !memcmp(page, page_in, 5 * 4));
    if (m == 1) CHECK(n == 2 && page[0] == 0xdac1a3fe && page[1] == 0x9a032041 && page[3] == 0xd65f0be5 && page[4] == 0xd503201f);
    if (m == 2) CHECK(n == 4 && page[0] == 0xd503233f && page[1] == 0x8b030041 && page[3] == 0xd65f0bff && page[4] == 0xd503233f);
    if (m == 3) CHECK(n == 5 && page[0] == 0xd503201f && page[1] == 0x8b030041 && page[3] == 0xd65f03c0 && page[4] == 0xd503201f);
  }

  // the kernel image at load: x1 alone, and with depac
  for (unsigned m = 1; m < 4; m++) {
    uint8_t img[512] = { 0 };
    uint32_t *h = (uint32_t *)img, *seg = (uint32_t *)(img + 32), *sect = (uint32_t *)(img + 32 + 72), *code = (uint32_t *)(img + 256);
    h[0] = 0xfeedfacf; h[3] = 2; h[4] = 1; h[5] = 72 + 80;
    seg[0] = 0x19; seg[1] = 72 + 80; seg[15] = 5; seg[16] = 1;
    memcpy(sect, "__text", 7); sect[10] = 4 * 4; sect[12] = 256; sect[16] = 0x80000400;
    code[0] = 0xdac1a3fe; code[1] = 0x5ac01841; code[2] = 0xd65f0fff /* retab */; code[3] = 0x553fffff;
    uint64_t traps = 99;
    const bool depac = m & 1, x1 = m & 2;
    const uint32_t n = xh_image_rewrite(img, sizeof img, depac, x1, &traps);
    if (m == 1) CHECK(n == 1 && traps == 0 && code[0] == 0xdac1a3fe && code[2] == 0xd65f03c0 && code[3] == 0x553fffff);
    if (m == 2) CHECK(n == 2 && traps == 1 && code[0] == 0xd503233f && code[1] == 0x5ac01841 && code[2] == 0xd65f0fff && code[3] == 0xd65f0fff);
    if (m == 3) CHECK(n == 3 && traps == 1 && code[0] == 0xd503201f && code[1] == 0x5ac01841 && code[2] == 0xd65f03c0 && code[3] == 0xd65f03c0);
  }

  // the kernel's own SIGILL path (sysreg.c): x1 on with depac off and on; off, the instruction is nobody's
  xh_vcpu v;
  memset(&v, 0, sizeof v);
  xh_regs r;
  memset(&r, 0, sizeof r);
  r.x[2] = 8; r.x[30] = 0x9000; r.pc = 0x1000;
  CHECK(!xh_sysreg_emulate(&v, &r, 0xdac01841 /* ctz x1, x2 */) && r.pc == 0x1000 && r.x[1] == 0);
  xh_x1 = true;
  CHECK(xh_sysreg_emulate(&v, &r, 0xdac01841) && r.pc == 0x1004 && r.x[1] == 3);
  CHECK(!xh_sysreg_emulate(&v, &r, 0xd65f0be5 /* retaasppc x5 */) && r.pc == 0x1004);
  xh_depac = true;
  CHECK(xh_sysreg_emulate(&v, &r, 0xd65f0be5) && r.pc == 0x9000);
  xh_depac = xh_x1 = false;

  xh_config c;
  xh_config_defaults(&c);
  CHECK(!c.x1 && xh_config_set(&c, "x1", "on") == 0 && c.x1 && c.depac == -1 && xh_config_set(&c, "x1", "auto") != 0 && c.x1 && xh_config_set(&c, "x1", "off") == 0 && !c.x1);
}

// The code map (src/depac_map.c): the text fixup of a page leaves what the map calls data alone, even where it looks like an instruction
// depac on a host WITH pointer authentication (the S25, 2026-12-12: pc = x30 = a signed pointer at the kernel's first instructions): paciasp and the other
// HINT-space PAC words are not NOPs there, they sign x30 with the real key; the plain ret that replaces retab does not authenticate, so the function
// returned through a signed address. After depac nothing may sign and nothing may authenticate, on any host: no word of the rewritten code may be PAC.
static void test_depac_no_pac_left(void)
{
  // every HINT immediate: the PAC ones become nops, the others (nop, yield, wfe, wfi, sev, bti, csdb, esb ...) are left alone
  unsigned pac_hints = 0;
  for (uint32_t imm = 0; imm < 128; imm++) {
    uint32_t w = 0xd503201fu | (imm << 5), out = 0;
    bool pac = imm == 7 || imm == 8 || imm == 10 || imm == 12 || imm == 14 || (imm >= 24 && imm <= 31);
    CHECK((depac_classify(w) == DEPAC_HINT) == pac);
    CHECK(depac_rewrite(w, &out) == (pac ? DEPAC_REWRITTEN : DEPAC_KEEP) && (!pac || out == 0xd503201f));
    pac_hints += pac;
  }
  CHECK(pac_hints == 13);
  CHECK(!strcmp(depac_mnemonic(0xd503233f), "paciasp") && !strcmp(depac_mnemonic(0xd503237f), "pacibsp") && !strcmp(depac_mnemonic(0xd50323bf), "autiasp") &&
        !strcmp(depac_mnemonic(0xd50323ff), "autibsp") && !strcmp(depac_mnemonic(0xd50320ff), "xpaclri") && !strcmp(depac_mnemonic(0xd503211f), "pacia1716"));
  // an arm64e function as the compiler writes it (pacibsp ... retab, and the paciasp / autiasp / retaa form, a tail call with braa, a leaf with xpaclri)
  uint32_t fn[] = { 0xd503237f /* pacibsp */, 0xa9bf7bfd /* stp x29, x30, [sp, #-16]! */, 0x97fffffe /* bl */, 0xa8c17bfd /* ldp x29, x30, [sp], #16 */, 0xd65f0fff /* retab */,
                    0xd503233f /* paciasp */, 0xd10043ff /* sub sp, sp, #16 */, 0x910043ff /* add sp, sp, #16 */, 0xd50323bf /* autiasp */, 0xd65f0bff /* retaa */,
                    0xd503211f /* pacia1716 */, 0xd50320ff /* xpaclri */, 0xd71f0820 /* braa x1, x0 */, 0xd50323ff /* autibsp */, 0xd503231f /* paciaz */, 0xd503239f /* autiaz */,
                    0xdac143e5 /* xpaci x5 */, 0xdac10820 /* pacda x0, x1 */, 0x9ac13020 /* pacga x0, x1, x1 */ };
  uint64_t traps = 0;
  depac_rewrite_code(fn, sizeof fn, NULL, &traps);
  unsigned left = 0;
  for (unsigned i = 0; i < sizeof fn / sizeof *fn; i++) left += depac_classify(fn[i]) != DEPAC_NONE && depac_classify(fn[i]) != DEPAC_LDAPR;
  CHECK(left == 0 && traps == 0 && fn[0] == 0xd503201f && fn[4] == 0xd65f03c0 && fn[5] == 0xd503201f && fn[9] == 0xd65f03c0 && fn[1] == 0xa9bf7bfd);
  // and the page fixup the guest's text takes at page-in does the same with a map that lists the code
  uint32_t page[1024];
  memset(page, 0, sizeof page);
  memcpy(page, fn, sizeof fn);
  xh_text_fixup_depac = true;
  xh_text_fixup(page, sizeof page);
  xh_text_fixup_depac = false;
  left = 0;
  for (unsigned i = 0; i < 1024; i++) left += depac_classify(page[i]) != DEPAC_NONE && depac_classify(page[i]) != DEPAC_LDAPR;
  CHECK(left == 0);
  // the first page of a Mach-O file is not touched: the kernel hashes it again at every exec, from memory (the mount[11] "invalid initial page" of 2026-12-13)
  memset(page, 0, sizeof page);
  page[0] = 0xfeedfacf; page[1] = 0x0100000c; page[700] = 0xd503233f; page[701] = 0xd65f0fff;
  uint64_t before = xh_text_fixup_headers;
  xh_text_fixup_depac = true;
  uint32_t n = xh_text_fixup(page, sizeof page);               // host keys not off: the page is fixed like any other
  CHECK(n == 2 && page[700] == 0xd503201f && page[701] == 0xd65f03c0 && xh_text_fixup_headers == before);
  page[700] = 0xd503233f; page[701] = 0xd65f0fff;
  xh_text_fixup_keep_headers = true;
  n = xh_text_fixup(page, sizeof page);
  xh_text_fixup_depac = false;
  CHECK(n == 0 && page[700] == 0xd503233f && page[701] == 0xd65f0fff && xh_text_fixup_headers == before + 1);
  // but its thread register reads are fixed as anywhere, in the whole of a 16 KiB page: logd reads TPIDRRO_EL0 at 0x3a9c (issue 1490)
  {
    static uint32_t big[4096];
    memset(big, 0, sizeof big);
    big[0] = 0xfeedfacf; big[1] = 0x0100000c; big[700] = 0xd503233f; big[3751] = 0xd53bd068; big[3752] = 0xd65f0fff;
    xh_text_fixup_depac = true;
    CHECK(xh_text_fixup(big, sizeof big) == 1 && big[3751] == 0xd53bd048 && big[700] == 0xd503233f && big[3752] == 0xd65f0fff);
    xh_text_fixup_depac = false;
    before++;
  }
  page[0] = 0xfeedfacf; page[6] = 0x80000000;                      // a header inside the dyld shared cache: MH_DYLIB_IN_CACHE, no exec hashes it
  xh_text_fixup_depac = true;
  n = xh_text_fixup(page, sizeof page);
  xh_text_fixup_depac = false;
  CHECK(n == 2 && page[700] == 0xd503201f && page[701] == 0xd65f03c0 && xh_text_fixup_headers == before + 1);
  page[0] = 0; page[6] = 0; page[700] = 0xd503233f; page[701] = 0xd65f0fff;
  xh_text_fixup_depac = true;
  n = xh_text_fixup(page, sizeof page);
  xh_text_fixup_depac = false;
  CHECK(n == 2 && page[700] == 0xd503201f && page[701] == 0xd65f03c0);
  xh_text_fixup_keep_headers = false;
  // a map entry with no code range (a header page found by pacscan): honoured only when the host's keys are off or it has no PAC
  {
    static uint8_t zmap[256] __attribute__((aligned(8)));
    memset(page, 0, sizeof page);
    page[10] = 0xd503233f; page[11] = 0xd65f0fff;
    depac_map_header zh = { DEPAC_MAP_MAGIC, DEPAC_MAP_VERSION, 4096, 1, 0, 0, { 0, 0 } };
    depac_map_entry ze = { xh_codemap_hash(page, 4096), (uint32_t)(sizeof zh + sizeof ze), 0 };
    zh.fixups_off = ze.ranges_off;
    memcpy(zmap, &zh, sizeof zh); memcpy(zmap + sizeof zh, &ze, sizeof ze);
    const char *zerr = NULL;
    CHECK(xh_codemap_load(zmap, sizeof zmap, &zerr) == 0);
    xh_text_fixup_depac = true;
    CHECK(xh_text_fixup(page, 4096) == 2 && page[10] == 0xd503201f);              // keys not off: fixed whole
    page[10] = 0xd503233f; page[11] = 0xd65f0fff;
    xh_text_fixup_keep_headers = true;
    CHECK(xh_text_fixup(page, 4096) == 0 && page[10] == 0xd503233f);              // host without PAC or keys off: PAC words left alone
    page[12] = 0xd53bd068;
    ze.key = xh_codemap_hash(page, 4096); memcpy(zmap + sizeof zh, &ze, sizeof ze);
    CHECK(xh_codemap_load(zmap, sizeof zmap, &zerr) == 0);
    CHECK(xh_text_fixup(page, 4096) == 1 && page[12] == 0xd53bd048 && page[10] == 0xd503233f);   // the thread register is not
    xh_text_fixup_keep_headers = false;
    xh_text_fixup_depac = false;
  }
}

// The CSSC islands' table (src/x1_table.c) and the text fixup with it. The islands' code itself: tools/x1/islandrun.c, make x1-islands-arm64.
static void test_x1_table(void)
{
  static uint32_t page[4096], original[4096], islands[FX_GAP_SIZE / 4];       // 16 KiB: the listed page is its second 4 KiB
  uint8_t file[512];
  const char *error = NULL;
  for (unsigned i = 0; i < 4096; i++) page[i] = 0xd503201f;
  fx_fill(page + 1024);
  page[3000] = FX_CTZ(1, 1, 2);                                              // a page with a CSSC word the table does not have
  memcpy(original, page, sizeof page);
  uint8_t choices[256] = { 0 };
  unsigned words = 0, island_words = 0;
  for (unsigned i = 1024; i < 2048; i++) {
    if (!x1_is_cssc(page[i])) continue;
    const bool cnt = x1_classify(page[i]) == X1_CNT;
    const unsigned c = i - 1024 > FX_LOOP_END ? X1_ISLAND_NONE : cnt ? X1_ISLAND_V(20) : X1_ISLAND_PLAIN;
    choices[words / 2] |= (uint8_t)(c << (words % 2 * 4));
    words++;
    island_words += x1_island_emit(page[i], c, 0, 0, NULL);
  }
  CHECK(words > 28 && words < 64 && island_words > 2 * words && island_words < 1024);
  uint8_t stream[64] = { FX_PAGE, (uint8_t)(words << 1 | 1), (uint8_t)(island_words | 0x80), (uint8_t)(island_words >> 7) };
  memcpy(stream + 4, choices, (words + 1) / 2);
  const uint32_t length = 4 + (words + 1) / 2;
  const x1_table_header h = { X1_TABLE_MAGIC, X1_TABLE_VERSION, 1, words, 1, length, FX_BASE, FX_MAX_SLIDE, { 1 } };
  const x1_table_region r = { FX_GAP, FX_GAP_SIZE, FX_PAGE, FX_PAGE + 1, 0 };
  const uint64_t key = X1_TABLE_KEY(xh_codemap_hash(page + 1024, 4096));
  size_t n = 0;
  memcpy(file, &h, sizeof h); n += sizeof h;
  memcpy(file + n, &r, sizeof r); n += sizeof r;
  memcpy(file + n, &key, 6); n += 6;
  memcpy(file + n, stream, length); n += length;

  // files that must not load, each leaving nothing behind
  uint8_t bad[512];
#define BAD(change) do { memcpy(bad, file, sizeof bad); x1_table_header *b = (x1_table_header *)bad; x1_table_region *br = (x1_table_region *)(bad + sizeof h); (void)b; (void)br; change; \
    error = NULL; CHECK(x1_table_load(bad, n, &error) < 0 && error && !x1_table_loaded()); } while (0)
  BAD(b->magic++); BAD(b->version = 2); BAD(b->npages = 2); BAD(b->npages = 0); BAD(b->nregions = 65); BAD(b->stream_len--); BAD(b->nsites++);
  BAD(br->va += 0x1000); BAD(br->size = 0); BAD(br->end_page = br->first_page); BAD(br->first_page = FX_PAGE + 1; br->end_page = FX_PAGE + 2);
  BAD(bad[n - length] = 0x90); BAD(bad[n - length + 1] = 1); BAD(bad[n - length + 3] = 0x40);
#undef BAD
  for (size_t cut = 0; cut < n; cut++) CHECK(x1_table_load(file, cut, NULL) < 0);
  CHECK(x1_table_load(file, n, &error) == 0 && x1_table_loaded() && x1_table_island_bytes() == FX_GAP_SIZE);

  // the fixup, as insn.c does it, with the page at frame 40 of a small RAM
  uint8_t *const host = g_mem.host; const uint64_t size = g_mem.size;
  g_mem.host = (uint8_t *)page - 40 * 4096; g_mem.size = 64 * 4096;
  CHECK(x1_table_memory(islands, 64) == 0);
  uint64_t slide = 0;
  const uint64_t va = FX_BASE + FX_PAGE * 4096ull + FX_SLIDE;
  xh_text_fixup_x1 = true;
  CHECK(xh_text_fixup(page, sizeof page) == 0 && !memcmp(page, original, sizeof page));                 // no islands (xh_x1_islands_fd -1): not looked at
  xh_x1_islands_fd = 0;
  CHECK(!x1_table_slide(41, page + 1024, va, &slide));
  const uint32_t changed = xh_text_fixup(page, sizeof page);
  CHECK(changed == words - 2);
  CHECK(x1_table_counts().pages == 1 && x1_table_counts().sites == changed && x1_table_counts().unlisted == 1 && x1_table_counts().words == island_words);
  unsigned branches = 0, used = 0;
  for (unsigned i = 0; i < 4096; i++) {
    if (page[i] == original[i]) continue;
    branches++;
    const uint64_t site = FX_BASE + (FX_PAGE - 1) * 4096ull + 4 * i, island = FX_GAP + 4 * used;
    uint32_t want[X1_ISLAND_MAX];
    const unsigned k = x1_island_emit(original[i], x1_classify(original[i]) == X1_CNT ? X1_ISLAND_V(20) : X1_ISLAND_PLAIN, site, island, want);
    CHECK(i >= 1024 && i < 1024 + FX_LOOP_END && x1_is_cssc(original[i]) && page[i] == x1_branch(site, island) && k && !memcmp(islands + used, want, 4 * k));
    used += k;
  }
  CHECK(branches == changed && used == island_words);

  // the slide: from the marked frame only, inside the cache's range, and not from a frame that holds something else by now
  CHECK(x1_table_slide(41, page + 1024, va, &slide) && slide == FX_SLIDE);
  CHECK(!x1_table_slide(40, page, va, &slide) && !x1_table_slide(42, page + 2048, va, &slide) && !x1_table_slide(99, page, va, &slide));
  CHECK(!x1_table_slide(41, page + 1024, FX_BASE, &slide) && !x1_table_slide(41, page + 1024, va + FX_MAX_SLIDE, &slide) && !x1_table_slide(41, page + 1024, va + 4, &slide));
  CHECK(!x1_table_slide(41, original + 1024, va, &slide));

  // the page read in again: the same branches, the islands written once
  static uint32_t first[4096];
  memcpy(first, page, sizeof page);
  memcpy(page, original, sizeof page);
  CHECK(xh_text_fixup(page, sizeof page) == changed && !memcmp(first, page, sizeof page) && x1_table_counts().words == island_words);
  // alone, as a 4 KiB kernel hands it over
  memcpy(page, original, sizeof page);
  CHECK(xh_text_fixup(page + 1024, 4096) == changed && !memcmp(first, page, sizeof page));
  // with one of the kernel's own text fixups in it (/chosen text-fixups): still found
  static const char fixup[] = "cache.01,3e80,1f2003d5,20008052";                                          // word 928 of the page: nop -> mov w0, #1
  memcpy(page, original, sizeof page);
  xh_codemap_set_fixups(fixup, sizeof fixup);
  page[1024 + 928] = 0x52800020;
  CHECK(xh_text_fixup(page + 1024, 4096) == changed && page[1024 + 928] == 0x52800020);
  xh_codemap_set_fixups("", 0);
  // other contents: nothing; the frame's mark goes
  memcpy(page, original, sizeof page);
  page[1024 + 5] ^= 1 << 5;
  CHECK(xh_text_fixup(page, sizeof page) == 0 && !x1_table_slide(41, page + 1024, va, &slide));
  // a page outside the RAM: fixed, not marked
  static uint32_t other[1024];
  memcpy(other, original + 1024, sizeof other);
  CHECK(xh_text_fixup(other, sizeof other) == changed);

  xh_text_fixup_x1 = false;
  xh_x1_islands_fd = -1;
  g_mem.host = host; g_mem.size = size;
  x1_table_unload();
  CHECK(!x1_table_loaded() && x1_table_island_bytes() == 0);

  xh_config c;
  xh_config_defaults(&c);
  CHECK(c.x1_islands && !*c.x1_table && xh_config_set(&c, "x1-islands", "off") == 0 && !c.x1_islands && xh_config_set(&c, "x1-islands", "1") != 0 && xh_config_set(&c, "x1-islands", "on") == 0 &&
        c.x1_islands && xh_config_set(&c, "x1-table", "/a/b") == 0 && !strcmp(c.x1_table, "/a/b"));
}

static void test_depac_map(void)
{
  static uint32_t page[4096] __attribute__((aligned(16384)));
  static uint8_t map[4096] __attribute__((aligned(8)));
  const uint32_t retaa = 0xd65f0bff, plain_ret = 0xd65f03c0, mrs_ro = 0xd53bd060, mrs_rw = 0xd53bd040;
  const uint32_t fix_old = 0xaabbccdd, fix_new = 0x11223344;
  const unsigned data_at = 100, data2_at = 101, fix_at = 4095;
  memset(page, 0, sizeof page);
  page[0] = 0xd503233f; page[1] = 0xdac10020; page[2] = retaa; page[3] = mrs_ro;       // code
  page[data_at] = retaa; page[data2_at] = mrs_ro;                                        // data that looks like instructions
  page[200] = 0xd65f0bff; page[300] = 0xdac10020;                                        // code range 2: words 200..301
  page[fix_at] = fix_old;
  const uint8_t *ranges_unused = NULL; (void)ranges_unused;
  // a map by hand: one page, two code ranges {0,10} and {200,301}, and one text fixup that changes the last word of the page
  const char fixup[] = "libfoo,3ffc,ddccbbaa,44332211";           // file offset 0x...3ffc: in the page at 0x3ffc; the words as bytes
  uint16_t rng[4] = { 0, 10, 200, 301 };
  depac_map_header h = { DEPAC_MAP_MAGIC, DEPAC_MAP_VERSION, 16384, 1, 0, sizeof fixup, { 0, 0 } };
  depac_map_entry e = { xh_codemap_hash(page, sizeof page), (uint32_t)(sizeof h + sizeof e), 2 };
  h.fixups_off = e.ranges_off + sizeof rng;
  memcpy(map, &h, sizeof h); memcpy(map + sizeof h, &e, sizeof e); memcpy(map + e.ranges_off, rng, sizeof rng); memcpy(map + h.fixups_off, fixup, sizeof fixup);
  const char *error = NULL;
  uint32_t copy[4096];
  memcpy(copy, page, sizeof page);

  // no map loaded: the whole page is fixed
  CHECK(!xh_codemap_lookup(page, sizeof page, &(const uint16_t *){ 0 }, &(uint32_t){ 0 }));
  xh_text_fixup_depac = true;
  uint32_t n = xh_text_fixup(page, sizeof page);
  CHECK(n == 8 && page[2] == plain_ret && page[data_at] == plain_ret && page[data2_at] == mrs_rw);
  memcpy(page, copy, sizeof page);

  CHECK(xh_codemap_load(map, sizeof map, &error) == 0 && xh_codemap_count() == 1);
  unsigned flen = 0;
  const char *fx = xh_codemap_fixups(&flen);
  CHECK(fx && flen == sizeof fixup && !strcmp(fx, fixup));
  const uint16_t *r; uint32_t nr = 0;
  CHECK(xh_codemap_lookup(page, sizeof page, &r, &nr) && nr == 2 && r[0] == 0 && r[1] == 10 && r[2] == 200 && r[3] == 301);
  n = xh_text_fixup(page, sizeof page);
  // code: paciasp -> nop (HINT-space PAC is a NOP too: a PAC host would sign with it), pacia -> nop, retaa -> ret, mrs -> TPIDR_EL0; word 200 retaa -> ret, word 300 pacia -> nop; data 100/101 untouched
  CHECK(n == 6 && page[0] == 0xd503201f && page[1] == 0xd503201f && page[2] == plain_ret && page[3] == mrs_rw);
  CHECK(page[data_at] == retaa && page[data2_at] == mrs_ro && page[200] == plain_ret && page[300] == 0xd503201f);
  memcpy(page, copy, sizeof page);

  // the kernel's text fixup lands first (it changes bytes of the page after the file's hash): found only with the fixups undone
  page[fix_at] = fix_new;
  CHECK(!xh_codemap_lookup(page, sizeof page, &r, &nr));
  xh_codemap_set_fixups(fixup, sizeof fixup);
  CHECK(xh_codemap_lookup(page, sizeof page, &r, &nr) && nr == 2);
  n = xh_text_fixup(page, sizeof page);
  CHECK(n == 6 && page[data_at] == retaa && page[fix_at] == fix_new);
  xh_codemap_set_fixups("", 0);
  // a page of another size, and a page not in the map, are fixed whole
  CHECK(!xh_codemap_lookup(page, 8192, &r, &nr));
  memcpy(page, copy, sizeof page);
  page[500] = 0x12345678;
  CHECK(!xh_codemap_lookup(page, sizeof page, &r, &nr));
  n = xh_text_fixup(page, sizeof page);
  CHECK(n == 8 && page[data_at] == plain_ret);
  xh_text_fixup_depac = false;

  // a bad map is refused
  uint8_t bad[sizeof map];
  memcpy(bad, map, sizeof bad); bad[0] ^= 1;
  CHECK(xh_codemap_load(bad, sizeof bad, &error) < 0 && error);
  memcpy(bad, map, sizeof bad); ((depac_map_header *)bad)->version = 9;
  CHECK(xh_codemap_load(bad, sizeof bad, &error) < 0);
  memcpy(bad, map, sizeof bad); ((depac_map_header *)bad)->count = 1000000;
  CHECK(xh_codemap_load(bad, sizeof bad, &error) < 0);
  memcpy(bad, map, sizeof bad); ((depac_map_entry *)(bad + sizeof h))->nranges = 4000;
  CHECK(xh_codemap_load(bad, sizeof bad, &error) < 0);
  CHECK(xh_codemap_load(map, 20, &error) < 0);
  // the hash tells pages apart
  memcpy(page, copy, sizeof page);
  uint64_t k1 = xh_codemap_hash(page, sizeof page);
  page[4000] ^= 1;
  CHECK(k1 != xh_codemap_hash(page, sizeof page));
}

// The chronod fixups (xh_display_fixups) with depac on: the kernel changes two words of the QuartzCore page at page-in, after it is
// validated and before the host's text fixup. A page the code map lists is found again with the two fixups undone (the map's key
// is the file's page); the page's own PAC words are rewritten, the two replacement words are not touched; an unlisted page (what the
// real depac.map 1e10c90e does with these pages) is fixed whole and the two words stay as the fixups made them.
static void test_depac_display_fixups(void)
{
  static uint32_t page[4096] __attribute__((aligned(16384)));
  static uint8_t map[4096] __attribute__((aligned(8)));
  char list[512];
  const unsigned wait_at = (0x40ea868u & 0x3fffu) / 4, retry_at = (0x40ea90cu & 0x3fffu) / 4;
  const uint32_t wait_old = 0x1e629000u, wait_new = 0x1e67d000u, retry_old = 0x35002d33u, retry_new = 0x35fffe13u;
  const uint32_t retaa = 0xd65f0bff, plain_ret = 0xd65f03c0;
  unsigned length = xh_display_fixups("24A446", list, 0, sizeof list);
  CHECK(length > 0);
  memset(page, 0, sizeof page);
  page[0] = 0xd503233f; page[5] = retaa;                         // code the depac rewrite changes
  page[100] = retaa;                                             // data in the executable segment: the map protects it
  page[wait_at] = wait_old; page[retry_at] = retry_old;
  uint32_t original[4096];
  memcpy(original, page, sizeof page);

  // a map listing the page as the file has it: code words 0..50 and the two fixup words (200..500)
  uint16_t rng[4] = { 0, 50, 200, 500 };
  depac_map_header h = { DEPAC_MAP_MAGIC, DEPAC_MAP_VERSION, 16384, 1, 0, 0, { 0, 0 } };
  depac_map_entry e = { xh_codemap_hash(page, sizeof page), (uint32_t)(sizeof h + sizeof e), 2 };
  memset(map, 0, sizeof map);
  memcpy(map, &h, sizeof h); memcpy(map + sizeof h, &e, sizeof e); memcpy(map + e.ranges_off, rng, sizeof rng);
  const char *error = NULL;
  CHECK(xh_codemap_load(map, sizeof map, &error) == 0);

  // main.c's order: the host's fixups are given to the map after the display ones are in the list
  xh_codemap_set_fixups(list, length);
  page[wait_at] = wait_new; page[retry_at] = retry_new;           // what the kernel did at page-in
  const uint16_t *r; uint32_t nr = 0;
  CHECK(xh_codemap_lookup(page, sizeof page, &r, &nr) && nr == 2);
  xh_text_fixup_depac = true;
  xh_text_fixup(page, sizeof page);
  xh_text_fixup_depac = false;
  CHECK(page[0] == 0xd503201f && page[5] == plain_ret);          // code range rewritten
  CHECK(page[100] == retaa);                                     // data left alone
  CHECK(page[wait_at] == wait_new && page[retry_at] == retry_new);   // the fixups survive the depac rewrite

  // without the fixups in the map's list the page is not found (so main.c must give them to xh_codemap_set_fixups)
  xh_codemap_set_fixups("", 0);
  memcpy(page, original, sizeof page);
  page[wait_at] = wait_new; page[retry_at] = retry_new;
  CHECK(!xh_codemap_lookup(page, sizeof page, &r, &nr));

  // a page the map does not list (a different file page): fixed whole, the replacement words stay
  memset(page, 0, sizeof page);
  page[0] = retaa; page[wait_at] = wait_new; page[retry_at] = retry_new;
  CHECK(!xh_codemap_lookup(page, sizeof page, &r, &nr));
  xh_text_fixup_depac = true;
  xh_text_fixup(page, sizeof page);
  xh_text_fixup_depac = false;
  CHECK(page[0] == plain_ret && page[wait_at] == wait_new && page[retry_at] == retry_new);
  // with the other fixups in the list as well (the map's seals, the UI scale, the baseband), the undo still finds the page
  char all[2048];
  unsigned total = xh_scale_fixups("24A446", 3, all, 0, sizeof all);
  total = xh_display_fixups("24A446", all, total, sizeof all);
  total = xh_baseband_fixups("24A446", all, total, sizeof all);
  xh_codemap_set_fixups(all, total);
  memcpy(page, original, sizeof page);
  page[wait_at] = wait_new; page[retry_at] = retry_new;
  CHECK(xh_codemap_lookup(page, sizeof page, &r, &nr) && nr == 2);
  xh_codemap_set_fixups("", 0);
}

// The iPhone Duo's lists (XH_BUILD_DUO_24C69). One entry: FILE,OFFSET,ORIGINAL,REPLACEMENT.
typedef struct { char file[64]; unsigned long offset; uint8_t original[16], replacement[16]; unsigned length; } duo_fixup;
static bool duo_parse(const char *e, duo_fixup *f)
{
  char o[40], r[40];
  if (sscanf(e, "%63[^,],%lx,%39[0-9a-f],%39[0-9a-f]", f->file, &f->offset, o, r) != 4 || strlen(o) != strlen(r) || strlen(o) % 2 || strlen(o) > 32) return false;
  f->length = (unsigned)strlen(o) / 2;
  for (unsigned i = 0; i < f->length; i++) { sscanf(o + 2 * i, "%2hhx", &f->original[i]); sscanf(r + 2 * i, "%2hhx", &f->replacement[i]); }
  return true;
}

// Every list of the Duo, in main.c's order.
static unsigned duo_list(char *list, unsigned size, unsigned scale)
{
  unsigned n = xh_scale_fixups(XH_BUILD_DUO_24C69, scale, list, 0, size);
  n = xh_display_fixups(XH_BUILD_DUO_24C69, list, n, size);
  n = xh_audio_fixups(XH_BUILD_DUO_24C69, list, n, size);
  n = xh_baseband_fixups(XH_BUILD_DUO_24C69, list, n, size);
  return xh_timebase_fixups(XH_BUILD_DUO_24C69, (xh_timebase){ 5, 4 }, list, n, size);
}

// The Apple files are data, read only and never part of the tree: XNUHOST_DUO_CACHE=<folder of dyld_shared_cache_arm64e_x1.NN>,
// XNUHOST_DUO_COMMCENTER=<its CommCenter>, XNUHOST_DUO_VIRTUALAUDIO=<its VirtualAudio.plugin's binary>, XNUHOST_DUO_MAP=<pacscan --x1 --no-depac map of that cache>. Without them: skipped.
static void test_duo_files(const char *list, unsigned length)
{
  const char *cache = getenv("XNUHOST_DUO_CACHE"), *commcenter = getenv("XNUHOST_DUO_COMMCENTER"), *mapfile = getenv("XNUHOST_DUO_MAP"), *virtualaudio = getenv("XNUHOST_DUO_VIRTUALAUDIO");
  if (!cache || !commcenter) { printf("iPhone Duo: the fixups were not compared with Apple's files (XNUHOST_DUO_CACHE, XNUHOST_DUO_COMMCENTER unset)\n"); return; }
  uint8_t *map = NULL;
  if (mapfile) {
    FILE *f = fopen(mapfile, "rb");
    const size_t room = 16 << 20;
    map = malloc(room);
    const size_t n = f ? fread(map, 1, room, f) : 0;
    if (f) fclose(f);
    const char *error = NULL;
    CHECK(n && xh_codemap_load(map, n, &error) == 0 && xh_codemap_mode() == (DEPAC_MAP_X1 | DEPAC_MAP_NO_DEPAC));
  }
  unsigned compared = 0, listed = 0;
  for (unsigned at = 0; at < length; at += (unsigned)strlen(list + at) + 1) {
    duo_fixup f;
    CHECK(duo_parse(list + at, &f));
    char path[1024];
    if (!strcmp(f.file, "VirtualAudio") && !virtualaudio) { printf("iPhone Duo: VirtualAudio not compared (XNUHOST_DUO_VIRTUALAUDIO unset)\n"); continue; }
    if (!strcmp(f.file, "VirtualAudio")) snprintf(path, sizeof path, "%s", virtualaudio);
    else if (!strcmp(f.file, "CommCenter")) snprintf(path, sizeof path, "%s", commcenter);
    else snprintf(path, sizeof path, "%s/%s", cache, f.file);
    FILE *file = fopen(path, "rb");
    uint8_t bytes[16] = { 0 };
    CHECK(file && !fseek(file, (long)f.offset, SEEK_SET) && fread(bytes, 1, f.length, file) == f.length);
    CHECK(!memcmp(bytes, f.original, f.length));
    compared++;
    // the page as the guest gets it: the kernel's fixups first, then the x1 rewrite, with the map looked up under the undo
    for (unsigned size = 4096; file && size <= 16384; size *= 4) {
      static uint32_t original[4096], page[4096];
      const long start = (long)(f.offset & ~(unsigned long)(size - 1));
      memset(original, 0, sizeof original);
      CHECK(!fseek(file, start, SEEK_SET) && fread(original, 1, size, file) == size);
      memcpy(page, original, size);
      uint8_t *p = (uint8_t *)page + (f.offset - (unsigned long)start);
      memcpy(p, f.replacement, f.length);
      const uint16_t *r0 = NULL, *r1 = NULL;
      uint32_t n0 = 0, n1 = 0;
      xh_codemap_set_fixups("", 0);
      const bool was = xh_codemap_lookup(original, size, &r0, &n0);
      xh_codemap_set_fixups(list, length);
      const bool is = xh_codemap_lookup(page, size, &r1, &n1);
      CHECK(was == is && n0 == n1 && r0 == r1);
      listed += is;
      xh_text_fixup_x1 = true;
      xh_text_fixup(page, size);
      xh_text_fixup_x1 = false;
      CHECK(!memcmp(p, f.replacement, f.length));
    }
    if (file) fclose(file);
  }
  xh_codemap_set_fixups("", 0);
  printf("iPhone Duo: %u fixups compared with Apple's files, %u of their pages listed by the code map\n", compared, listed);
  // the map stays loaded: it points into this buffer, which is not freed
}

static void test_duo_fixups(const char *dir)
{
  (void)dir;
  // the key: only the Duo's 24C69
  CHECK(!strcmp(xh_fixup_build("24C69", "iPhone19,4"), XH_BUILD_DUO_24C69) && !strcmp(xh_fixup_build("24C69", "iPhone18,2"), "24C69"));
  CHECK(!strcmp(xh_fixup_build("24C69", ""), "24C69") && !strcmp(xh_fixup_build("24A446", "iPhone19,4"), "24A446") && !xh_fixup_build(NULL, "iPhone19,4"));
  char list[2048];
  CHECK(xh_scale_fixups("24C69", 3, list, 0, sizeof list) == 0 && xh_display_fixups("24C69", list, 0, sizeof list) == 0 &&
        xh_baseband_fixups("24C69", list, 0, sizeof list) == 0 && xh_audio_fixups("24C69", list, 0, sizeof list) == 0 && xh_timebase_fixups("24C69", (xh_timebase){ 5, 4 }, list, 0, sizeof list) == 0);
  // @3x (both panels in full) and @2x (render=fast)
  xh_config c;
  for (unsigned scale = 2; scale <= 3; scale++) {
    const unsigned length = duo_list(list, sizeof list, scale);
    unsigned count = 0;
    for (unsigned at = 0; at < length; at += (unsigned)strlen(list + at) + 1, count++) {
      duo_fixup f;
      CHECK(duo_parse(list + at, &f) && strlen(list + at) < 160);                                    // the kernel's entry
      CHECK(!strcmp(f.file, "CommCenter") || !strcmp(f.file, "VirtualAudio") || !strncmp(f.file, "dyld_shared_cache_arm64e_x1.", 28));
      CHECK((f.offset & 0x3fff) + f.length <= 0x4000 && (f.offset & 0xfff) + f.length <= 0x1000);    // in one page
      // what the kernel writes is what runs: the x1 rewrite (depac off and on) leaves the replacement words as they are
      for (unsigned i = 0; i < f.length; i += 4) {
        uint32_t w;
        memcpy(&w, f.replacement + i, 4);
        CHECK(xh_textfix_word(w, false, false, true) == w && xh_textfix_word(w, false, true, true) == w && x1_classify(w) == X1_NONE);
      }
    }
    CHECK(count == (scale == 3 ? 15 : 19) && strstr(list, scale == 3 ? "dyld_shared_cache_arm64e_x1.01,3f3d6b0,0809c411,68008052"
                                                                      : "dyld_shared_cache_arm64e_x1.01,3f3d6b0,0809c411,48008052"));
    // with the two corecrypto seals the x1 code map adds (up to 112 bytes each) it fits the engine's buffer and the kernel's 32 slots
    CHECK(length + 2 * 112 <= sizeof c.text_fixups && count + 2 <= 32);
    test_duo_files(list, length);
  }
  CHECK(xh_scale_fixups(XH_BUILD_DUO_24C69, 1, list, 0, sizeof list) == 0);
  CHECK(xh_render_fast_foldable("24C69") && !xh_render_fast_foldable("24A446") && !xh_render_fast_foldable("") && !xh_render_fast_foldable(NULL));
  // timebase: the same sixteen words as 24A446's, at the Duo's place
  char a[1024], d[1024];
  unsigned na = xh_timebase_fixups("24A446", (xh_timebase){ 5, 4 }, a, 0, sizeof a), nd = xh_timebase_fixups(XH_BUILD_DUO_24C69, (xh_timebase){ 5, 4 }, d, 0, sizeof d);
  CHECK(na && nd == na + 4 * 3 && !strncmp(d, "dyld_shared_cache_arm64e_x1.42,5df2e40,", 39) && !strcmp(d + 39, a + 36));
  // the options
  xh_config_defaults(&c);
  CHECK(c.chip_id == 0 && c.product_displays == 0 && !*c.build);
  CHECK(xh_config_set(&c, "chip-id", "0x8160") == 0 && c.chip_id == 0x8160 && xh_config_set(&c, "chip-id", "0") != 0 &&
        xh_config_set(&c, "chip-id", "x") != 0 && c.chip_id == 0x8160);
  CHECK(xh_config_set(&c, "product-displays", "cover") == 0 && c.product_displays == 1 && xh_config_set(&c, "product-displays", "both") == 0 &&
        c.product_displays == 2 && xh_config_set(&c, "product-displays", "inner") != 0 && xh_config_set(&c, "product-displays", "off") == 0 && !c.product_displays);
  CHECK(c.hinge_start == 0 && xh_config_set(&c, "hinge-start", "180") == 0 && c.hinge_start == 180 && xh_config_set(&c, "hinge-start", "181") != 0 &&
        xh_config_set(&c, "hinge-start", "-1") != 0 && xh_config_set(&c, "hinge-start", "0") == 0 && !c.hinge_start);
  CHECK(xh_config_set(&c, "build", "24C69") == 0 && !strcmp(c.build, "24C69"));
}

static void test_host_event_states(void)
{
  CHECK(!xs_host_event_has_ack(XS_HOST_PENDING));
  CHECK(xs_host_event_has_ack(XS_HOST_OPS_ACK));
  CHECK(xs_host_event_has_ack(XS_HOST_TRAPPED));
  CHECK(XS_HOST_PENDING != XS_HOST_OPS_ACK && XS_HOST_OPS_ACK != XS_HOST_TRAPPED && XS_HOST_PENDING != XS_HOST_TRAPPED);
  // The stub's wait_for, wake and await and task.c's wait_word wait for "not 0", and the boot stop stores 1.
  CHECK(XS_HOST_PENDING == 0 && XS_HOST_TRAPPED == 1);
}

// xh_divert_frame_at: the frame of a divert sits right below the interrupted sp (no gap), 16-byte aligned, sp unchanged below it.
static void test_divert_frame(void)
{
  const uint64_t size = sizeof(struct xh_frame);
  for (uint64_t sp = 0x3547a79040ull; sp < 0x3547a79040ull + 64; sp += 8) {
    const uint64_t at = xh_divert_frame_at(sp, size);
    CHECK(at % 16 == 0 && at + size + 16 <= sp && sp - (at + size) < 32);  // 16 bytes below sp (corecrypto's ldp [sp, #-16]), aligned
  }
  // The 2026-12-17 stop needed 16,496 bytes of a 16,384-byte stack: a divert must not take more than its frame (the old gap was 256).
  CHECK(0x3547a79030ull - xh_divert_frame_at(0x3547a79030ull, size) < size + 32);
}

// xh_kstack_room: the room above a thread kernel stack's bottom ([A + 0x1000, A + 0x5000) for A 32 KiB aligned).
static void test_kstack_room(void)
{
  uint64_t room = 99;
  const uint64_t a = 0x3547a78000ull;                           // the 2026-12-17 stop: stack [0x3547a79000, 0x3547a7d000)
  CHECK(xh_kstack_room(a + 0x5000, a + 0x5000 - 0x340, &room) && room == 0x4000 - 0x340);   // a divert at the top of the stack
  CHECK(xh_kstack_room(a + 0x1100, a + 0x1100 - 0x340, &room) && room == 0);                // the frame below the bottom: no room
  CHECK(xh_kstack_room(a + 0x1340, a + 0x1000, &room) && room == 0);                        // exactly at the bottom
  CHECK(xh_kstack_room(0x3547a78f90ull, 0x3547a78f90ull - 0x340, &room) == false);           // sp in the guard page (the stop's sp): not a stack
  CHECK(xh_kstack_room(a + 0x6000, a + 0x6000 - 0x340, &room) == false);                    // 32 KiB-offset 0x6000: another kind of stack
  CHECK(xh_kstack_room(a + 0x2000, a + 0x2000 - 0x340, &room) && room == 0x1000 - 0x340);
  CHECK(xh_kstack_room(a + 0x8000 + 0x3000, a + 0x8000 + 0x3000 - 0x340, &room) && room == 0x2000 - 0x340);   // the same layout 32 KiB up
}

// xh_needs_place: the placement epoch is compared whole (an 8-bit one aliased after 256 changes; upstream 06ce786f).
static void test_needs_place(void)
{
  CHECK(xh_needs_place(0, 0, 0, 0));                      // never placed
  CHECK(!xh_needs_place(1, 0, 0, 0));
  CHECK(!xh_needs_place(3, 256, 2, 256));
  CHECK(!xh_needs_place(8, UINT32_MAX, 7, UINT32_MAX));
  CHECK(xh_needs_place(1, 256, 1, 256));                  // another vCPU, same epoch
  CHECK(xh_needs_place(1, 0, 0, 256));                    // 256 steps later: must not alias 0
  CHECK(xh_needs_place(1, 1, 0, 257));
  CHECK(xh_needs_place(4, 17, 3, 17 + 256));
  CHECK(xh_needs_place(4, 17, 3, 17 + 512));
  CHECK(xh_needs_place(4, 0, 3, UINT32_MAX));
}

// The access of a task's fault from Linux's ESR (stub_abi.h xs_fault_access), as XNU's sleh reads a data abort.
static void test_fault_access(void)
{
  const uint64_t dabt = 0x24ull << 26 | 1ull << 25, iabt = 0x20ull << 26 | 1ull << 25;
  const uint64_t wnr = 0x40, cm = 0x100, translation = 0x07, permission = 0x0f, access_flag = 0x0b;
  CHECK(xs_fault_access(dabt | translation, 0x1000, 0x2000) == XH_PROT_READ);                     // ldr
  CHECK(xs_fault_access(dabt | wnr | translation, 0x1000, 0x2000) == XH_PROT_WRITE);             // str, dc zva
  CHECK(xs_fault_access(dabt | wnr | permission, 0x1000, 0x2000) == XH_PROT_WRITE);
  CHECK(xs_fault_access(dabt | wnr | access_flag, 0x1000, 0x2000) == XH_PROT_WRITE);
  // ic ivau / dc cvau on a page the host has not mapped (WebKit's JIT, its read-execute alias): a read
  CHECK(xs_fault_access(dabt | cm | wnr | translation, 0x871514000ull, 0x19de837bcull) == XH_PROT_READ);
  CHECK(xs_fault_access(dabt | cm | wnr | 0x04, 0x871514000ull, 0x19de837bcull) == XH_PROT_READ);   // level 0
  CHECK(xs_fault_access(dabt | cm | wnr | access_flag, 0x1000, 0x2000) == XH_PROT_READ);
  // ... refused by a mapping that is there (dc ivac on a read-only page): a write, the VM gives write or kills
  CHECK(xs_fault_access(dabt | cm | wnr | permission, 0x1000, 0x2000) == XH_PROT_WRITE);
  CHECK(xs_fault_access(dabt | cm | wnr | 0x0d, 0x1000, 0x2000) == XH_PROT_WRITE);               // permission, level 1
  CHECK(xs_fault_access((0x25ull << 26) | cm | wnr | translation, 0x1000, 0x2000) == XH_PROT_READ);
  CHECK(xs_fault_access(iabt | translation, 0x2000, 0x2000) == XH_PROT_EXEC);
  CHECK(xs_fault_access((0x21ull << 26) | permission, 0x2000, 0x2000) == XH_PROT_EXEC);
  CHECK(xs_fault_access(0, 0x2000, 0x2000) == XH_PROT_EXEC);                                       // no ESR, at pc
  CHECK(xs_fault_access(0, 0x1000, 0x2000) == 0);                                                  // no ESR: unknown
}

// ---- configuration ------------------------------------------------------------------------------
static void test_config(const char *dir)
{
  xh_config c;
  bool ok;
  CHECK(xh_parse_size("4G", &ok) == 4ull << 30 && ok);
  CHECK(xh_parse_size("512m", &ok) == 512u << 20 && ok);
  CHECK(xh_parse_size("0x1000", &ok) == 4096 && ok);
  xh_parse_size("12q", &ok);
  CHECK(!ok);
  char image[256], path[300];
  snprintf(image, sizeof image, "%s/image", dir);
  mkdir(image, 0700);
  static const char *const files[] = { "kernel.kc", "os.img", "systemos.img", "data.seed" };
  for (unsigned i = 0; i < 4; i++) { snprintf(path, sizeof path, "%s/%s", image, files[i]); FILE *f = fopen(path, "w"); fputs("x", f); fclose(f); }
  // the OneOS fork's command line (oneos/interface.md, section 4)
  char *argv[] = { "xnuhost", "--session-abi", "1", "--mode", "takeover", "--runtime", "/data/runtime", "--image", image, "--data", (char *)dir, "--session", (char *)dir };
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 13, argv) == 0 && xh_config_finish(&c) == 0);
  CHECK(strstr(c.kernel, "/image/kernel.kc") && c.ndisk == 4 && strstr(c.disk[3].path, "data.seed") && !c.disk[3].writable && !c.disk[0].writable && strstr(c.disk[1].path, "systemos.img"));
  CHECK(c.disk[2].data_store && c.disk[2].writable && strstr(c.disk[2].path, "/data.img") && strstr(c.disk[2].seed, "data.seed"));
  CHECK(c.ncpu >= 1 && c.ncpu <= XH_MAX_CPUS && !strcmp(c.display, "shm") && c.input && c.tasks);
  CHECK(c.bridges == 1 && !strcmp(c.bluetooth, "auto") && !strcmp(c.wifi, "auto"));                       // on in a session; the phone's HAL when it is there
  CHECK(c.unmap_skip == 1);                                                                                                   // unmap-skip is on unless a setting says 0
  CHECK(c.map_defer == 1 && c.map_join == 0 && c.map_trim == 60);                                                             // the queue joins nothing unless map-join=1
  CHECK(!*c.gpu_fence && xh_config_set(&c, "gpu-fence", "timestamp") == 0 && !strcmp(c.gpu_fence, "timestamp") && xh_config_set(&c, "gpu-fence", "sync-file") == 0 && !strcmp(c.gpu_fence, "sync-file")
        && xh_config_set(&c, "gpu-fence", "auto") == 0 && xh_config_set(&c, "gpu-fence", "wait") != 0 && !strcmp(c.gpu_fence, "auto"));
  CHECK(c.touch_sleep && xh_config_set(&c, "touch-sleep", "0") == 0 && !c.touch_sleep && xh_config_set(&c, "touch-sleep", "maybe") != 0);
  {
    xh_config p;
    xh_config_defaults(&p);
    CHECK(p.trackpad == -1 && !p.trackpad_speed && xh_config_set(&p, "asoft-trackpad", "1") == 0 && p.trackpad == 1 && xh_config_set(&p, "asoft-trackpad", "0") == 0 && p.trackpad == 0);
    CHECK(xh_config_set(&p, "asoft-trackpad", "maybe") != 0 && xh_config_set(&p, "asoft-trackpad-speed", "150") == 0 && p.trackpad_speed == 150);
    CHECK(xh_config_set(&p, "asoft-trackpad-speed", "0") != 0 && xh_config_set(&p, "asoft-trackpad-speed", "fast") != 0 && p.trackpad_speed == 150);
  }
  c.touch_sleep = true;
  // the image set's own settings, and what the command line overrides
  snprintf(path, sizeof path, "%s/xnuhost.conf", image);
  FILE *f = fopen(path, "w");
  fputs("# settings of this image\nboot-args=-v debug=0x8\n", f);
  fclose(f);
  char *argv2[] = { "xnuhost", "--image", image, "--cpus", "6", "--ram", "6G", "--set", "display=none", "--no-input" };
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 10, argv2) == 0 && xh_config_finish(&c) == 0);
  CHECK(!strcmp(c.boot_args, "-v debug=0x8") && c.ncpu == 6 && c.ram_bytes == 6ull << 30 && !strcmp(c.display, "none") && !c.input && c.ndisk == 3);
  // the runtime's own xnuhost.conf: boot-args-add after the boot arguments, wherever they came from
  {
    char runtime[256], rconf[300];
    snprintf(runtime, sizeof runtime, "%s/runtime", dir);
    mkdir(runtime, 0700);
    snprintf(rconf, sizeof rconf, "%s/xnuhost.conf", runtime);
    FILE *rf = fopen(rconf, "w");
    fputs("# a diagnosis\nboot-args-add=oneios-sysfail=Preferences oneios-sysfail-enoent=1\n", rf);
    fclose(rf);
    char *argv2b[] = { "xnuhost", "--image", image, "--runtime", runtime };
    xh_config_defaults(&c);
    CHECK(xh_config_args(&c, 5, argv2b) == 0 && xh_config_finish(&c) == 0);
    CHECK(!strcmp(c.boot_args, "-v debug=0x8 oneios-sysfail=Preferences oneios-sysfail-enoent=1"));
    remove(path);                           // no boot-args of the image's: after the built-in ones
    xh_config_defaults(&c);
    CHECK(xh_config_args(&c, 5, argv2b) == 0 && xh_config_finish(&c) == 0);
    CHECK(!strncmp(c.boot_args, "debug=0x14e ", 12) && strstr(c.boot_args, " droidvm-gpu-metal=1 oneios-sysfail=Preferences oneios-sysfail-enoent=1"));
    rf = fopen(path, "w");
    fputs("# settings of this image\nboot-args=-v debug=0x8\n", rf);
    fclose(rf);
    rf = fopen(rconf, "w");
    fputs("boot-args-add=", rf);
    for (unsigned i = 0; i < 500; i++) fputc('x', rf);
    fputs("\nboot-args=", rf);
    for (unsigned i = 0; i < 600; i++) fputc('y', rf);
    fputc('\n', rf);
    fclose(rf);
    xh_config_defaults(&c);
    CHECK(xh_config_args(&c, 5, argv2b) == 0 && xh_config_finish(&c) == -1);      // 1,101 bytes do not fit
    remove(rconf);
  }
  // product-id=HEX (/product product-id): hex pairs, 1 to 32 bytes; empty is none; anything else is refused and changes nothing
  {
    static const uint8_t pid[20] = { 0x19, 0x8f, 0x22, 0x78, 0x00, 0x20, 0xde, 0x24, 0xb0, 0x92,
                                     0xbe, 0xad, 0x66, 0x16, 0xe6, 0xf8, 0x80, 0x85, 0xe3, 0x3c };
    xh_config_defaults(&c);
    CHECK(c.product_id_length == 0);
    CHECK(xh_config_set(&c, "product-id", "198f22780020de24b092bead6616e6f88085e33c") == 0 && c.product_id_length == 20 && !memcmp(c.product_id, pid, 20));
    CHECK(xh_config_set(&c, "product-id", "198F22780020DE24B092BEAD6616E6F88085E33C") == 0 && c.product_id_length == 20 && !memcmp(c.product_id, pid, 20));
    CHECK(xh_config_set(&c, "product-id", "a5") == 0 && c.product_id_length == 1 && c.product_id[0] == 0xa5);
    char hex64[65], hex66[67];
    for (unsigned i = 0; i < 64; i++) hex64[i] = "0123456789abcdef"[i % 16];
    hex64[64] = 0;
    CHECK(xh_config_set(&c, "product-id", hex64) == 0 && c.product_id_length == 32 && c.product_id[0] == 0x01 && c.product_id[31] == 0xef);
    snprintf(hex66, sizeof hex66, "%s00", hex64);
    CHECK(xh_config_set(&c, "product-id", hex66) == -1);                                           // 33 bytes
    CHECK(xh_config_set(&c, "product-id", "198f22780020de24b092bead6616e6f88085e33") == -1);       // half a byte
    CHECK(xh_config_set(&c, "product-id", "zz") == -1 && xh_config_set(&c, "product-id", "0x19") == -1 && xh_config_set(&c, "product-id", "1 8f") == -1);
    CHECK(c.product_id_length == 32 && c.product_id[0] == 0x01 && c.product_id[31] == 0xef);       // the refusals changed nothing
    CHECK(xh_config_set(&c, "product-id", "") == 0 && c.product_id_length == 0);
    // from the runtime's xnuhost.conf, beside serial=, as the package brings it; a bad value there stops the start
    char runtime[256], rconf[300];
    snprintf(runtime, sizeof runtime, "%s/runtime", dir);
    mkdir(runtime, 0700);
    snprintf(rconf, sizeof rconf, "%s/xnuhost.conf", runtime);
    FILE *rf = fopen(rconf, "w");
    fputs("# a diagnosis\nserial=ONEIOSTEST01\nproduct-id=198f22780020de24b092bead6616e6f88085e33c\n", rf);
    fclose(rf);
    char *argv_pid[] = { "xnuhost", "--image", image, "--runtime", runtime };
    xh_config_defaults(&c);
    CHECK(xh_config_args(&c, 5, argv_pid) == 0 && xh_config_finish(&c) == 0 && !strcmp(c.serial, "ONEIOSTEST01") &&
          c.product_id_length == 20 && !memcmp(c.product_id, pid, 20));
    rf = fopen(rconf, "w");
    fputs("product-id=198f22780020de24b092bead6616e6f88085e33cz\n", rf);
    fclose(rf);
    xh_config_defaults(&c);
    CHECK(xh_config_args(&c, 5, argv_pid) == 0 && xh_config_finish(&c) == -1);
    remove(rconf);
  }
  // ram=auto (docs/booter.md 1): min(90% of MemTotal, MemTotal - 1.5 GiB) in 256 MiB steps, at least 1 GiB, at most 64 GiB.
  // 11,746,000 kB stands for a 12 GB phone's MemTotal (about 11.2 GiB; the phone's own number is read at the start).
  const uint64_t G = 1ull << 30, M = 1ull << 20, phone = 11746000ull << 10;
  CHECK(xh_ram_auto(phone, 90, XH_RAM_AUTO_FLOOR) == 9728 * M);               // the floor decides: 9.5 GiB
  CHECK(xh_ram_auto(phone, 50, XH_RAM_AUTO_FLOOR) == 5632 * M);               // the share decides
  CHECK(xh_ram_auto(phone, 90, 4 * G) == 7168 * M);
  CHECK(xh_ram_auto(64 * G, 90, XH_RAM_AUTO_FLOOR) == 58880 * M && xh_ram_auto(128 * G, 90, XH_RAM_AUTO_FLOOR) == XH_RAM_MAX);
  CHECK(xh_ram_auto(2560 * M, 90, XH_RAM_AUTO_FLOOR) == G && xh_ram_auto(2 * G, 90, XH_RAM_AUTO_FLOOR) == 0 && xh_ram_auto(G, 100, 0) == G);
  CHECK(xh_ram_auto(XH_RAM_AUTO_FLOOR, 90, XH_RAM_AUTO_FLOOR) == 0 && xh_ram_auto(0, 90, 0) == 0);
  char meminfo[300], small[300], partial[300];
  snprintf(meminfo, sizeof meminfo, "%s/meminfo", dir);
  snprintf(small, sizeof small, "%s/meminfo-small", dir);
  snprintf(partial, sizeof partial, "%s/meminfo-partial", dir);
  f = fopen(meminfo, "w"); fputs("MemTotal:       11746000 kB\nMemFree:          401234 kB\nMemAvailable:    7340032 kB\nBuffers:            1234 kB\n", f); fclose(f);
  f = fopen(small, "w"); fputs("MemTotal:        2097152 kB\nMemAvailable:    1048576 kB\n", f); fclose(f);
  f = fopen(partial, "w"); fputs("MemTotal:        2097152 kB\nMemFree:          1048576 kB\n", f); fclose(f);
  uint64_t total = 0, available = 0;
  CHECK(xh_meminfo(meminfo, &total, &available) == 0 && total == phone && available == 7ull * G);
  CHECK(xh_meminfo(partial, &total, &available) == -1 && xh_meminfo("/nonexistent/meminfo", &total, &available) == -1);
  uint64_t value = 0;
  CHECK(xh_meminfo_value(meminfo, "MemFree", &value) == 0 && value == 401234ull << 10);
  CHECK(xh_meminfo_value(meminfo, "Buffers", &value) == 0 && value == 1234ull << 10);
  CHECK(xh_meminfo_value(meminfo, "Mem", &value) == -1 && xh_meminfo_value(meminfo, "SwapTotal", &value) == -1);
  CHECK(xh_meminfo_value("/nonexistent/meminfo", "MemFree", &value) == -1);
  char set_meminfo[340], set_small[340], set_none[340];
  snprintf(set_meminfo, sizeof set_meminfo, "ram-meminfo=%s", meminfo);
  snprintf(set_small, sizeof set_small, "ram-meminfo=%s", small);
  snprintf(set_none, sizeof set_none, "ram-meminfo=%s/none", dir);
  char *ram1[] = { "xnuhost", "--image", image, "--set", set_meminfo };
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 5, ram1) == 0 && xh_config_finish(&c) == 0 && c.ram_bytes == 9728 * M && c.ram_auto_total == phone &&
        c.ram_auto_available == 7ull * G && c.ram_percent == 90 && c.ram_host_floor == (int64_t)XH_RAM_AUTO_FLOOR && c.host_mem_log == 30);
  char *ram2[] = { "xnuhost", "--image", image, "--set", set_meminfo, "--set", "ram-percent=50", "--set", "host-mem-log=0" };
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 9, ram2) == 0 && xh_config_finish(&c) == 0 && c.ram_bytes == 5632 * M && c.host_mem_log == 0);
  char *ram3[] = { "xnuhost", "--image", image, "--set", set_meminfo, "--set", "ram-host-floor=4G" };
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 7, ram3) == 0 && xh_config_finish(&c) == 0 && c.ram_bytes == 7168 * M);
  char *ram4[] = { "xnuhost", "--image", image, "--set", set_small };          // a host too small for auto: say so, start nothing
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 5, ram4) == 0 && xh_config_finish(&c) == -1);
  char *ram5[] = { "xnuhost", "--image", image, "--set", set_none };           // no meminfo: the old 4 GiB
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 5, ram5) == 0 && xh_config_finish(&c) == 0 && c.ram_bytes == 4 * G && c.ram_auto_total == 0);
  char *ram6[] = { "xnuhost", "--image", image, "--set", set_small, "--ram", "1536M" };   // a size given: no auto
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 7, ram6) == 0 && xh_config_finish(&c) == 0 && c.ram_bytes == 1536 * M && c.ram_auto_total == 0);
  xh_config_defaults(&c);
  CHECK(xh_config_set(&c, "ram-percent", "5") != 0 && xh_config_set(&c, "ram-percent", "101") != 0 && xh_config_set(&c, "ram", "0") != 0 &&
        xh_config_set(&c, "ram", "lots") != 0 && xh_config_set(&c, "ram-host-floor", "x") != 0 && xh_config_set(&c, "host-mem-log", "-1") != 0);
  char *ram7[] = { "xnuhost", "--image", image, "--ram", "65G" };
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 5, ram7) == 0 && xh_config_finish(&c) == -1);
  // The image set's xnuhost.conf: its ram= and ram-percent= apply when the command line has none; --ram auto wins over it.
  f = fopen(path, "w");
  fprintf(f, "boot-args=-v debug=0x8\nram=3G\nram-percent=80\n%s\n", set_meminfo);
  fclose(f);
  char *ram8[] = { "xnuhost", "--image", image };
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 3, ram8) == 0 && xh_config_finish(&c) == 0 && c.ram_bytes == 3 * G && c.ram_percent == 80);
  char *ram9[] = { "xnuhost", "--image", image, "--ram", "auto" };
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 5, ram9) == 0 && xh_config_finish(&c) == 0 && c.ram_bytes == 8960 * M && c.ram_auto_total == phone);   // 80% of 11.2 GiB
  f = fopen(path, "w");
  fputs("# settings of this image\nboot-args=-v debug=0x8\n", f);
  fclose(f);
  char *argv3[] = { "xnuhost", "--image", image, "--mode", "bench", "--bluetooth", "hidl" };
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 7, argv3) == 0 && xh_config_finish(&c) == 0 && c.bridges == 0 && !strcmp(c.bluetooth, "hidl"));
  char *argv4[] = { "xnuhost", "--image", image, "--set", "bluetooth=virtual" };
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 5, argv4) == 0 && xh_config_finish(&c) == 0 && !strcmp(c.bluetooth, "virtual"));
  char *argv4b[] = { "xnuhost", "--image", image, "--mode", "bench", "--set", "bluetooth=sim" };   // the PC's stand-in
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 7, argv4b) == 0 && xh_config_finish(&c) == 0 && c.bridges == 0 && !strcmp(c.bluetooth, "sim"));
  // bluetooth= in the image set's xnuhost.conf applies when the command line has none (run B of the macOS set: it was ignored)
  f = fopen(path, "w");
  fputs("boot-args=-v debug=0x8\nbluetooth=aidl\n", f);
  fclose(f);
  char *argv4c[] = { "xnuhost", "--image", image, "--mode", "bench" };
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 5, argv4c) == 0 && xh_config_finish(&c) == 0 && !strcmp(c.bluetooth, "aidl"));
  char *argv4d[] = { "xnuhost", "--image", image, "--mode", "bench", "--bluetooth", "hidl" };   // the command line wins
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 7, argv4d) == 0 && xh_config_finish(&c) == 0 && !strcmp(c.bluetooth, "hidl"));
  // keyboard=1, mouse=1 and display2= in the image set's conf (a root start's command line names none of them)
  f = fopen(path, "w");
  fputs("boot-args=-v debug=0x8\nkeyboard=1\nmouse=1\ndisplay2=1280x720\n", f);
  fclose(f);
  char *argv4e[] = { "xnuhost", "--image", image, "--mode", "bench" };
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 5, argv4e) == 0 && xh_config_finish(&c) == 0 && c.keyboard && c.mouse && !strcmp(c.display2, "1280x720"));
  char *argv4f[] = { "xnuhost", "--image", image, "--mode", "bench", "--set", "display2=off" };   // the command line wins
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 7, argv4f) == 0 && xh_config_finish(&c) == 0 && !strcmp(c.display2, "off"));
  // asoft-mac-model= and asoft-mac-chip= in the image set's conf (the phone run of 2026-12-12 dropped the model: not merged)
  f = fopen(path, "w");
  fputs("boot-args=-v debug=0x8\nasoft-mac-model=MacBookAir10,1\nasoft-mac-chip=Test Chip\n", f);
  fclose(f);
  char *argv4g[] = { "xnuhost", "--image", image, "--mode", "bench" };
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 5, argv4g) == 0 && xh_config_finish(&c) == 0 && !strcmp(c.mac_model, "MacBookAir10,1") && !strcmp(c.mac_chip, "Test Chip"));
  char *argv4h[] = { "xnuhost", "--image", image, "--mode", "bench", "--set", "asoft-mac-chip=Other" };   // the command line wins
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 7, argv4h) == 0 && xh_config_finish(&c) == 0 && !strcmp(c.mac_chip, "Other") && !strcmp(c.mac_model, "MacBookAir10,1"));
  f = fopen(path, "w");
  fputs("# settings of this image\nboot-args=-v debug=0x8\n", f);
  fclose(f);
  char *argv5[] = { "xnuhost", "--image", image, "--set", "wifi=off" };
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 5, argv5) == 0 && xh_config_finish(&c) == 0 && !strcmp(c.wifi, "off"));
  char *argv6[] = { "xnuhost", "--image", image, "--set", "wifi=sim" };
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 5, argv6) == 0 && xh_config_finish(&c) == 0 && !strcmp(c.wifi, "sim"));
  char *argv7[] = { "xnuhost", "--image", image, "--mode", "bench", "--set", "baseband=sim", "--set", "baseband-trace=/tmp/bb.trace" };
  xh_config_defaults(&c);
  CHECK(!strcmp(c.baseband, "off") && !*c.baseband_trace);                   // off unless asked for
  CHECK(xh_config_args(&c, 9, argv7) == 0 && xh_config_finish(&c) == 0 && !strcmp(c.baseband, "sim") && !strcmp(c.baseband_trace, "/tmp/bb.trace"));
  char *argv8[] = { "xnuhost", "--image", image, "--set", "baseband=auto" };
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 5, argv8) == 0 && xh_config_finish(&c) == 0 && !strcmp(c.baseband, "auto"));
  char *bad_bb[] = { "xnuhost", "--image", image, "--set", "baseband=on" };
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 5, bad_bb) == -1);
  char *bad_wifi[] = { "xnuhost", "--image", image, "--set", "wifi=nat" };
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 5, bad_wifi) == -1);
  char *bad0[] = { "xnuhost", "--image", image, "--bluetooth", "usb" };
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 5, bad0) == -1);
  char *bad1[] = { "xnuhost", "--image", image, "--session-abi", "2" };
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 5, bad1) == 0 && xh_config_finish(&c) == -1);
  char *bad2[] = { "xnuhost", "--image", image, "--cpus", "9" };
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 5, bad2) == -1);
  // The display's mode: the panel's native (largest) mode, not the one One UI runs; overrides; the defaults.
  static const xh_panel_mode modes[] = { { 1080, 2340, 120 }, { 1440, 3120, 60 }, { 1440, 3120, 120 }, { 720, 1560, 120 }, { 1440, 3120, 24 }, { 0, 0, 120 } };
  xh_panel_mode native = { 0, 0, 0 }, mode;
  CHECK(xh_panel_native(modes, 6, &native) && native.width == 1440 && native.height == 3120 && native.hz == 120);
  CHECK(xh_panel_native(modes, 1, &native) && native.width == 1080 && native.height == 2340);       // an FHD+ panel is its own native
  CHECK(!xh_panel_native(modes + 5, 1, &native) && !xh_panel_native(modes, 0, &native));
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 7, argv3) == 0 && xh_config_finish(&c) == 0 && c.scale == 3 && c.hz == 0 && c.scale_fixup == 1);
  mode = xh_display_mode(&c, NULL);
  CHECK(mode.width == 1440 && mode.height == 3120 && mode.hz == 120);                                // nothing readable: the S24 Ultra's
  native = (xh_panel_mode){ 1260, 2800, 144 };
  mode = xh_display_mode(&c, &native);
  CHECK(mode.width == 1260 && mode.height == 2800 && mode.hz == 144);                                // another panel: its own
  native.hz = 0;
  CHECK(xh_display_mode(&c, &native).hz == 120);                                                     // a mode without a rate
  // rotate=: 0, 90, 180, 270 only (unset is 0); a quarter turn lays the panel's mode across: 1440x3120 gives 3120x1440
  CHECK(c.rotate == 0);
  CHECK(xh_config_set(&c, "rotate", "45") == -1 && xh_config_set(&c, "rotate", "360") == -1 && xh_config_set(&c, "rotate", "-90") == -1);
  CHECK(xh_config_set(&c, "rotate", "90") == 0 && c.rotate == 90);
  native = (xh_panel_mode){ 1440, 3120, 120 };
  mode = xh_display_mode(&c, &native);
  CHECK(mode.width == 3120 && mode.height == 1440 && mode.hz == 120);
  mode = xh_display_mode(&c, NULL);
  CHECK(mode.width == 3120 && mode.height == 1440);                                                  // the fallback panel too
  CHECK(xh_config_set(&c, "rotate", "180") == 0 && xh_display_mode(&c, &native).width == 1440);      // a half turn: as it is
  c.rotate = 0;
  char *mode1[] = { "xnuhost", "--image", image, "--width", "1320", "--height", "2868", "--hz", "60", "--scale", "2", "--set", "scale-fixup=0" };
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 13, mode1) == 0 && xh_config_finish(&c) == 0 && c.scale == 2 && c.hz == 60 && c.scale_fixup == 0);
  native = (xh_panel_mode){ 1440, 3120, 120 };
  mode = xh_display_mode(&c, &native);
  CHECK(mode.width == 1320 && mode.height == 2868 && mode.hz == 60);
  // render=fast: unset is full; full and fast only; two thirds at @2x where a @3x frame has thirds, else as it is
  CHECK(c.render_fast == 0);
  // touch-boost: unset is 60 (% of each cluster's top as its lowest clock while touched); 0 is off; 0..100 only
  CHECK(c.touch_boost == 60);
  char boost1[] = "touch-boost=0";
  char *boost_args[] = { "xnuhost", "--image", image, "--set", boost1 };
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 5, boost_args) == 0 && xh_config_finish(&c) == 0 && c.touch_boost == 0);
  char boost2[] = "touch-boost=101";
  char *boost_bad[] = { "xnuhost", "--image", image, "--set", boost2 };
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 5, boost_bad) == -1);
  xh_config_defaults(&c);
  char *fast1[] = { "xnuhost", "--image", image, "--render", "fast" };
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 5, fast1) == 0 && xh_config_finish(&c) == 0 && c.render_fast == 1 && c.scale == 3);
  char *fast2[] = { "xnuhost", "--image", image, "--set", "render=full" };
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 5, fast2) == 0 && xh_config_finish(&c) == 0 && c.render_fast == 0);
  char *fast3[] = { "xnuhost", "--image", image, "--set", "render=half" };
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 5, fast3) == -1);
  unsigned fast_scale = 3;
  mode = (xh_panel_mode){ 1440, 3120, 120 };
  CHECK(xh_render_fast(&mode, &fast_scale) && mode.width == 960 && mode.height == 2080 && mode.hz == 120 && fast_scale == 2);
  CHECK(!xh_render_fast(&mode, &fast_scale) && mode.width == 960 && mode.height == 2080 && fast_scale == 2);   // @2x already
  fast_scale = 3;
  mode = (xh_panel_mode){ 1260, 2800, 144 };
  CHECK(!xh_render_fast(&mode, &fast_scale) && mode.width == 1260 && mode.height == 2800 && fast_scale == 3);
  mode = (xh_panel_mode){ 0, 0, 120 };
  CHECK(!xh_render_fast(&mode, &fast_scale) && fast_scale == 3);
  // the connector of the panel: not the Virtual (writeback, 5120x2560) ones of the S24 Ultra, not DisplayPort
  CHECK(xh_panel_connector(16) && xh_panel_connector(14) && !xh_panel_connector(15) && !xh_panel_connector(10) && !xh_panel_connector(11));
  // the helper's report of the panel, and the mode it gives a guest with nothing configured
  struct { char magic[4]; uint32_t a, b, c, d; } report = { { 'X', 'H', 'D', 'P' }, 1440, 3120, 120, 0 };
  native = (xh_panel_mode){ 0, 0, 0 };
  CHECK(xh_panel_report(&report, sizeof report, &native) && native.width == 1440 && native.height == 3120 && native.hz == 120);
  CHECK(!xh_panel_report(&report, sizeof report - 1, &native));
  report.a = 0;
  CHECK(!xh_panel_report(&report, sizeof report, &native));
  report.a = 16385;
  CHECK(!xh_panel_report(&report, sizeof report, &native));
  report.a = 1440; report.magic[3] = 'Q';
  CHECK(!xh_panel_report(&report, sizeof report, &native));
  // the helper's report of a monitor ("XHDE", straight behind the panel's) and the second display's frame
  struct { char magic[4]; uint32_t a, b, c, d; } monitor_msg = { { 'X', 'H', 'D', 'E' }, 1920, 1080, 60, 0 };
  xh_panel_mode monitor = { 0, 0, 0 }, second = { 0, 0, 0 };
  CHECK(xh_monitor_report(&monitor_msg, sizeof monitor_msg, &monitor) && monitor.width == 1920 && monitor.height == 1080 && monitor.hz == 60);
  CHECK(!xh_monitor_report(&monitor_msg, sizeof monitor_msg - 1, &monitor));
  monitor_msg.magic[3] = 'P';                                       // the panel's report is not a monitor's
  CHECK(!xh_monitor_report(&monitor_msg, sizeof monitor_msg, &monitor));
  monitor_msg.magic[3] = 'E'; monitor_msg.b = 0;
  CHECK(!xh_monitor_report(&monitor_msg, sizeof monitor_msg, &monitor));
  monitor_msg.b = 16385;
  CHECK(!xh_monitor_report(&monitor_msg, sizeof monitor_msg, &monitor));
  // display2: auto (the default) takes the reported monitor, 1920x1080 without (not connected until one comes); off never; WxH always
  xh_config c2;
  xh_config_defaults(&c2);
  CHECK(!strcmp(c2.display2, "auto"));
  monitor = (xh_panel_mode){ 1920, 1080, 60 };
  CHECK(xh_display2_choose(&c2, &monitor, &second) && second.width == 1920 && second.height == 1080 && second.hz == 60);
  CHECK(xh_display2_choose(&c2, NULL, &second) && second.width == 1920 && second.height == 1080 && second.hz == 60);   // none yet: there all the same
  monitor = (xh_panel_mode){ 2560, 1440, 144 };                      // 3.7 million pixels: as it is
  CHECK(xh_display2_choose(&c2, &monitor, &second) && second.width == 2560 && second.height == 1440 && second.hz == 144);
  monitor = (xh_panel_mode){ 3840, 2160, 60 };                       // 4K: 1920x1080 (the helper's layer scales it up)
  CHECK(xh_display2_choose(&c2, &monitor, &second) && second.width == 1920 && second.height == 1080);
  monitor = (xh_panel_mode){ 3440, 1440, 100 };                      // ultrawide: halved, kept even
  CHECK(xh_display2_choose(&c2, &monitor, &second) && second.width == 1720 && second.height == 720 && second.hz == 100);
  monitor = (xh_panel_mode){ 1366, 768, 0 };                         // a rate the helper did not know: 60
  CHECK(xh_display2_choose(&c2, &monitor, &second) && second.width == 1366 && second.height == 768 && second.hz == 60);
  CHECK(xh_config_set(&c2, "display2", "off") == 0 && !xh_display2_choose(&c2, &monitor, &second));
  CHECK(xh_config_set(&c2, "display2", "1280x720") == 0 && xh_display2_choose(&c2, NULL, &second) && second.width == 1280 && second.height == 720 && second.hz == 60);
  CHECK(xh_display2_choose(&c2, &monitor, &second) && second.width == 1280 && second.height == 720);   // a given size wins over the monitor's
  CHECK(xh_config_set(&c2, "display2", "100x100") == -1 && xh_config_set(&c2, "display2", "1280") == -1 && xh_config_set(&c2, "display2", "1280x720x") == -1 &&
        xh_config_set(&c2, "display2", "on") == -1 && !strcmp(c2.display2, "1280x720"));
  // the display driver's switches on the kernel's command line: added once, a given value stays
  char args[128] = "-v debug=0x8";
  CHECK(xh_display_boot_args(args, sizeof args, 3, 120) == 0 && !strcmp(args, "-v debug=0x8 offline-legacy-unit-scale=3 sheng-vsync=120"));
  CHECK(xh_display_boot_args(args, sizeof args, 2, 60) == 0 && !strcmp(args, "-v debug=0x8 offline-legacy-unit-scale=3 sheng-vsync=120"));
  strcpy(args, "sheng-vsync=90 not-sheng-vsync=1");
  CHECK(xh_display_boot_args(args, sizeof args, 2, 120) == 0 && !strcmp(args, "sheng-vsync=90 not-sheng-vsync=1 offline-legacy-unit-scale=2"));
  args[0] = 0;
  CHECK(xh_display_boot_args(args, sizeof args, 2, 120) == 0 && !strcmp(args, "offline-legacy-unit-scale=2 sheng-vsync=120"));
  CHECK(xh_display_boot_args(args, 44, 2, 120) == 0);
  args[0] = 0;
  CHECK(xh_display_boot_args(args, 40, 2, 120) == -1);
  // the panel's density: nothing without it, once with it, a given value stays, no room leaves the line as it was
  char ppi_args[64] = "-v debug=0x8";
  CHECK(xh_display_ppi_boot_args(ppi_args, sizeof ppi_args, 0) == 0 && !strcmp(ppi_args, "-v debug=0x8"));
  CHECK(xh_display_ppi_boot_args(ppi_args, sizeof ppi_args, 326) == 0 && !strcmp(ppi_args, "-v debug=0x8 asoft-display-ppi=326"));
  CHECK(xh_display_ppi_boot_args(ppi_args, sizeof ppi_args, 250) == 0 && !strcmp(ppi_args, "-v debug=0x8 asoft-display-ppi=326"));
  ppi_args[0] = 0;
  CHECK(xh_display_ppi_boot_args(ppi_args, sizeof ppi_args, 326) == 0 && !strcmp(ppi_args, "asoft-display-ppi=326"));
  strcpy(ppi_args, "x-asoft-display-ppi=5 -v");
  CHECK(xh_display_ppi_boot_args(ppi_args, sizeof ppi_args, 326) == 0 && !strcmp(ppi_args, "x-asoft-display-ppi=5 -v asoft-display-ppi=326"));
  strcpy(ppi_args, "-v");
  CHECK(xh_display_ppi_boot_args(ppi_args, 24, 326) == -1 && !strcmp(ppi_args, "-v"));
  CHECK(xh_display_ppi_boot_args(ppi_args, 25, 326) == 0 && !strcmp(ppi_args, "-v asoft-display-ppi=326"));
  // asoft-gpu=remote's half-float switches (encoded frames): each added once, a given value stays
  strcpy(args, "-v");
  CHECK(xh_half2d_boot_args(args, sizeof args) == 0 && !strcmp(args, "-v asoft-half-2d=1 sheng-fb-half=2"));
  CHECK(xh_half2d_boot_args(args, sizeof args) == 0 && !strcmp(args, "-v asoft-half-2d=1 sheng-fb-half=2"));
  strcpy(args, "asoft-half-2d=0");
  CHECK(xh_half2d_boot_args(args, sizeof args) == 0 && !strcmp(args, "asoft-half-2d=0 sheng-fb-half=2"));
  strcpy(args, "sheng-fb-half=1");
  CHECK(xh_half2d_boot_args(args, sizeof args) == 0 && !strcmp(args, "sheng-fb-half=1 asoft-half-2d=1"));
  args[0] = 0;
  CHECK(xh_half2d_boot_args(args, 32) == 0 && !strcmp(args, "asoft-half-2d=1 sheng-fb-half=2"));
  args[0] = 0;
  CHECK(xh_half2d_boot_args(args, 31) == -1 && !args[0]);
  strcpy(args, "-v");
  CHECK(xh_half2d_boot_args(args, 20) == -1 && !strcmp(args, "-v"));
  // the camera's: a new list, an extended one, once only, and unchanged without room
  {
    char cam[96] = "-v";
    CHECK(xh_camera_boot_args(cam, sizeof cam) == 0 && !strcmp(cam, "-v owner-hide-vmm=cameracaptured"));
    CHECK(xh_camera_boot_args(cam, sizeof cam) == 0 && !strcmp(cam, "-v owner-hide-vmm=cameracaptured"));
    strcpy(cam, "owner-hide-vmm=CommCenter -v");
    CHECK(xh_camera_boot_args(cam, sizeof cam) == 0 && !strcmp(cam, "owner-hide-vmm=CommCenter,cameracaptured -v"));
    strcpy(cam, "-v");
    CHECK(xh_camera_boot_args(cam, 12) == -1 && !strcmp(cam, "-v"));
  }
  // the baseband's switches: CommCenter's owner-hide-vmm, Messages' daemons (imagent, StatusKitAgent, cmfsyncagent, carkitd)
  // enabled with the modem, disabled without
  char line[320];
  snprintf(line, sizeof line, "-v debug=0x8");
  CHECK(xh_baseband_boot_args(line, sizeof line, true) == 0 &&
        !strcmp(line, "-v debug=0x8 owner-hide-vmm=CommCenter,CommCenterMobile,CommCenterRootHe,abm-helper"
                      " oneios-enable-jobs=com.apple.analyticsd,com.apple.imagent,com.apple.StatusKitAgent,"
                      "com.apple.cmfsyncagent,com.apple.carkitd"));                                           // the kernel's default stays
  CHECK(xh_baseband_boot_args(line, sizeof line, true) == 0 &&
        !strcmp(line, "-v debug=0x8 owner-hide-vmm=CommCenter,CommCenterMobile,CommCenterRootHe,abm-helper"
                      " oneios-enable-jobs=com.apple.analyticsd,com.apple.imagent,com.apple.StatusKitAgent,"
                      "com.apple.cmfsyncagent,com.apple.carkitd"));                                           // twice = once
  snprintf(line, sizeof line, "owner-hide-vmm=audiomxd,com.apple.WebKit.GPU -v oneios-enable-jobs=com.apple.x");
  CHECK(xh_baseband_boot_args(line, sizeof line, true) == 0 &&
        !strcmp(line, "owner-hide-vmm=audiomxd,com.apple.WebKit.GPU,CommCenter,CommCenterMobile,CommCenterRootHe,abm-helper -v"
                      " oneios-enable-jobs=com.apple.x,com.apple.imagent,com.apple.StatusKitAgent,com.apple.cmfsyncagent,com.apple.carkitd"));  // a given list is the list
  snprintf(line, sizeof line, "oneios-enable-jobs=com.apple.StatusKitAgent -v");
  CHECK(xh_baseband_boot_args(line, sizeof line, true) == 0 &&
        !strcmp(line, "oneios-enable-jobs=com.apple.StatusKitAgent,com.apple.imagent,com.apple.cmfsyncagent,com.apple.carkitd -v"
                      " owner-hide-vmm=CommCenter,CommCenterMobile,CommCenterRootHe,abm-helper"));        // only the missing one is added
  snprintf(line, sizeof line, "oneios-enable-jobs=- -v");
  CHECK(xh_baseband_boot_args(line, sizeof line, true) == 0 &&
        !strcmp(line, "oneios-enable-jobs=com.apple.imagent,com.apple.StatusKitAgent,com.apple.cmfsyncagent,com.apple.carkitd -v"
                      " owner-hide-vmm=CommCenter,CommCenterMobile,CommCenterRootHe,abm-helper"));
  snprintf(line, sizeof line, "x-owner-hide-vmm=a oneios-enable-jobs=com.apple.imagentx,com.apple.imagent,com.apple.StatusKitAgent,com.apple.cmfsyncagent,com.apple.carkitd");
  CHECK(xh_baseband_boot_args(line, sizeof line, true) == 0 && strstr(line, " owner-hide-vmm=CommCenter") &&   // another key is not the list
        strstr(line, "oneios-enable-jobs=com.apple.imagentx,com.apple.imagent,com.apple.StatusKitAgent,com.apple.cmfsyncagent,com.apple.carkitd ") &&  // whole names only
        !strstr(line, "carkitd,com.apple"));
  snprintf(line, sizeof line, "-v debug=0x8");
  CHECK(xh_baseband_boot_args(line, sizeof line, false) == 0 &&
        !strcmp(line, "-v debug=0x8 oneios-disable-jobs=com.apple.accessibility.axassetsd,com.apple.imagent,com.apple.StatusKitAgent,com.apple.cmfsyncagent,com.apple.carkitd"));
  snprintf(line, sizeof line, "oneios-disable-jobs=com.apple.carkitd,com.apple.StatusKitAgent,a,com.apple.imagent -v");
  CHECK(xh_baseband_boot_args(line, sizeof line, false) == 0 &&
        !strcmp(line, "oneios-disable-jobs=com.apple.carkitd,com.apple.StatusKitAgent,a,com.apple.imagent,com.apple.cmfsyncagent -v"));
  CHECK(xh_baseband_boot_args(line, sizeof line, false) == 0 &&                                    // all there: unchanged
        !strcmp(line, "oneios-disable-jobs=com.apple.carkitd,com.apple.StatusKitAgent,a,com.apple.imagent,com.apple.cmfsyncagent -v"));
  snprintf(line, sizeof line, "-v");
  CHECK(xh_baseband_boot_args(line, 40, true) == -1 && !strcmp(line, "-v"));                         // no room: unchanged
  snprintf(line, sizeof line, "-v");
  CHECK(xh_baseband_boot_args(line, 100, true) == -1 && !strcmp(line, "-v"));                        // room for one of the two: unchanged
  CHECK(xh_baseband_boot_args(line, 40, false) == -1 && !strcmp(line, "-v"));
  // the scale in the image set (the userland hook's file), under the command line's
  char overlay[400];
  snprintf(overlay, sizeof overlay, "%s/overlay", image); mkdir(overlay, 0700);
  snprintf(overlay, sizeof overlay, "%s/overlay/userland", image); mkdir(overlay, 0700);
  snprintf(overlay, sizeof overlay, "%s/overlay/userland/xnuhost.conf", image);
  f = fopen(overlay, "w");
  fputs("scale=2\nwidth=1440\nheight=3120\nhz=120\n", f);
  fclose(f);
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 7, argv3) == 0 && xh_config_finish(&c) == 0 && c.scale == 2);
  CHECK(c.width == 1440 && c.height == 3120 && c.hz == 120);                                         // the image's mode, over any panel
  native = (xh_panel_mode){ 5120, 2560, 60 };
  mode = xh_display_mode(&c, &native);
  CHECK(mode.width == 1440 && mode.height == 3120 && mode.hz == 120);
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 13, mode1) == 0 && xh_config_finish(&c) == 0 && c.width == 1320 && c.hz == 60); // the command line's wins
  char *scale3[] = { "xnuhost", "--image", image, "--set", "scale=3", "--text-fixup", "file.01,10,aa,bb" };
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 7, scale3) == 0 && xh_config_finish(&c) == 0 && c.scale == 3 && c.text_fixups_length == 17);
  // the fixups of QuartzCore's preferred scale: for @3x on the build they were read in, after the configured ones
  unsigned length = xh_scale_fixups("24A446", 3, c.text_fixups, c.text_fixups_length, sizeof c.text_fixups);
  CHECK(length == 17 + 54 + 70 && !strcmp(c.text_fixups, "file.01,10,aa,bb") && !strcmp(c.text_fixups + 17, "dyld_shared_cache_arm64e.01,40b17a8,49008052,69008052"));
  CHECK(strstr(c.text_fixups + 17 + 54, ",40b17bc,280080520895889a,680080521f2003d5") && c.text_fixups[length - 1] == 0);
  CHECK(xh_scale_fixups("24A446", 2, c.text_fixups, 17, sizeof c.text_fixups) == 17);                // @2x is QuartzCore's own answer
  CHECK(xh_scale_fixups("24A447", 3, c.text_fixups, 17, sizeof c.text_fixups) == 17 && xh_scale_fixups(NULL, 3, c.text_fixups, 17, sizeof c.text_fixups) == 17);
  // CADisplay's wait for the render server: 30 s, and every answer asked again; two fixups, both or none, build 24A446 only
  length = xh_display_fixups("24A446", c.text_fixups, 17, sizeof c.text_fixups);
  CHECK(length == 17 + 2 * 54 && !strcmp(c.text_fixups + 17, "dyld_shared_cache_arm64e.01,40ea868,0090621e,00d0671e") &&
        !strcmp(c.text_fixups + 17 + 54, "dyld_shared_cache_arm64e.01,40ea90c,332d0035,13feff35") && c.text_fixups[length - 1] == 0);
  CHECK(xh_display_fixups("24A446", c.text_fixups, 17, 17 + 100) == 17 && xh_display_fixups("24A447", c.text_fixups, 17, sizeof c.text_fixups) == 17 &&
        xh_display_fixups(NULL, c.text_fixups, 17, sizeof c.text_fixups) == 17);
  // the baseband's: ABM's fake boot and "no provisioning profiles", both or none, after what is there
  length = xh_baseband_fixups("24A446", c.text_fixups, 17, sizeof c.text_fixups);
  CHECK(length == 17 + 2 * 70 + 35 && strstr(c.text_fixups + 17, ",4fb23f0,28f60cf008211f91,00008052c0035fd6") &&
        strstr(c.text_fixups + 17 + 70, ",4fc4e68,084801511f210271,00008052c0035fd6") &&
        strstr(c.text_fixups + 17 + 140, "CommCenter,93520,00684c39,20008052") && c.text_fixups[length - 1] == 0);
  CHECK(xh_baseband_fixups("24A446", c.text_fixups, 17, 17 + 100) == 17 && xh_baseband_fixups("24A447", c.text_fixups, 17, sizeof c.text_fixups) == 17 &&
        xh_baseband_fixups(NULL, c.text_fixups, 17, sizeof c.text_fixups) == 17);
  // the guest's timebase: the kernel's ratio for Apple's 24 MHz over a host counter, and its arithmetic
  xh_timebase tb;
  CHECK(xh_timebase_scale(19200000, 24000000, &tb) && tb.num == 5 && tb.den == 4);                   // Qualcomm
  CHECK(xh_timebase_scale(26000000, 24000000, &tb) && tb.num == 12 && tb.den == 13);                 // Exynos
  CHECK(xh_timebase_scale(1000000000, 24000000, &tb) && tb.num == 3 && tb.den == 125);               // Armv8.6
  CHECK(!xh_timebase_scale(24000000, 24000000, &tb) && tb.num == 1 && tb.den == 1);
  CHECK(!xh_timebase_scale(0, 24000000, &tb) && !xh_timebase_scale(19200000, 0, &tb));
  CHECK(!xh_timebase_scale(19200001, 24000000, &tb) && tb.num == 1 && tb.den == 1);                  // no ratio of two 16-bit numbers
  tb = (xh_timebase){ 5, 4 };
  CHECK(xh_timebase_ticks(tb, 0) == 0 && xh_timebase_ticks(tb, 3) == 3 && xh_timebase_ticks(tb, 4) == 5 && xh_timebase_ticks(tb, 19200000) == 24000000);
  CHECK(xh_timebase_ticks(tb, 3076751618290ull) == 3845939522862ull && xh_timebase_ticks((xh_timebase){ 1, 1 }, 12345) == 12345);
  CHECK(xh_timebase_ticks((xh_timebase){ 3, 125 }, 0xffffffffffffffffull) == 0xffffffffffffffffull / 125 * 3 + 0xffffffffffffffffull % 125 * 3 / 125);
  // its boot argument: added once, a given one stays and is what counts
  snprintf(args, sizeof args, "-v");
  CHECK(xh_timebase_given(args) == 0 && xh_timebase_boot_args(args, sizeof args, 24000000) == 0 && !strcmp(args, "-v droidvm-timebase-hz=24000000"));
  CHECK(xh_timebase_given(args) == 24000000 && xh_timebase_boot_args(args, sizeof args, 19200000) == 0 && !strcmp(args, "-v droidvm-timebase-hz=24000000"));
  snprintf(args, sizeof args, "x-droidvm-timebase-hz=5 -v");
  CHECK(xh_timebase_given(args) == 0);                                                                // another key
  snprintf(args, 20, "-v");
  CHECK(xh_timebase_boot_args(args, 20, 24000000) == -1);                                             // no room
  // macOS 26B131 (CoreAudio's 24 MHz): its kernel's own name for the argument, and the same words in subcache 01 at 0x14809c
  CHECK(xh_timebase_macos_args(args, 20, 24000000) == -1 && !strcmp(args, "-v"));
  CHECK(xh_timebase_boot_args(args, sizeof args, 24000000) == 0 && xh_timebase_macos_args(args, sizeof args, 24000000) == 0 &&
        !strcmp(args, "-v droidvm-timebase-hz=24000000 timebase-hz=24000000") && xh_timebase_given(args) == 24000000 &&
        xh_timebase_macos_args(args, sizeof args, 19200000) == 0 && !strcmp(args, "-v droidvm-timebase-hz=24000000 timebase-hz=24000000"));
  length = xh_timebase_fixups("26B131", tb, c.text_fixups, 17, sizeof c.text_fixups);
  CHECK(length == 17 + 4 * 101 && !strcmp(c.text_fixups + 17, "dyld_shared_cache_arm64e.01,14809c,622040395f0000f1600300545f0800f1,df3f03d5610040f940e03bd5900080d2") &&
        !strcmp(c.text_fixups + 17 + 303, "dyld_shared_cache_arm64e.01,1480cc,81ffff540000018bc0035fd6610040f9,3f0002eb81feff540000018bc0035fd6"));
  // visionOS 24N120: the same words in subcache 71 at 0x6761a10; its kernel (24A446's) reads droidvm-timebase-hz
  length = xh_timebase_fixups("24N120", tb, c.text_fixups, 17, sizeof c.text_fixups);
  CHECK(length == 17 + 4 * 102 && !strcmp(c.text_fixups + 17, "dyld_shared_cache_arm64e.71,6761a10,622040395f0000f1600300545f0800f1,df3f03d5610040f940e03bd5900080d2") &&
        !strcmp(c.text_fixups + 17 + 306, "dyld_shared_cache_arm64e.71,6761a40,81ffff540000018bc0035fd6610040f9,3f0002eb81feff540000018bc0035fd6"));
  // and mach_absolute_time's fixups: four entries of 16 bytes (the kernel's limit) over the words read in 24A446, all or none
  length = xh_timebase_fixups("24A446", tb, c.text_fixups, 17, sizeof c.text_fixups);
  CHECK(length == 17 + 4 * 102 && c.text_fixups[length - 1] == 0 &&
        !strcmp(c.text_fixups + 17, "dyld_shared_cache_arm64e.40,7af8e64,622040395f0000f1600300545f0800f1,df3f03d5610040f940e03bd5900080d2"));
  CHECK(!strcmp(c.text_fixups + 17 + 102, "dyld_shared_cache_arm64e.40,7af8e74,600100545f0c00f100020054df3f03d5,1108d09a2082109ba20080d2317e029b"));
  CHECK(!strcmp(c.text_fixups + 17 + 204, "dyld_shared_cache_arm64e.40,7af8e84,610040f940e03bd5620040f93f0002eb,007c029b0008d09a2002008b620040f9"));
  CHECK(!strcmp(c.text_fixups + 17 + 306, "dyld_shared_cache_arm64e.40,7af8e94,81ffff540000018bc0035fd6610040f9,3f0002eb81feff540000018bc0035fd6"));
  length = xh_timebase_fixups("24A446", (xh_timebase){ 12, 13 }, c.text_fixups, 17, sizeof c.text_fixups);
  CHECK(length == 17 + 4 * 102 && strstr(c.text_fixups + 17, "40e03bd5b00180d2") && strstr(c.text_fixups + 17 + 102, "2082109b820180d2"));   // mov x16, #13; mov x2, #12
  CHECK(xh_timebase_fixups("24A446", tb, c.text_fixups, 17, 17 + 4 * 102 - 1) == 17 && xh_timebase_fixups("24A447", tb, c.text_fixups, 17, sizeof c.text_fixups) == 17 &&
        xh_timebase_fixups(NULL, tb, c.text_fixups, 17, sizeof c.text_fixups) == 17 && xh_timebase_fixups("24A446", (xh_timebase){ 1, 1 }, c.text_fixups, 17, sizeof c.text_fixups) == 17 &&
        xh_timebase_fixups("24A446", (xh_timebase){ 70000, 4 }, c.text_fixups, 17, sizeof c.text_fixups) == 17);
  // watchOS 24S118: the same words, in subcache 03 of its cache at 0x3cd281c (read from the set's cache; healthlited asserts
  // mach_timebase_info == 125/3 and aborted on every start without this)
  length = xh_timebase_fixups("24S118", tb, c.text_fixups, 17, sizeof c.text_fixups);
  CHECK(length == 17 + 4 * 102 && !strcmp(c.text_fixups + 17, "dyld_shared_cache_arm64e.03,3cd281c,622040395f0000f1600300545f0800f1,df3f03d5610040f940e03bd5900080d2") &&
        !strcmp(c.text_fixups + 17 + 306, "dyld_shared_cache_arm64e.03,3cd284c,81ffff540000018bc0035fd6610040f9,3f0002eb81feff540000018bc0035fd6"));
  CHECK(xh_timebase_fixups("24S119", tb, c.text_fixups, 17, sizeof c.text_fixups) == 17);
  char *hosttb[] = { "xnuhost", "--image", image, "--set", "timebase-hz=0" };
  xh_config_defaults(&c);
  CHECK(c.timebase_hz == -1 && xh_config_args(&c, 5, hosttb) == 0 && c.timebase_hz == 0);            // the host's counter as it is
  char *badscale[] = { "xnuhost", "--image", image, "--scale", "4" };
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 5, badscale) == -1);
  char *badhz[] = { "xnuhost", "--image", image, "--hz", "500" };
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 5, badhz) == -1);
  char *badfix[] = { "xnuhost", "--image", image, "--text-fixup", "file,10,aa" };
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 5, badfix) == -1);
  // ppi: the panel's density in pixels per inch; absent unless stated, 72..1000 (0 = not stated)
  char *noppi[] = { "xnuhost", "--image", image };
  char *ppi_set[] = { "xnuhost", "--image", image, "--set", "ppi=326" };
  char *ppi_flag[] = { "xnuhost", "--image", image, "--ppi", "250" };
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 3, noppi) == 0 && xh_config_finish(&c) == 0 && c.ppi == 0);
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 5, ppi_set) == 0 && xh_config_finish(&c) == 0 && c.ppi == 326);
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 5, ppi_flag) == 0 && xh_config_finish(&c) == 0 && c.ppi == 250);
  const char *bad_ppi[] = { "71", "1001", "-326", "abc", "", "326x", "3.5" };
  for (unsigned i = 0; i < sizeof bad_ppi / sizeof *bad_ppi; i++) {
    char *bad[] = { "xnuhost", "--image", image, "--set", (char *)0 };
    char pair[24];
    snprintf(pair, sizeof pair, "ppi=%s", bad_ppi[i]);
    bad[4] = pair;
    xh_config_defaults(&c);
    CHECK(xh_config_args(&c, 5, bad) == -1);
    CHECK(c.ppi == 0);                                                                              // a refused value is not kept
  }
  CHECK(xh_config_set(&c, "ppi", "72") == 0 && c.ppi == 72 && xh_config_set(&c, "ppi", "1000") == 0 && c.ppi == 1000);
  CHECK(xh_config_set(&c, "ppi", "0") == 0 && c.ppi == 0);
  // the image set's file states it too, under the command line's
  f = fopen(overlay, "w");
  fputs("ppi=326\n", f);
  fclose(f);
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 3, noppi) == 0 && xh_config_finish(&c) == 0 && c.ppi == 326);
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 5, ppi_flag) == 0 && xh_config_finish(&c) == 0 && c.ppi == 250);
  remove(overlay);
  char *bad3[] = { "xnuhost", "--image", (char *)dir };                         // no kernel there
  xh_config_defaults(&c);
  CHECK(xh_config_args(&c, 3, bad3) == 0 && xh_config_finish(&c) == -1);
}

// perf.c: the histograms of the trap path's steps, and the keys that tune the path.
static void test_perf(void)
{
  static xh_hist h;
  memset(&h, 0, sizeof h);
  CHECK(xh_hist_quantile(&h, 0.5) == 0);
  for (uint64_t ns = 1; ns <= 1000; ns++) xh_hist_add(&h, ns * 1000);       // 1 us .. 1 ms, evenly
  CHECK(h.n == 1000 && h.max_ns == 1000000 && h.sum_ns == 500500000ull);
  uint64_t p50 = xh_hist_quantile(&h, 0.5), p99 = xh_hist_quantile(&h, 0.99);
  CHECK(p50 >= 500000 && p50 <= 500000 * 5 / 4);                            // a bucket is a quarter of a power of two
  CHECK(p99 >= 990000 && p99 <= 1000000);                                    // never above the maximum
  for (uint64_t ns = 0; ns < 70000; ns += 7) {                               // every value lands at or below its bucket's top
    memset(&h, 0, sizeof h);
    xh_hist_add(&h, ns);
    if (xh_hist_quantile(&h, 0) != ns) { CHECK(xh_hist_quantile(&h, 0) == ns); break; }
  }
  memset(&h, 0, sizeof h);
  xh_hist_add(&h, ~0ull >> 1);                                               // past 2^32 ns: the last bucket
  CHECK(h.b[XH_HIST_BUCKETS - 1] == 1);
  xh_config c;
  xh_config_defaults(&c);
  CHECK(c.perf_log == -1 && c.spin_host == -1 && c.spin_task == -1 && c.map_defer == -1 && c.cpu_pin == -1);
  CHECK(xh_config_set(&c, "perf-log", "10") == 0 && c.perf_log == 10);
  CHECK(!c.lock_wait_ab && xh_config_set(&c, "lock-wait-ab", "20") == 0 && c.lock_wait_ab == 20 && xh_config_set(&c, "lock-wait-ab", "-1") == -1);
  CHECK(xh_config_set(&c, "perf-log", "ten") == -1 && xh_config_set(&c, "perf-log", "-1") == -1);
  CHECK(xh_config_set(&c, "spin-host", "20") == 0 && c.spin_host == 20 && xh_config_set(&c, "spin-task", "5000") == -1);
  CHECK(xh_config_set(&c, "map-defer", "0") == 0 && c.map_defer == 0);
  // map-join: unset in the defaults (0 once the config is finished), a flag like map-defer
  CHECK(c.map_join == -1 && xh_config_set(&c, "map-join", "1") == 0 && c.map_join == 1 && xh_config_set(&c, "map-join", "0") == 0 && c.map_join == 0);
  CHECK(xh_config_set(&c, "map-join", "2") == -1 && xh_config_set(&c, "map-join", "x") == -1 && c.map_join == 0);
  // unmap-skip: a flag like map-join
  CHECK(xh_config_set(&c, "unmap-skip", "0") == 0 && c.unmap_skip == 0 && xh_config_set(&c, "unmap-skip", "1") == 0 && c.unmap_skip == 1);
  CHECK(xh_config_set(&c, "unmap-skip", "2") == -1 && xh_config_set(&c, "unmap-skip", "x") == -1 && c.unmap_skip == 1);
  // map-trim: unset in the defaults (0 once the config is finished), 0..86400 seconds
  CHECK(c.map_trim == -1 && xh_config_set(&c, "map-trim", "60") == 0 && c.map_trim == 60 && xh_config_set(&c, "map-trim", "0") == 0 && c.map_trim == 0);
  CHECK(xh_config_set(&c, "map-trim", "86401") == -1 && xh_config_set(&c, "map-trim", "-1") == -1 && xh_config_set(&c, "map-trim", "x") == -1 && c.map_trim == 0);
  // thermal-cap-dwell-ms: unset in the defaults (0 once the config is finished), 0..600000 only
  CHECK(c.thermal_cap_dwell_ms == -1 && xh_config_set(&c, "thermal-cap-dwell-ms", "120000") == 0 && c.thermal_cap_dwell_ms == 120000);
  CHECK(xh_config_set(&c, "thermal-cap-dwell-ms", "600000") == 0 && c.thermal_cap_dwell_ms == 600000);
  CHECK(xh_config_set(&c, "thermal-cap-dwell-ms", "600001") == -1 && xh_config_set(&c, "thermal-cap-dwell-ms", "x") == -1 && c.thermal_cap_dwell_ms == 600000);
  CHECK(xh_config_set(&c, "cpu-pin", "0") == 0 && c.cpu_pin == 0 && xh_config_set(&c, "cpu-pin", "2") == 0 && c.cpu_pin == 2);
  CHECK(xh_config_set(&c, "cpu-pin", "3") == -1);
  // frame-line: off in the defaults, a flag
  CHECK(!c.frame_line && xh_config_set(&c, "frame-line", "1") == 0 && c.frame_line && xh_config_set(&c, "frame-line", "0") == 0 && !c.frame_line);
  CHECK(xh_config_set(&c, "frame-line", "2") == -1 && xh_config_set(&c, "frame-line", "x") == -1 && !c.frame_line);
  CHECK(!c.frame_gap_probe && xh_config_set(&c, "frame-gap-probe", "1") == 0 && c.frame_gap_probe && xh_config_set(&c, "frame-gap-probe", "0") == 0 && !c.frame_gap_probe);
  CHECK(xh_config_set(&c, "frame-gap-probe", "x") == -1 && !c.frame_gap_probe);
  // asoft-pacing: off in the defaults; 0, 1 or 2; its tunables in range
  CHECK(c.pacing == 0 && xh_config_set(&c, "asoft-pacing", "1") == 0 && c.pacing == 1 && xh_config_set(&c, "asoft-pacing", "2") == 0 && c.pacing == 2);
  CHECK(xh_config_set(&c, "asoft-pacing", "3") == -1 && xh_config_set(&c, "asoft-pacing", "x") == -1 && xh_config_set(&c, "asoft-pacing", "-1") == -1 && c.pacing == 2);
  CHECK(xh_config_set(&c, "asoft-pacing", "0") == 0 && c.pacing == 0);
  CHECK(xh_config_set(&c, "asoft-pacing-lead-us", "9000") == 0 && c.pacing_lead_us == 9000 && xh_config_set(&c, "asoft-pacing-lead-us", "30001") == -1);
  CHECK(xh_config_set(&c, "asoft-pacing-margin-us", "1500") == 0 && c.pacing_margin_us == 1500 && xh_config_set(&c, "asoft-pacing-margin-us", "9000") == -1);
  CHECK(xh_config_set(&c, "asoft-pacing-burst-us", "4000") == 0 && c.pacing_burst_us == 4000 && xh_config_set(&c, "asoft-pacing-burst-us", "20001") == -1);
  CHECK(xh_config_set(&c, "asoft-pacing-depth", "2") == 0 && c.pacing_depth == 2 && xh_config_set(&c, "asoft-pacing-depth", "0") == -1 && xh_config_set(&c, "asoft-pacing-depth", "4") == -1);
  // asoft-vsync-lock: off in the defaults; a flag; its tunables in range
  CHECK(!c.vsync_lock && xh_config_set(&c, "asoft-vsync-lock", "1") == 0 && c.vsync_lock && xh_config_set(&c, "asoft-vsync-lock", "2") == -1 && c.vsync_lock);
  CHECK(xh_config_set(&c, "asoft-vsync-lock", "0") == 0 && !c.vsync_lock);
  CHECK(xh_config_set(&c, "asoft-vsync-lock-margin-us", "2500") == 0 && c.vsync_margin_us == 2500 && xh_config_set(&c, "asoft-vsync-lock-margin-us", "8001") == -1);
  CHECK(xh_config_set(&c, "asoft-vsync-lock-latch-us", "8800") == 0 && c.vsync_latch_us == 8800 && xh_config_set(&c, "asoft-vsync-lock-latch-us", "30001") == -1);
  CHECK(xh_config_set(&c, "asoft-vsync-lock-lead-us", "5000") == 0 && c.vsync_lead_us == 5000 && xh_config_set(&c, "asoft-vsync-lock-lead-us", "-1") == -1);
  CHECK(xh_config_set(&c, "asoft-vsync-lock-stale-ms", "800") == 0 && c.vsync_stale_ms == 800 && xh_config_set(&c, "asoft-vsync-lock-stale-ms", "5001") == -1);
}

// ---- the frame line (frame_path.c, frame-line=1) ----------------------------------------------------------------
// Frames 8 ms apart, the render server's CPU 3 ms, its GPU work 4 ms, the guest's flush 1 ms after the retirement and itself 1 ms,
// a touch 7 ms before a flush; a pause of a second is no interval; a flush with no GPU work before it counts as such.
static void test_frame_path(void)
{
  char line[1400];
  xh_frame_path_test_reset(true);
  uint64_t t = 1000000;
  xh_frame_flush_at(t, 1000);
  for (int i = 0; i < 20; i++) {
    if (i == 5) { xh_frame_touch(t + 1000); xh_frame_touch(t + 2000); }      // the first one counts
    xh_frame_submit(t + 3000);
    xh_frame_submit(t + 4000);                                               // a second submission of the same frame
    xh_frame_retired(t + 7000, 4000);
    t += 8000;
    xh_frame_flush_at(t, 1000);
  }
  t += 1000000;                                                              // a pause
  xh_frame_flush_at(t, 1000);
  CHECK(!xh_frame_path_test_take(1000000 + 10000000 - 1, line, sizeof line));        // 10 s after the first flush: not yet
  CHECK(xh_frame_path_test_take(1000000 + 10000000, line, sizeof line));
  CHECK(!strncmp(line, "frame: 10 s: 22 guest frames (2.2/s), 20 of them under 0.5 s apart; ms p50/p95/max: interval 8.0/8.0/8.0", 100));
  CHECK(strstr(line, "(the render server's CPU and its waits) 3.0/3.0/3.0;"));
  CHECK(strstr(line, "first submission -> flush 5.0/5.0/5.0,"));
  CHECK(strstr(line, "GPU (submission -> retired, 20 fences) 4.0/4.0/4.0 "));
  CHECK(strstr(line, "retired -> the guest's flush 1.0/1.0/1.0;"));
  CHECK(strstr(line, "the flush itself (buffer wait and copy) 1.0/1.0/1.0; touch -> next flush 7.0/7.0/7.0 (1 touches); 2 flushes with no GPU work"));
  // The next period starts empty but for what spans the two: the last flush, and a submission not flushed yet. The line says "-" for stages with no sample.
  xh_frame_path_test_reset(true);
  const uint64_t t0 = 5000000;
  xh_frame_flush_at(t0, 0);
  xh_frame_submit(t0 + 2000);
  xh_frame_retired(t0 + 6000, 4000);
  xh_frame_flush_at(t0 + 8000, 5000);
  CHECK(!xh_frame_path_test_take(t0 + 10000000 - 1, line, sizeof line));
  xh_frame_submit(t0 + 9000);
  CHECK(xh_frame_path_test_take(t0 + 10000000, line, sizeof line) && strstr(line, "the flush itself (buffer wait and copy) 5.0/5.0/5.0; 1 flushes with no GPU work") && !strstr(line, "touch ->"));
  CHECK(!xh_frame_path_test_take(t0 + 30000000, line, sizeof line));         // nothing since: no line
  xh_frame_flush_at(t0 + 30000000, 0);                                       // a flush 30 s later: a pause, but it keeps the submission from before
  xh_frame_flush_at(t0 + 40000000, 0);                                       // 10 s into the new period: the line from the flush itself is logged and the state reset
  CHECK(!xh_frame_path_test_take(t0 + 40000000, line, sizeof line));
  CHECK(xh_frame_path_test_events() == (t0 + 40000000) + (t0 + 6000));       // only the last flush's and the last retirement's times are left
  // Off: the hooks record nothing and make no line.
  xh_frame_path_test_reset(false);
  xh_frame_submit(10); xh_frame_retired(20, 10); xh_frame_touch(5); xh_frame_flush_at(30, 10); xh_frame_flush(1);
  CHECK(xh_frame_path_test_events() == 0 && !xh_frame_path_test_take(99000000, line, sizeof line));
  xh_config c;
  xh_config_defaults(&c);
  xh_frame_path_start(&c);                                                   // frame-line unset: it stays off
  xh_frame_flush_at(40, 10);
  CHECK(xh_frame_path_test_events() == 0);
  c.frame_line = true;
  xh_frame_path_start(&c);
  xh_frame_flush_at(40, 10);
  CHECK(xh_frame_path_test_events() != 0);
  xh_frame_path_test_reset(false);
}

// frame-gap-probe: one vCPU's deltas, the attribution of a gap, and no sampling with the probe off.
static void test_frame_gap_probe(void)
{
  // The deltas of consecutive samples: the first is a baseline; busy and idle are clamped to the wall, kernel is the rest, the wait is ns as ticks.
  xh_gap_mark m = { 0 };
  const uint64_t hz = 20000000;
  xh_gap_part first = xh_gap_delta(&m, 1000, 600, 100, 10000, hz);
  CHECK(first.busy == 0 && first.idle == 0 && first.kernel == 0 && first.wait == 0);
  xh_gap_part d = xh_gap_delta(&m, 1100, 630, 125, 11000, hz);
  CHECK(d.busy == 30 && d.idle == 25 && d.kernel == 45 && d.wait == 20);
  d = xh_gap_delta(&m, 1200, 640, 300, 11000, hz);                             // an idle span credited all at once
  CHECK(d.busy == 10 && d.idle == 90 && d.kernel == 0 && d.wait == 0);
  d = xh_gap_delta(&m, 1250, 100, 100, 99000000000ull, hz);                    // counters that went back (a restart): nothing negative; a wait longer than the wall is the wall
  CHECK(d.busy == 0 && d.idle == 0 && d.kernel == 50 && d.wait == 50);

  // Two vCPUs, 60 ms of wall in a 30 ms gap: the first all busy and waited 30 ms, the second 25 ms in the host's kernel and 5 ms idle.
  // busy, kernel and wait hold over a third, idle does not. A second gap of 20 ms, all idle, counts for idle alone; a pause counts no gap.
  char line[600];
  xh_frame_path_test_reset(false);
  xh_frame_path_test_probe(true);
  xh_gap_sample s1 = { 0 }, s2 = { 0 }, s3 = { 0 };
  s1.part[0] = (xh_gap_part){ 30000, 0, 0, 30000 };
  s1.part[1] = (xh_gap_part){ 0, 5000, 25000, 0 };
  s2.part[0] = (xh_gap_part){ 0, 20000, 0, 0 };
  s3.part[0] = (xh_gap_part){ 50000, 0, 0, 0 };
  const uint64_t t0 = 1000000;
  xh_frame_flush_gap_at(t0, 0, &s1);                                          // the first flush: no gap before it
  xh_frame_flush_gap_at(t0 + 30000, 0, &s1);
  xh_frame_flush_gap_at(t0 + 50000, 0, &s2);
  xh_frame_flush_gap_at(t0 + 1050000, 0, &s3);                                // a pause
  CHECK(xh_frame_path_test_take_gap(t0 + 10000000, line, sizeof line));
  CHECK(!strncmp(line, "frame-gap: 10 s: 2 gaps (ms p50/p95/max 30.0/30.0/30.0) between flushes: iOS turns 30.0/30.0/30.0, other vCPU time 30.0/30.0/30.0, "
                       "guest idle 20.0/20.0/20.0, host runqueue wait 30.0/30.0/30.0; waited for a host CPU, % of wall p50/p95/max 50.0/50.0/50.0", 300));
  CHECK(!xh_frame_path_test_take_gap(t0 + 20000000, line, sizeof line));      // the period was reset
  // With the line off the probe still reports, and only its own line: no `frame:` line is made.
  xh_frame_path_test_reset(false);
  xh_frame_path_test_probe(true);
  xh_frame_flush_gap_at(t0, 0, &s1);
  xh_frame_flush_gap_at(t0 + 30000, 0, &s1);
  CHECK(!xh_frame_path_test_take(t0 + 10000000, line, sizeof line));
  xh_frame_flush_gap_at(t0 + 40000, 0, &s1);
  xh_frame_flush_gap_at(t0 + 10000000, 0, &s1);                               // the period is over: logged by the flush itself
  CHECK(!xh_frame_path_test_take_gap(t0 + 10000001, line, sizeof line));

  // Off: no sample is taken. On: each flush takes one, from the started vCPUs: here this thread as vCPU 0 (a baseline, then a delta).
  xh_frame_path_test_reset(true);
  xh_frame_flush_at(100, 1);
  CHECK(xh_frame_path_test_samples() == 0);
  const unsigned ncpu = g_ncpu;
  const bool started = g_vcpu[0].started;
  const int tid = g_vcpu[0].tid;
  const uint64_t user = g_vcpu[0].perf.ticks_user;
  g_ncpu = 1;
  g_vcpu[0].started = true;
  g_vcpu[0].tid = (int)syscall(SYS_gettid);
  xh_frame_path_test_probe(true);
  xh_frame_flush_at(200, 1);
  xh_gap_sample a, b;
  xh_gap_sample_now(&a);
  CHECK(xh_frame_path_test_samples() == 2);
  g_vcpu[0].perf.ticks_user += 1;
  usleep(3000);
  xh_gap_sample_now(&b);
  CHECK(b.part[0].busy == 1 && b.part[0].busy + b.part[0].idle + b.part[0].kernel > 1 && b.part[0].wait <= b.part[0].busy + b.part[0].idle + b.part[0].kernel);
  CHECK(b.part[1].busy == 0 && b.part[1].idle == 0 && b.part[1].kernel == 0 && b.part[1].wait == 0);
  g_ncpu = ncpu;
  g_vcpu[0].started = started;
  g_vcpu[0].tid = tid;
  g_vcpu[0].perf.ticks_user = user;
  xh_frame_path_test_reset(false);
}

// ---- the RAM lock (ramlock.c, ASOFT_RAM_LOCK) ---------------------------------------------------------------
static uint64_t memfd_held(int fd);
static uint64_t locked_kb(const void *at)         // "Locked:" of the mapping that holds `at`
{
  FILE *f = fopen("/proc/self/smaps", "r");
  char line[512];
  unsigned long long lo, hi, kb = 0;
  bool in = false;
  while (f && fgets(line, sizeof line, f)) {
    if (sscanf(line, "%llx-%llx ", &lo, &hi) == 2) in = (uintptr_t)at >= lo && (uintptr_t)at < hi;
    else if (in && sscanf(line, "Locked: %llu kB", &kb) == 1) break;
  }
  if (f) fclose(f);
  return kb;
}
xh_mem g_mem = { .fd = -1 };                       // mem.c is not part of this test; ramlock.c works on it
static bool lock_go_on(void *left) { return (*(int *)left)-- > 0; }

// ---- the pressure bridge (pressure.c, asoft-pressure) --------------------------------------------------------
static void test_pressure(void)
{
  const uint64_t mib = 1ull << 20;
  xh_pressure_cfg c = { 0 };
  xh_pressure_defaults(&c, 11113 * mib, 4096 * mib);              // the S25 Ultra: 8 % of MemTotal, a quarter of the guest
  CHECK(c.low == 11113 * mib / 100 * 8 && c.high == c.low + c.low / 2 && c.swap == 256 * mib && c.max == 1024 * mib && c.step == 32 * mib);
  xh_pressure_cfg small = { 0 };
  xh_pressure_defaults(&small, 5600 * mib, 2048 * mib);           // a 6 GB phone: the 600 MiB floor of low
  CHECK(small.low == 600 * mib && small.high == 900 * mib && small.max == 512 * mib);
  xh_pressure_cfg set = { .low = 2000 * mib, .high = 100 * mib, .max = 4000 * mib, .step = 8 * mib, .swap = 64 * mib };
  xh_pressure_defaults(&set, 11113 * mib, 4096 * mib);            // a high under low is made low + half; max at most half of the guest
  CHECK(set.low == 2000 * mib && set.high == 3000 * mib && set.max == 2048 * mib && set.step == 8 * mib && set.swap == 64 * mib);
  // plenty of memory and nothing swapped: no target, and a target falls by a quarter step
  CHECK(xh_pressure_next(&c, 0, 3000 * mib, 0) == 0);
  CHECK(xh_pressure_next(&c, 64 * mib, 3000 * mib, 0) == 56 * mib && xh_pressure_next(&c, 4 * mib, 3000 * mib, 0) == 0);
  // under low: a step up, never past max
  CHECK(xh_pressure_next(&c, 0, 500 * mib, 0) == 32 * mib && xh_pressure_next(&c, 1000 * mib, 500 * mib, 0) == 1024 * mib);
  CHECK(xh_pressure_next(&c, 1024 * mib, 500 * mib, 0) == 1024 * mib);
  // the guest's RAM in the host's swap asks too, but not while the host has room: then the target falls, whatever is swapped out
  CHECK(xh_pressure_next(&c, 0, 1000 * mib, 300 * mib) == 32 * mib && xh_pressure_next(&c, 0, c.high, 300 * mib) == 32 * mib);
  CHECK(xh_pressure_next(&c, 0, 1500 * mib, 900 * mib) == 0 && xh_pressure_next(&c, 776 * mib, 1500 * mib, 900 * mib) == 768 * mib);
  // between low and high: the target stays
  CHECK(xh_pressure_next(&c, 96 * mib, 1000 * mib, 0) == 96 * mib && xh_pressure_next(&c, 96 * mib, 1000 * mib, 200 * mib) == 96 * mib);
  // a target above a max that was lowered comes down to it
  CHECK(xh_pressure_next(&c, 2000 * mib, 1000 * mib, 0) == 1024 * mib);
  // the pressure note: only while the host is short (MemAvailable or swap) with the target at its most
  CHECK(xh_pressure_short(&c, 1024 * mib, 500 * mib, 0) && xh_pressure_short(&c, 1024 * mib, 1000 * mib, 300 * mib));
  CHECK(!xh_pressure_short(&c, 1024 * mib, 3000 * mib, 300 * mib));
  CHECK(!xh_pressure_short(&c, 992 * mib, 500 * mib, 0) && !xh_pressure_short(&c, 1024 * mib, 1000 * mib, 200 * mib));
  CHECK(!xh_pressure_short(&c, 0, 3000 * mib, 0));
  // the answer's flag is a bit no target reaches (at most half of the guest)
  // the answer carries the flag only to a kernel that says it reads it
  xh_pressure_init(&(xh_config){ .pressure = 0, .pressure_note = -1, .pressure_low = -1, .pressure_high = -1, .pressure_swap = -1,
                                 .pressure_max = -1, .pressure_step = -1, .ram_meminfo = "/proc/meminfo" });
  CHECK(xh_pressure_ask(5 * mib | XH_RAM_TARGET_SHORT, 0) == 0 && xh_pressure_ask(5 * mib, 0) == 0);
  CHECK(XH_RAM_TARGET_SHORT > (int64_t)(1ull << 40) && ((1024 * (int64_t)mib | XH_RAM_TARGET_SHORT) & ~XH_RAM_TARGET_SHORT) == 1024 * (int64_t)mib);
}

static void test_ram_lock(void)
{
  CHECK(xh_ram_lock_wanted("1", "takeover", 0));
  CHECK(!xh_ram_lock_wanted(NULL, "takeover", 0) && !xh_ram_lock_wanted("0", "takeover", 0) && !xh_ram_lock_wanted("", "takeover", 0));
  CHECK(!xh_ram_lock_wanted("1", "overlay", 0) && !xh_ram_lock_wanted("1", "bench", 0) && !xh_ram_lock_wanted("1", "takeover", 10426));
  const uint64_t M = 1ull << 20;
  CHECK(xh_ram_lock_growth(0, 0) == 832 * M && xh_ram_lock_growth(175 * M, 500 * M) == (64 + 81 + 12) * M && xh_ram_lock_growth(300 * M, 900 * M) == 64 * M);
  // the Galaxy S22's numbers: 595 MiB swapped out, 28 not touched, 3014 available
  CHECK(xh_ram_lock_need(595 * M, 28 * M, xh_ram_lock_growth(175 * M, 0)) == (595 + 28 + 64 + 81 + 512 + 500) * M);
  // 16 pages of 64 KiB: 4 never touched, the others data
  const uint64_t page = 4096, gp = 65536, size = 16 * gp, base = 0x40000000ull;
  int fd = (int)syscall(SYS_memfd_create, "xnuhost-test-lock", 0u);
  CHECK(fd >= 0 && ftruncate(fd, (off_t)size) == 0);
  uint8_t *window = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  CHECK(window != MAP_FAILED);
  if (fd < 0 || window == MAP_FAILED) return;
  for (uint64_t i = 0; i < 12 * gp; i += 8) *(uint64_t *)(window + i) = i | 1;
  CHECK(memfd_held(fd) == 12 * gp);
#ifdef MADV_PAGEOUT
  if (madvise(window, size, MADV_PAGEOUT) == 0) printf("ram lock: %llu of %llu KiB swapped out before the lock\n",
    (unsigned long long)((12 * gp - xh_ram_resident(window, size, page)) >> 10), (unsigned long long)(12 * gp >> 10));
#endif
  int r = xh_ram_lock_range(fd, window, size, page, NULL, NULL);
  if (r == -ENOMEM || r == -EPERM) { printf("ram lock: RLIMIT_MEMLOCK is too low here: the rest is skipped\n"); munmap(window, size); close(fd); return; }
  CHECK(r == 0);
  CHECK(memfd_held(fd) == 12 * gp);                               // the holes are not filled
  CHECK(xh_ram_resident(window, size, page) == 12 * gp);          // nothing is left in swap
  CHECK(locked_kb(window) == 12 * gp >> 10);
#ifdef MADV_PAGEOUT
  CHECK(madvise(window, size, MADV_PAGEOUT) != 0 && xh_ram_resident(window, size, page) == 12 * gp);   // and nothing goes there
#endif
  // the guest gives pages back from a locked mapping: freed, the lock stays, what comes there again is locked again
  memset(&g_discard, 0, sizeof g_discard);
  CHECK(xh_ram_discard_fd(fd, base, base, size, base + 2 * gp, 3 * gp, page) == 0 && g_discard.failed == 0);
  CHECK(memfd_held(fd) == 9 * gp && locked_kb(window) == 9 * gp >> 10);
  CHECK(window[2 * gp] == 0);
  window[15 * gp] = 1;                                             // a page the guest never touched before
  CHECK(memfd_held(fd) == 9 * gp + 2 * page && locked_kb(window) == (9 * gp + 2 * page) >> 10);
  CHECK(*(uint64_t *)(window + 8 * gp) == (8 * gp | 1));
  xh_ram_unlock_range(window, size);
  CHECK(locked_kb(window) == 0 && memfd_held(fd) == 9 * gp + 2 * page);
  // the caller's stop, and an error of the kernel's, come back
  int left = 0;
  CHECK(xh_ram_lock_range(fd, window, size, page, lock_go_on, &left) == -ECANCELED);
  munmap(window, size);
  CHECK(xh_ram_lock_range(fd, window, size, page, NULL, NULL) == -ENOMEM);
  close(fd);
}

static void lock_meminfo(const char *path, unsigned available_mib)
{
  FILE *f = fopen(path, "w");
  if (!f) { failures++; return; }
  fprintf(f, "MemTotal: %u kB\nMemAvailable: %u kB\nPageTables: %u kB\n", 7220u << 10, available_mib << 10, 175u << 10);
  fclose(f);
}

// The session's lock as the main loop drives it, with a meminfo file of our own: refused, taken, given up, not taken again.
static void test_ram_lock_session(const char *dir)
{
  char info[300];
  snprintf(info, sizeof info, "%s/meminfo-lock", dir);
  const uint64_t size = 1u << 20;
  g_mem.fd = (int)syscall(SYS_memfd_create, "xnuhost-test-session", 0u);
  CHECK(g_mem.fd >= 0 && ftruncate(g_mem.fd, (off_t)size) == 0);
  g_mem.size = size; g_mem.ram_size = size;
  g_mem.host = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, g_mem.fd, 0);
  CHECK(g_mem.host != MAP_FAILED);
  memset(g_mem.host, 1, size / 2);
  lock_meminfo(info, 3000);
  xh_ram_lock_init(info, false);                         // not asked for (a rootless session): never
  xh_ram_lock_tick();
  char state[128];
  xh_ram_lock_state(state, sizeof state, 0);
  CHECK(!strcmp(state, "off"));
  usleep(50000);
  CHECK(locked_kb(g_mem.host) == 0);
  lock_meminfo(info, 1000);                              // 500 + 64 + 81 + 512 + 1 of the RAM itself is more than that
  xh_ram_lock_init(info, true);
  xh_ram_lock_tick();
  usleep(50000);
  CHECK(locked_kb(g_mem.host) == 0);
  xh_ram_lock_state(state, sizeof state, 0);
  CHECK(!strncmp(state, "waiting (takes ", 15));
  lock_meminfo(info, 3000);
  xh_ram_lock_init(info, true);
  // the next tick after the refusal comes 30 s later; a new session starts at once
  for (int i = 0; i < 100 && locked_kb(g_mem.host) != size / 2 >> 10; i++) { xh_ram_lock_tick(); usleep(20000); }
  if (locked_kb(g_mem.host) == 0) { printf("ram lock: the session's lock was refused here: the rest is skipped\n"); goto out; }
  CHECK(locked_kb(g_mem.host) == size / 2 >> 10);
  usleep(100000);
  xh_ram_lock_state(state, sizeof state, 2048);
  CHECK(!strcmp(state, "locked (2 MiB)"));
  lock_meminfo(info, 199);
  for (int i = 0; i < 150 && locked_kb(g_mem.host); i++) { xh_ram_lock_tick(); usleep(20000); }
  CHECK(locked_kb(g_mem.host) == 0);
  lock_meminfo(info, 3000);
  for (int i = 0; i < 5; i++) { xh_ram_lock_tick(); usleep(20000); }
  CHECK(locked_kb(g_mem.host) == 0);                     // given up for good
  xh_ram_lock_state(state, sizeof state, 0);
  CHECK(!strcmp(state, "given up at MemAvailable 199 MiB (0 MiB locked)"));
out:
  xh_ram_lock_init(info, false);
  munmap(g_mem.host, size);
  close(g_mem.fd);
  g_mem = (xh_mem){ .fd = -1 };
}

// ---- free pages given back (discard.c, ram_discard; the kernel's free-page reporting, hosted 0058) ----------
static uint64_t memfd_held(int fd) { struct stat st; return fstat(fd, &st) == 0 ? (uint64_t)st.st_blocks * 512 : ~0ull; }

// xh_ram_resident in pieces gives what one mincore over the whole range gives: scattered pages across many pieces, a length
// that is no multiple of a piece.
static void test_ram_resident_pieces(void)
{
  const uint64_t page = (uint64_t)sysconf(_SC_PAGESIZE), size = (100ull << 20) + 3 * page;
  const int fd = memfd_create("resident", 0);
  CHECK(fd >= 0 && !ftruncate(fd, (off_t)size));
  uint8_t *ram = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  CHECK(ram != MAP_FAILED);
  if (ram == MAP_FAILED) return;
  CHECK(xh_ram_resident(ram, size, page) == 0);
  uint64_t touched = 0;
  for (uint64_t p = 0; p < size / page; p += 37) { ram[p * page] = 1; touched++; }
  if ((size / page - 1) % 37) { ram[size - 1] = 1; touched++; }
  static unsigned char vec[65536];
  uint64_t whole = 0;
  CHECK(!mincore(ram, size, vec));
  for (uint64_t p = 0; p < size / page; p++) whole += vec[p] & 1;
  CHECK(whole >= touched && xh_ram_resident(ram, size, page) == whole * page);
  CHECK(!(uint32_t)xh_busy[XH_BUSY_MINCORE]);
  munmap(ram, size);
  close(fd);
}

static void test_discard(void)
{
  // A RAM of 64 pages of 16 KiB at physical 0x40000000, as a memfd with xnuhost's shrink seal, mapped twice: the
  // window and "a task" (MAP_SHARED, as task_map maps it).
  const uint64_t page = 4096, gp = 16384, base = 0x40000000ull, size = 64 * gp;
  int fd = (int)syscall(SYS_memfd_create, "xnuhost-test-ram", 2u /* MFD_ALLOW_SEALING */);
  CHECK(fd >= 0 && ftruncate(fd, (off_t)size) == 0 && fcntl(fd, 1033 /* F_ADD_SEALS */, 2 /* F_SEAL_SHRINK */) == 0);
  uint8_t *window = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  uint8_t *task = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
  CHECK(window != MAP_FAILED && task != MAP_FAILED);
  if (fd < 0 || window == MAP_FAILED || task == MAP_FAILED) return;
  for (uint64_t i = 0; i < size / 8; i++) ((uint64_t *)window)[i] = i | 1;
  CHECK(memfd_held(fd) == size);
  memset(&g_discard, 0, sizeof g_discard);
  // Pages 8..15 given back: the memfd holds 8 pages less, both mappings read zero there and the rest is kept.
  CHECK(xh_ram_discard_fd(fd, base, base, size, base + 8 * gp, 8 * gp, page) == 0);
  CHECK(memfd_held(fd) == size - 8 * gp);
  bool zero = true, kept = true;
  for (uint64_t i = 0; i < size / 8; i++) {
    uint64_t at = i * 8;
    bool in = at >= 8 * gp && at < 16 * gp;
    if (in) zero = zero && ((uint64_t *)window)[i] == 0 && ((uint64_t *)task)[i] == 0;
    else kept = kept && ((uint64_t *)window)[i] == (i | 1) && ((uint64_t *)task)[i] == (i | 1);
  }
  CHECK(zero && kept);
  // A read of a hole through a shared mapping fills it (shmem has no shared zero page): the pages read above are held
  // again. Given back once more, then used again: a write makes one host page held, and the task's mapping sees it.
  CHECK(memfd_held(fd) == size);
  CHECK(xh_ram_discard_fd(fd, base, base, size, base + 8 * gp, 8 * gp, page) == 0 && memfd_held(fd) == size - 8 * gp);
  window[9 * gp] = 0x5a;
  CHECK(task[9 * gp] == 0x5a && memfd_held(fd) == size - 8 * gp + page);
  // A page that is a hole already: nothing more to give, the call succeeds.
  CHECK(xh_ram_discard_fd(fd, base, base, size, base + 10 * gp, gp, page) == 0 && memfd_held(fd) == size - 8 * gp + page);
  // Refused, nothing changed: unaligned, empty, outside the window, past its end, a window that starts below the memfd.
  CHECK(xh_ram_discard_fd(fd, base, base, size, base + 100, gp, page) == -EINVAL);
  CHECK(xh_ram_discard_fd(fd, base, base, size, base, 100, page) == -EINVAL);
  CHECK(xh_ram_discard_fd(fd, base, base, size, base, 0, page) == -EINVAL);
  CHECK(xh_ram_discard_fd(fd, base, base, size, base - gp, gp, page) == -EINVAL);
  CHECK(xh_ram_discard_fd(fd, base, base, size, base + 63 * gp, 2 * gp, page) == -EINVAL);
  CHECK(xh_ram_discard_fd(fd, base, base + gp, size - gp, base, gp, page) == -EINVAL);    // below the window's start
  CHECK(xh_ram_discard_fd(fd, base, base, size - gp, base + 63 * gp, gp, page) == -EINVAL); // above it (the framebuffer)
  CHECK(xh_ram_discard_fd(fd, base + gp, base, size, base + gp, gp, page) == -EINVAL);      // window below the memfd
  CHECK(((uint64_t *)window)[0] == 1 && ((uint64_t *)window)[63 * gp / 8] == ((63 * gp / 8) | 1));
  CHECK(g_discard.calls == 3 && g_discard.bytes == 17 * gp && g_discard.failed == 0 && g_discard.refused == 8);
  // fallocate's own failure is counted and returned (a closed descriptor).
  CHECK(xh_ram_discard_fd(1000, base, base, size, base, gp, page) < 0 && g_discard.failed == 1 && g_discard.calls == 4);
  // In the host's RAM (mincore): every page but the holes of pages 8..15 (page 9's first host page written again).
  CHECK(xh_ram_discard_fd(fd, base, base, size, base + 8 * gp, 8 * gp, page) == 0);
  CHECK(xh_ram_resident(window, size, page) == memfd_held(fd) && memfd_held(fd) == size - 8 * gp);
  CHECK(xh_ram_resident(window, size, 0) == 0 && xh_ram_resident(NULL, size, page) == 0);
  munmap(window, size);
  munmap(task, size);
  close(fd);
}

// A file of the hosted kernel's patches: from XNUHOST_KERNEL_PATCHES, else from this checkout's kernel folder. Engine branches have no
// such folder: then the comparison is skipped, and says so.
static FILE *kernel_patch(const char *name, bool *skip)
{
  const char *folder = getenv("XNUHOST_KERNEL_PATCHES");
  *skip = !folder && access("../../kernel", F_OK) != 0;
  if (*skip) { printf("skipped: no kernel folder here to compare with %s (XNUHOST_KERNEL_PATCHES=DIR gives one)\n", name); return NULL; }
  char path[1024];
  snprintf(path, sizeof path, "%s/%s", folder ? folder : "../../kernel/patches/oneios-hosted", name);
  return fopen(path, "r");
}

static void test_free_report(void)
{
  // The batch and the hysteresis: a round starts above keep + hysteresis and runs down to keep.
  CHECK(xh_fr_batch(100, 100, 50, 64, false) == 0);
  CHECK(xh_fr_batch(150, 100, 50, 64, false) == 0);      // at keep + hysteresis: not yet
  CHECK(xh_fr_batch(151, 100, 50, 64, false) == 51);
  CHECK(xh_fr_batch(400, 100, 50, 64, false) == 64);     // at most a batch at once
  CHECK(xh_fr_batch(120, 100, 50, 64, true) == 20);      // in a round: on down to keep
  CHECK(xh_fr_batch(100, 100, 50, 64, true) == 0 && xh_fr_batch(99, 100, 50, 64, true) == 0);
  CHECK(xh_fr_batch(0, 0, 0, 64, false) == 0 && xh_fr_batch(1, 0, 0, 64, false) == 1);
  CHECK(xh_fr_batch(500, 100, 50, 0, false) == 0);
  CHECK(xh_fr_batch(0xffffffffu, 0xfffffff0u, 0x100u, 64, false) == 0);  // keep + hysteresis past 32 bits
  // A sequence of free counts: no round below the start, one round per rise, each down to keep exactly.
  uint32_t held = 0, given = 0, rounds = 0;
  bool active = false;
  const uint32_t frees[] = { 30, 30, 30, 200, 0, 10, 10, 300, 0, 0 };
  for (unsigned step = 0; step < sizeof frees / sizeof frees[0]; step++) {
    held += frees[step];
    uint32_t n;
    bool started = false;
    while ((n = xh_fr_batch(held, 100, 50, 64, active)) != 0) { if (!active) started = true; active = true; held -= n; given += n; }
    active = false;
    rounds += started;
    CHECK(held <= 150);
  }
  CHECK(rounds == 2 && held == 100 && given == 510);
  // Runs: sorted, consecutive pages merged, a duplicate given once.
  uint32_t pages[] = { 9, 3, 4, 5, 20, 8, 21, 5, 100 }, first[9], count[9];
  uint32_t runs = xh_fr_runs(pages, 9, first, count);
  CHECK(runs == 4 && first[0] == 3 && count[0] == 3 && first[1] == 8 && count[1] == 2 && first[2] == 20 && count[2] == 2 &&
        first[3] == 100 && count[3] == 1);
  uint32_t one[] = { 7 }, f1[1], c1[1];
  CHECK(xh_fr_runs(one, 1, f1, c1) == 1 && f1[0] == 7 && c1[0] == 1 && xh_fr_runs(one, 0, f1, c1) == 0);
  uint32_t many[256], fm[256], cm[256];
  for (uint32_t i = 0; i < 256; i++) many[i] = 1000 + (i * 37) % 256;    // every page of 1000..1255 once, shuffled
  CHECK(xh_fr_runs(many, 256, fm, cm) == 1 && fm[0] == 1000 && cm[0] == 256);
  CHECK(xh_fr_keep_per_queue(2048, 32) == 64 && xh_fr_keep_per_queue(2049, 32) == 65 && xh_fr_keep_per_queue(10, 0) == 10 &&
        xh_fr_keep_per_queue(1, 32) == 1);
  // The kernel's copy (kernel/patches/oneios-hosted/0058-free-page-report.patch adds osfmk/arm64/hosted/free_report.h)
  // is this header, line for line.
  bool skip;
  FILE *patch = kernel_patch("0058-free-page-report.patch", &skip), *ours = fopen("include/xnuhost/free_report.h", "r");
  CHECK((patch || skip) && ours);
  if (patch && ours) {
    char line[512], mine[512];
    bool in = false, same = true;
    unsigned lines = 0;
    while (fgets(line, sizeof line, patch)) {
      if (!strncmp(line, "diff --git", 10)) { if (in) break; in = strstr(line, "b/osfmk/arm64/hosted/free_report.h\n") != NULL; continue; }
      if (!in || line[0] != '+' || !strncmp(line, "+++", 3)) continue;
      lines++;
      if (!fgets(mine, sizeof mine, ours) || strcmp(line + 1, mine)) { same = false; break; }
    }
    CHECK(same && lines > 20 && !fgets(mine, sizeof mine, ours));
  }
  if (patch) fclose(patch);
  if (ours) fclose(ours);

  // 0066: the heap sort and its runs give what the insertion sort gave, for any order and with duplicates.
  uint32_t seed = 12345;
  for (unsigned round = 0; round < 200; round++) {
    uint32_t n = 1 + round * 5 % 1024, a[1024], b[1024], fa[1024], ca[1024], fb[1024], cb[1024];
    for (uint32_t i = 0; i < n; i++) {
      seed = seed * 1103515245u + 12345u;
      a[i] = b[i] = round % 3 == 0 ? (seed >> 8) % (n * 2) : round % 3 == 1 ? 5000 + i : 9000 - i;   // random, ascending, descending
    }
    uint32_t ra = n <= 256 ? xh_fr_runs(a, n, fa, ca) : 0, rb = xh_fr_sorted_runs(b, n, fb, cb);
    bool sorted = true;
    for (uint32_t i = 1; i < n; i++) sorted &= b[i - 1] <= b[i];
    CHECK(sorted);
    if (n <= 256) CHECK(ra == rb && !memcmp(fa, fb, ra * sizeof fa[0]) && !memcmp(ca, cb, ra * sizeof ca[0]));
    if (round % 3 != 0) CHECK(rb == 1 && cb[0] == n);   // n consecutive pages are one run
  }
  uint32_t dup[] = { 4, 4, 5, 3, 3, 9 }, fd[6], cd[6];
  CHECK(xh_fr_sorted_runs(dup, 6, fd, cd) == 2 && fd[0] == 3 && cd[0] == 3 && fd[1] == 9 && cd[1] == 1);
  CHECK(xh_fr_sorted_runs(dup, 0, fd, cd) == 0);
  // The batch: what is above keep, at most `most`, whole slices where it is cut.
  CHECK(xh_fr_batch_pages(0, 1024, 128) == 0 && xh_fr_batch_pages(50, 0, 128) == 0);
  CHECK(xh_fr_batch_pages(50, 1024, 128) == 50 && xh_fr_batch_pages(300, 1024, 128) == 300);
  CHECK(xh_fr_batch_pages(5000, 1024, 128) == 1024 && xh_fr_batch_pages(5000, 1000, 128) == 896);
  CHECK(xh_fr_batch_pages(5000, 64, 128) == 64);       // 0058's batch: smaller than a slice
  // Neighbours: ahead first, the run at most run_most pages with the cold page, never past the batch's room.
  uint32_t behind = 99;
  CHECK(xh_fr_neighbours(10, 10, 100, 256, &behind) == 10 && behind == 10);
  CHECK(xh_fr_neighbours(300, 300, 1000, 256, &behind) == 255 && behind == 0);
  CHECK(xh_fr_neighbours(100, 300, 1000, 256, &behind) == 100 && behind == 155);
  CHECK(xh_fr_neighbours(100, 300, 20, 256, &behind) == 20 && behind == 0);
  CHECK(xh_fr_neighbours(5, 5, 100, 1, &behind) == 0 && behind == 0);   // run 1: 0058's way
  CHECK(xh_fr_neighbours(5, 5, 0, 256, &behind) == 0 && behind == 0);
  // The kernel's copy (0066-free-page-runs.patch adds osfmk/arm64/hosted/free_report_runs.h) is this header.
  patch = kernel_patch("0066-free-page-runs.patch", &skip);
  ours = fopen("include/xnuhost/free_report_runs.h", "r");
  CHECK((patch || skip) && ours);
  if (patch && ours) {
    char line[512], mine[512];
    bool in = false, same = true;
    unsigned lines = 0;
    while (fgets(line, sizeof line, patch)) {
      if (!strncmp(line, "diff --git", 10)) { if (in) break; in = strstr(line, "b/osfmk/arm64/hosted/free_report_runs.h\n") != NULL; continue; }
      if (!in || line[0] != '+' || !strncmp(line, "+++", 3)) continue;
      lines++;
      if (!fgets(mine, sizeof mine, ours) || strcmp(line + 1, mine)) { same = false; break; }
    }
    CHECK(same && lines > 20 && !fgets(mine, sizeof mine, ours));
  }
  if (patch) fclose(patch);
  if (ours) fclose(ours);
}

// ---- the overlay mode: the bridges an Android app's sandbox can have, and the ones it leaves off -----------------
static xh_config overlay_args(const char *dir, const char *const *extra, unsigned n_extra, int *finish)
{
  xh_config c;
  char image[256], session[256];
  snprintf(image, sizeof image, "%s/image", dir);
  snprintf(session, sizeof session, "%s/overlay-session", dir);
  mkdir(session, 0700);
  const char *argv[40] = { "xnuhost", "--session-abi", "1", "--mode", "overlay", "--image", image, "--session", session, "--no-input" };
  unsigned n = 10;
  for (unsigned i = 0; i < n_extra && n < 39; i++) argv[n++] = extra[i];
  xh_config_defaults(&c);
  *finish = xh_config_args(&c, (int)n, (char **)argv) ? -2 : xh_config_finish(&c);
  return c;
}

static void test_overlay(const char *dir)
{
  xh_config c;
  int rc;
  // what the app starts: overlay, the screen and touch through the session folder; no wifi given
  const char *app[] = { "--set", "input-socket=1" };
  c = overlay_args(dir, app, 2, &rc);
  CHECK(rc == 0 && !strcmp(c.mode, "overlay") && c.bridges == 1 && c.input_socket && !c.input);
  CHECK(!strcmp(c.wifi, "off") && !c.wifi_given);                                       // wifi=auto is wlan0: off in the sandbox
  CHECK(!strcmp(c.display, "shm") && !*c.audio_helper && !*c.battery_dir);
  xh_bridge_set s = xh_bridge_set_for(&c);
  CHECK(s.overlay && s.audio && s.battery && s.brightness && s.haptics);
  CHECK(!s.cpu && !s.bluetooth && !s.thermal && !s.wlan && !s.camera && !s.baseband);
  char on[320], off[320];
  CHECK(xh_bridge_set_text(&s, true, on, sizeof on) == strlen(on) && strstr(on, "audio (the AAudio helper)") && strstr(on, "battery level") &&
        strstr(on, "session/brightness") && strstr(on, "session/haptic") && !strstr(on, "hostcap") && !strstr(on, "Bluetooth"));
  CHECK(xh_bridge_set_text(&s, false, off, sizeof off) == strlen(off) && strstr(off, "Bluetooth HAL") && strstr(off, "hostcap") && strstr(off, "wlan0") &&
        strstr(off, "baseband") && strstr(off, "CPU plan") && strstr(off, "camera") && !strstr(off, "audio") && !strstr(off, "battery"));
  // the app's cameras: only when the app says that it has them, and only in overlay mode by this setting
  const char *app_camera[] = { "--set", "camera-socket=1" };
  xh_config cam = overlay_args(dir, app_camera, 2, &rc);
  xh_bridge_set cs = xh_bridge_set_for(&cam);
  CHECK(rc == 0 && cam.camera_socket && !c.camera_socket && cs.camera && cs.audio && !cs.cpu);
  CHECK(xh_bridge_set_text(&cs, true, on, sizeof on) == strlen(on) && strstr(on, "session/camera.sock"));
  char small[12];
  CHECK(xh_bridge_set_text(&s, false, small, sizeof small) < sizeof small && strlen(small) < sizeof small);   // cut, still a string
  CHECK(xh_bridge_set_text(&s, false, small, 0) == 0);
  // the other modes: takeover has every bridge, bench none, bridges=0 none in any mode, bridges=1 in bench the takeover set
  xh_config t = c;
  strcpy(t.mode, "takeover");
  xh_bridge_set all = xh_bridge_set_for(&t);
  CHECK(!all.overlay && all.cpu && all.bluetooth && all.haptics && all.brightness && all.battery && all.thermal && all.wlan && all.audio && all.camera && all.baseband);
  CHECK(xh_bridge_set_text(&all, false, off, sizeof off) == 0 && !*off);                // nothing left off
  t.bridges = 0;
  xh_bridge_set none = xh_bridge_set_for(&t);
  CHECK(!none.audio && !none.battery && !none.brightness && !none.haptics && !none.cpu && !none.wlan && !none.thermal);
  t.bridges = 1;
  strcpy(t.mode, "bench");
  all = xh_bridge_set_for(&t);
  CHECK(all.cpu && all.wlan && all.audio && !all.overlay);
  t.bridges = 0;
  none = xh_bridge_set_for(&t);
  CHECK(!none.audio && !none.cpu);
  xh_config zero = c;
  zero.bridges = 0;                                                                     // overlay with bridges=0: none
  none = xh_bridge_set_for(&zero);
  CHECK(!none.audio && !none.battery && !none.brightness && !none.haptics && !none.overlay);
  const char *off_bridges[] = { "--set", "bridges=0" };
  c = overlay_args(dir, off_bridges, 2, &rc);
  CHECK(rc == 0 && c.bridges == 0 && !xh_bridge_set_for(&c).audio);
  // bench is as it was: no bridges by default, and wifi stays auto (nothing starts it there)
  {
    char image[256], session[256];
    snprintf(image, sizeof image, "%s/image", dir);
    snprintf(session, sizeof session, "%s/overlay-session", dir);
    char *bench[] = { "xnuhost", "--mode", "bench", "--image", image, "--session", session };
    xh_config_defaults(&c);
    CHECK(xh_config_args(&c, 7, bench) == 0 && xh_config_finish(&c) == 0 && c.bridges == 0 && !strcmp(c.wifi, "auto") && !xh_bridge_set_for(&c).audio);
  }
  // what needs root is refused in overlay, with a reason on stderr, and not found out at the guest's first use
  const char *wifi_auto[] = { "--set", "wifi=auto" }, *wifi_tap[] = { "--set", "wifi=tap" }, *bb_auto[] = { "--set", "baseband=auto" },
             *bt_hidl[] = { "--set", "bluetooth=hidl" }, *wifi_sim[] = { "--set", "wifi=sim" }, *wifi_off[] = { "--set", "wifi=off" },
             *sims[] = { "--set", "baseband=sim", "--set", "bluetooth=sim" };
  overlay_args(dir, wifi_auto, 2, &rc); CHECK(rc == -1);
  overlay_args(dir, wifi_tap, 2, &rc);  CHECK(rc == -1);
  overlay_args(dir, bb_auto, 2, &rc);   CHECK(rc == -1);
  overlay_args(dir, bt_hidl, 2, &rc);   CHECK(rc == -1);
  c = overlay_args(dir, wifi_sim, 2, &rc); CHECK(rc == 0 && !strcmp(c.wifi, "sim") && c.wifi_given);
  c = overlay_args(dir, wifi_off, 2, &rc); CHECK(rc == 0 && !strcmp(c.wifi, "off") && c.wifi_given);
  c = overlay_args(dir, sims, 4, &rc);     CHECK(rc == 0 && !strcmp(c.baseband, "sim") && !strcmp(c.bluetooth, "sim"));   // no root either
  // the helper's path: audio-helper=, else beside the executable in overlay, else <runtime>/bin/oneios-audio
  char path[300];
  const char *exe = "/data/app/~~x/com.asoft.ios.dev-y/lib/arm64/libxnuhost.so";
  c = overlay_args(dir, app, 2, &rc);
  CHECK(xh_audio_helper_path(&c, exe, path, sizeof path) && !strcmp(path, "/data/app/~~x/com.asoft.ios.dev-y/lib/arm64/liboneiosaudio.so"));
  CHECK(!xh_audio_helper_path(&c, "xnuhost", path, sizeof path) && !*path);              // no folder in the executable's name
  CHECK(!xh_audio_helper_path(&c, NULL, path, sizeof path));
  CHECK(!xh_audio_helper_path(&c, exe, path, 20));                                       // does not fit
  const char *given[] = { "--set", "audio-helper=/x/h" };
  c = overlay_args(dir, given, 2, &rc);
  CHECK(rc == 0 && xh_audio_helper_path(&c, exe, path, sizeof path) && !strcmp(path, "/x/h"));
  strcpy(t.mode, "takeover");
  *t.audio_helper = 0;
  strcpy(t.runtime, "/data/local/tmp/oneios/runtime");
  CHECK(xh_audio_helper_path(&t, exe, path, sizeof path) && !strcmp(path, "/data/local/tmp/oneios/runtime/bin/oneios-audio"));
  *t.runtime = 0;
  CHECK(!xh_audio_helper_path(&t, exe, path, sizeof path));
  // battery-dir=
  const char *battery[] = { "--set", "battery-dir=/x/power_supply" };
  c = overlay_args(dir, battery, 2, &rc);
  CHECK(rc == 0 && !strcmp(c.battery_dir, "/x/power_supply"));
  // wifi=user, the NAT'ed Wi-Fi an app can have: no root; the host's nameservers come as an option (the app reads them from ConnectivityManager)
  uint32_t d[3] = { 9, 9, 9 };
  CHECK(xh_parse_dns("1.1.1.1", d) == 0 && d[0] == 0x01010101 && !d[1] && !d[2]);
  CHECK(xh_parse_dns("192.168.1.1,8.8.8.8,9.9.9.9", d) == 0 && d[0] == 0xc0a80101 && d[1] == 0x08080808 && d[2] == 0x09090909);
  uint32_t keep[3] = { 7, 8, 9 };
  CHECK(xh_parse_dns("", keep) == -1 && xh_parse_dns("1.1.1.1,", keep) == -1 && xh_parse_dns(",1.1.1.1", keep) == -1 && xh_parse_dns("1.1.1", keep) == -1 &&
        xh_parse_dns("0.0.0.0", keep) == -1 && xh_parse_dns("a.b.c.d", keep) == -1 && xh_parse_dns("::1", keep) == -1 && xh_parse_dns("1.1.1.1 2.2.2.2", keep) == -1 &&
        xh_parse_dns("1.1.1.1,2.2.2.2,3.3.3.3,4.4.4.4", keep) == -1 && keep[0] == 7 && keep[1] == 8 && keep[2] == 9);          // nothing changed
  const char *user[] = { "--set", "wifi=user", "--set", "wifi-dns=192.168.1.1,8.8.8.8", "--set", "wifi-ssid=ASoftware-NAT" };
  c = overlay_args(dir, user, 6, &rc);
  CHECK(rc == 0 && !strcmp(c.wifi, "user") && c.wifi_given && c.wifi_dns[0] == 0xc0a80101 && c.wifi_dns[1] == 0x08080808 && !c.wifi_dns[2] &&
        !strcmp(c.wifi_ssid, "ASoftware-NAT"));
  CHECK(xh_bridge_set_for(&c).overlay && !xh_bridge_set_for(&c).wlan);                   // wifi=user needs none of the root bridges
  const char *user_only[] = { "--set", "wifi=user" };
  c = overlay_args(dir, user_only, 2, &rc);
  CHECK(rc == 0 && !c.wifi_dns[0] && !*c.wifi_ssid);                                    // the bridge's defaults: 8.8.8.8, 1.1.1.1, "ASoftware"
  const char *dns_bad[] = { "--set", "wifi-dns=1.1.1" }, *ssid_empty[] = { "--set", "wifi-ssid=" },
             *ssid_long[] = { "--set", "wifi-ssid=012345678901234567890123456789012" };
  overlay_args(dir, dns_bad, 2, &rc);    CHECK(rc == -2);
  overlay_args(dir, ssid_empty, 2, &rc); CHECK(rc == -2);
  overlay_args(dir, ssid_long, 2, &rc);  CHECK(rc == -2);
  // outside overlay: takeover keeps wifi=auto as its default, user is an ordinary choice there too
  strcpy(t.mode, "takeover");
  CHECK(xh_config_set(&t, "wifi", "user") == 0 && !strcmp(t.wifi, "user") && xh_config_set(&t, "wifi", "nat") != 0 && !strcmp(t.wifi, "user"));
}


// ---- the port file: the setting, its refusals, and the panel numbers as the last resort -----------------
static void put_file(const char *path, const char *text)
{
  FILE *f = fopen(path, "w");
  if (f) { fputs(text, f); fclose(f); }
}

// Runs xh_config_args + xh_config_finish with this command line, with stderr kept in `said`.
static int port_run(xh_config *c, const char *image, const char *const *extra, unsigned n_extra, char *said, size_t size)
{
  char err[300];
  const char *argv[40] = { "xnuhost", "--image", image };
  unsigned n = 3;
  for (unsigned i = 0; i < n_extra && n < 39; i++) argv[n++] = extra[i];
  snprintf(err, sizeof err, "%s.stderr", image);
  if (!freopen(err, "w", stderr)) return -9;
  xh_config_defaults(c);
  int rc = xh_config_args(c, (int)n, (char **)argv) ? -2 : xh_config_finish(c);
  fflush(stderr);
  if (!freopen("/dev/null", "w", stderr)) return -9;
  FILE *f = fopen(err, "r");
  size_t got = f ? fread(said, 1, size - 1, f) : 0;
  said[got] = 0;
  if (f) fclose(f);
  return rc;
}

static void test_config_port(const char *dir)
{
  char image[256], path[300], port[300], said[2048];
  snprintf(image, sizeof image, "%s/portimg", dir);
  mkdir(image, 0700);
  static const char *const files[] = { "kernel.kc", "os.img" };
  for (unsigned i = 0; i < 2; i++) { snprintf(path, sizeof path, "%s/%s", image, files[i]); put_file(path, "x"); }
  snprintf(port, sizeof port, "%s/port.conf", dir);
  xh_config c;
  xh_panel_mode mode;
  const char *golden = "../bridges/tests/golden-s25.port.conf";
  if (access(golden, R_OK)) golden = "bridges/tests/golden-s25.port.conf";
  CHECK(access(golden, R_OK) == 0);

  // no port setting, in any mode: nothing is loaded and nothing changes (the fixed panel, scale 3)
  br_port_clear();
  CHECK(port_run(&c, image, NULL, 0, said, sizeof said) == 0 && !*c.port && !br_port_loaded());
  CHECK(c.port_width == 0 && c.port_height == 0 && c.port_hz == 0 && c.port_scale == 0 && c.scale == 3 && !*said);
  mode = xh_display_mode(&c, NULL);
  CHECK(mode.width == XH_PANEL_WIDTH && mode.height == XH_PANEL_HEIGHT && mode.hz == XH_PANEL_HZ && mode.width == 1440 && mode.height == 3120 && mode.hz == 120);
  CHECK(xh_panel_fallback(&c).width == 1440 && xh_panel_fallback(&c).height == 3120 && xh_panel_fallback(&c).hz == 120);
  int rc;
  xh_config o = overlay_args(dir, NULL, 0, &rc);
  CHECK(rc == 0 && !*o.port && !br_port_loaded() && o.port_width == 0 && o.scale == 3);
  CHECK(xh_display_mode(&o, NULL).width == 1440);

  // the usage text lists the new switch
  const char *help[] = { "--help" };
  CHECK(port_run(&c, image, help, 1, said, sizeof said) == -2 && strstr(said, "[--port FILE]"));
  // the three ways to give it: --port FILE, --set port=FILE, ASOFT_PORT
  put_file(port, "port.id=test/phone\npanel.width=1080\npanel.height=2400\npanel.hz=90\npanel.scale=2\n");
  const char *via_flag[] = { "--port", port };
  CHECK(port_run(&c, image, via_flag, 2, said, sizeof said) == 0 && !strcmp(c.port, port) && br_port_loaded() && !strcmp(br_port_path(), port));
  CHECK(c.port_width == 1080 && c.port_height == 2400 && c.port_hz == 90 && c.port_scale == 2 && c.scale == 2);
  CHECK(strstr(said, "port: ") && strstr(said, "5 settings for test/phone"));
  char pair[400];
  snprintf(pair, sizeof pair, "port=%s", port);
  const char *via_set[] = { "--set", pair };
  br_port_clear();
  CHECK(port_run(&c, image, via_set, 2, said, sizeof said) == 0 && !strcmp(c.port, port) && br_port_loaded() && c.port_width == 1080);
  br_port_clear();
  setenv("ASOFT_PORT", port, 1);
  CHECK(port_run(&c, image, NULL, 0, said, sizeof said) == 0 && !strcmp(c.port, port) && br_port_loaded() && c.port_hz == 90);
  const char *over_env[] = { "--port", golden };                           // the command line is applied after the environment
  CHECK(port_run(&c, image, over_env, 2, said, sizeof said) == 0 && !strcmp(c.port, golden) && c.port_width == 1440);
  unsetenv("ASOFT_PORT");
  CHECK(xh_config_set(&c, "port", "") == 0 && !*c.port);                    // empty clears it
  char too_long[600];
  memset(too_long, 'p', sizeof too_long - 1);
  too_long[sizeof too_long - 1] = 0;
  CHECK(xh_config_set(&c, "port", too_long) != 0);
  xh_config_defaults(&c);
  CHECK(!*c.port && c.port_width == 0);

  // the panel is the last resort: the display helper's or KMS's mode, then the command line's, come before it
  br_port_clear();
  CHECK(port_run(&c, image, via_flag, 2, said, sizeof said) == 0);
  mode = xh_display_mode(&c, NULL);
  CHECK(mode.width == 1080 && mode.height == 2400 && mode.hz == 90);                             // nothing readable: the port's
  xh_panel_mode native = { 1260, 2800, 144 };
  mode = xh_display_mode(&c, &native);
  CHECK(mode.width == 1260 && mode.height == 2800 && mode.hz == 144);                            // the panel's own mode wins
  native.hz = 0;
  CHECK(xh_display_mode(&c, &native).hz == 90 && xh_display_mode(&c, &native).width == 1260);    // a mode with no rate: the port's rate
  native.hz = 400;
  CHECK(xh_display_mode(&c, &native).hz == 90);
  const char *forced[] = { "--port", port, "--width", "1000", "--height", "2000", "--hz", "60", "--scale", "3" };
  CHECK(port_run(&c, image, forced, 10, said, sizeof said) == 0 && c.scale == 3);                // --scale wins over panel.scale
  mode = xh_display_mode(&c, &native);
  CHECK(mode.width == 1000 && mode.height == 2000 && mode.hz == 60);                             // the command line wins over everything
  mode = xh_display_mode(&c, NULL);
  CHECK(mode.width == 1000 && mode.height == 2000 && mode.hz == 60);
  // a port that gives part of the panel: the fixed numbers fill the rest
  put_file(port, "panel.width=1000\n");
  br_port_clear();
  CHECK(port_run(&c, image, via_flag, 2, said, sizeof said) == 0 && c.scale == 3);
  mode = xh_display_mode(&c, NULL);
  CHECK(mode.width == 1000 && mode.height == XH_PANEL_HEIGHT && mode.hz == XH_PANEL_HZ);
  // the image set's own scale and size win over the port's (the port is the last resort there too)
  char image2[256];
  snprintf(image2, sizeof image2, "%s/portimg2", dir);
  mkdir(image2, 0700);
  for (unsigned i = 0; i < 2; i++) { snprintf(path, sizeof path, "%s/%s", image2, files[i]); put_file(path, "x"); }
  snprintf(path, sizeof path, "%s/xnuhost.conf", image2);
  put_file(path, "scale=3\nwidth=900\nport=/nonexistent/from-the-image-set\n");              // an image set does not name the phone's port
  put_file(port, "panel.width=1080\npanel.height=2400\npanel.hz=90\npanel.scale=2\n");
  br_port_clear();
  CHECK(port_run(&c, image2, via_flag, 2, said, sizeof said) == 0 && c.scale == 3 && c.width == 900 && !strcmp(c.port, port) && br_port_loaded());
  mode = xh_display_mode(&c, NULL);
  CHECK(mode.width == 900 && mode.height == 2400 && mode.hz == 90);
  br_port_clear();
  CHECK(port_run(&c, image2, NULL, 0, said, sizeof said) == 0 && !*c.port && !br_port_loaded());     // alone, the image set's port= does nothing
  // numbers out of range, and a scale the engine does not take: said, and the fixed numbers are used
  put_file(port, "panel.width=100\npanel.height=9000\npanel.hz=300\npanel.scale=4\n");
  br_port_clear();
  CHECK(port_run(&c, image, via_flag, 2, said, sizeof said) == 0 && c.port_width == 0 && c.port_height == 0 && c.port_hz == 0 && c.port_scale == 0 && c.scale == 3);
  CHECK(strstr(said, "panel.scale=4") && strstr(said, "panel.width") && strstr(said, "panel.hz"));
  mode = xh_display_mode(&c, NULL);
  CHECK(mode.width == 1440 && mode.height == 3120 && mode.hz == 120);
  put_file(port, "panel.width=\npanel.scale=\n");                                                // empty: the fixed ones
  br_port_clear();
  CHECK(port_run(&c, image, via_flag, 2, said, sizeof said) == 0 && c.port_width == 0 && c.scale == 3);
  put_file(port, "panel.scale=1\n");
  br_port_clear();
  CHECK(port_run(&c, image, via_flag, 2, said, sizeof said) == 0 && c.scale == 3 && strstr(said, "panel.scale=1"));
  // the golden file gives the numbers the engine had fixed in its code
  br_port_clear();
  const char *via_golden[] = { "--port", golden };
  CHECK(port_run(&c, image, via_golden, 2, said, sizeof said) == 0 && br_port_loaded() && br_port_count() == 58 && !strstr(said, "not a setting"));
  CHECK(c.port_width == 1440 && c.port_height == 3120 && c.port_hz == 120 && c.port_scale == 3 && c.scale == 3);
  mode = xh_display_mode(&c, NULL);
  CHECK(mode.width == XH_PANEL_WIDTH && mode.height == XH_PANEL_HEIGHT && mode.hz == XH_PANEL_HZ);
  CHECK(strstr(said, "58 settings for samsung/pa3q"));
  // the overlay mode loads it only when it is given
  const char *app_port[] = { "--port", port };
  put_file(port, "panel.width=1080\n");
  br_port_clear();
  o = overlay_args(dir, app_port, 2, &rc);
  CHECK(rc == 0 && br_port_loaded() && o.port_width == 1080 && !strcmp(o.mode, "overlay") && o.bridges == 1);
  br_port_clear();

  // a file that is not a port file refuses the start, with the line
  static const struct { const char *text, *want; } bad[] = {
    { "panel.width=1440\nbogus\n", "line 2: not key=value" }, { "panel.width=1440", "line 1: no end of line" }, { "Panel.width=1\n", "line 1: bad key" },
    { "panel.width=1 1\n", "line 1: bad character" }, { "a.b=1\na.b=2\n", "line 2: duplicate key" }, { "panel.width=1\n\n", "line 2: empty line" },
    { "port.format=3\n", "another version" }, { "", "empty file" },
  };
  for (unsigned i = 0; i < sizeof bad / sizeof *bad; i++) {
    put_file(port, bad[i].text);
    br_port_clear();
    CHECK(port_run(&c, image, via_flag, 2, said, sizeof said) == -1 && strstr(said, bad[i].want) && strstr(said, port) && !br_port_loaded());
    o = overlay_args(dir, app_port, 2, &rc);
    CHECK(rc == -1 && !br_port_loaded());
  }
  snprintf(path, sizeof path, "%s/no-such-port.conf", dir);
  const char *missing[] = { "--port", path };
  CHECK(port_run(&c, image, missing, 2, said, sizeof said) == -1 && strstr(said, "cannot read") && !br_port_loaded());
  // an unknown key is named once and ignored
  put_file(port, "panel.width=1080\nbrand.new=1\n");
  CHECK(port_run(&c, image, via_flag, 2, said, sizeof said) == 0 && strstr(said, "brand.new is not a setting this engine knows") && c.port_width == 1080);
  br_port_clear();
}

// ---- an iOS 16 userland (20H392) on the 24A446 kernel: everything is keyed by the image set's build ----------------------------------------
static void test_ios7(void)
{
  char args[1024] = "-v oneios-hid16=0", small[60] = "-v";
  CHECK(xh_ios7_boot_args("20H392", args, sizeof args) == 0 && !strcmp(args, "-v oneios-hid16=0"));
  CHECK(xh_ios7_boot_args("11D257", args, sizeof args) == 10 && strstr(args, "-v oneios-hid16=0 ") == args && !strstr(args, "oneios-hid16=1") &&
        strstr(args, " oneios-mac-exec-skip=mediaserverd,librariand,xpcd"));
  CHECK(xh_ios7_boot_args("11D257", args, sizeof args) == 0);                       // a second time: nothing
  CHECK(xh_ios7_boot_args("11D257", small, sizeof small) == -1 && strlen(small) < sizeof small);
  args[0] = 0;
  CHECK(xh_ios7_boot_args("11D257", args, sizeof args) == 11 && args[0] == 'o');
  // the list of a newer launchd's jobs makes room, wherever it stands; a word that only ends like it stays
  strcpy(args, "-v oneios-disable-jobs=com.apple.imagent,com.apple.carkitd x-oneios-disable-jobs=1 oneios-disable-jobs=a");
  CHECK(xh_ios7_boot_args("11D257", args, sizeof args) == 11 && !strncmp(args, "-v x-oneios-disable-jobs=1 oneios-legacy", 40) && !strstr(args, "imagent") && !strstr(args, "=a "));
  strcpy(args, "-v oneios-disable-jobs=a");
  CHECK(xh_ios7_boot_args("20H392", args, sizeof args) == 0 && !strcmp(args, "-v oneios-disable-jobs=a"));
  // what the app gives on a phone (the longest zone name) fits, with the timebase word that comes after
  snprintf(args, sizeof args, "%s", "debug=0x14e serial=3 -v kt_fixed_zones=120 -no_slto_panic ml-timeout-lock-panic-scale=40 tlto_us=0 armcpu-self-ipi=1 armcpu-spi-ipi=1 use_contiguous_hint=0 interrupt-masked-debug-mode=0 "
           "sched_preemption_disable_debug_mode=0 wdt=-1 sheng-smp=1 oneios-data-wait=3000 asoft-display-ready=1 asoft-timezone=America/Argentina/ComodRivadavia asoft-exec-log=1 asoft-exit-log=1 asoft-display-ppi=326 "
           "iosurface_debug=0x14 oneios-grant=configd:com.apple.networking.ionetworkstack.user-client native-source-storage=1 vgpu-3d=1 droidvm-gpu-metal=1 oneios-gpu-metal=1 asoft-memlimit=backboardd:900,*:96 "
           "offline-legacy-unit-scale=2 sheng-vsync=60");
  CHECK(xh_baseband_boot_args(args, sizeof args, false) == 0 && xh_ios7_boot_args("11D257", args, sizeof args) == 10 && xh_timebase_boot_args(args, sizeof args, 24000000) == 0 &&
        xh_boot_utc_args(args, sizeof args, 1798007719, 833604ull * 19200000 + 5, 19200000) == 0 && strstr(args, " asoft-boot-utc=1797174115"));
  { char full[24] = "-v 0123456789", none[40] = ""; CHECK(xh_boot_utc_args(full, sizeof full, 100, 0, 1) == -1 && !strcmp(full, "-v 0123456789") && xh_boot_utc_args(none, sizeof none, 5, 60, 10) == 0 && !*none &&
      xh_boot_utc_args(none, sizeof none, 100, 60, 10) == 0 && !strcmp(none, "asoft-boot-utc=94") && xh_boot_utc_args(none, sizeof none, 100, 0, 10) == 0 && !strcmp(none, "asoft-boot-utc=94")); }
  // the three places of the kernel, among other words
  static uint32_t image[900], want[900];
  const uint32_t name[] = { 0x385ffd09u, 0x7100bd3fu, 0x54ffffa1u, 0x94001234u, 0xf9003be0u, 0xf9402be8u };
  const uint32_t grant[] = { 0xd00016b5u, 0xb94956b6u, 0x7100fedfu, 0x54001a4cu, 0xf0ffafa1u, 0x91070421u, 0xaa0003f4u, 0x52800062u, 0x97e87ac8u, 0x35001980u, 0x110006c8u };
  for (unsigned i = 0; i < 600; i++) image[i] = 0xd503201fu;
  memcpy(image + 7, name, sizeof name);
  memcpy(image + 100, grant, sizeof grant);
  image[100 + 9 + 0xcc] = 0x52800000u;
  image[85] = 0x360006c0u;
  const uint32_t platform[] = { 0xaa1603e0u, 0xd73f0918u, 0xaa0003e1u, 0xd2c28028u, 0x8a080008u, 0xd2c08009u };
  memcpy(image + 450, platform, sizeof platform);
  static const char hid[] = "<string>IOHIDEventService</string><key>7DDEECA8-A7B4-11DA-8A0E-0014519758EF</key><key>FA12FA38-6F1A-11D4-BA0C-0005028F18D5</key><string>IOHIDEventServiceUserClient</string>",
                    device[] = "<string>IOHIDDevice</string><key>FA12FA38-6F1A-11D4-BA0C-0005028F18D5</key><string>IOHIDLibUserClient</string>";
  memcpy(image + 610, hid, sizeof hid);
  memcpy(image + 860, device, sizeof device);
  memcpy(want, image, sizeof image);
  CHECK(xh_ios7_kernel("20H392", image, sizeof image) == 0 && xh_ios7_kernel(NULL, image, sizeof image) == 0 && !memcmp(image, want, sizeof image));
  CHECK(xh_ios7_kernel("11D257", image, sizeof image) == 1 && image[10] == 0xd2800000u && image[451] == 0xd2800000u);
  image[451] = want[451];
  char *type = strstr((char *)(image + 610), "0516B563-B15B-11DA-96EB-0014519758EF</key>");
  CHECK(type && strstr((char *)(image + 860), "FA12FA38"));             // the event service's list, not the device's
  if (type) memcpy(type, "FA12FA38-6F1A-11D4-BA0C-0005028F18D5", 36);
  // the new code's way out: the epilogue after `mov w0, #0`; its table; a list that is not "*" comes here too
  CHECK(115 + (image[115] & 0x3ffffff) == 100 + 9 + 0xcc + 1 && image[115] >> 26 == 5 && !memcmp(image + 116, "IOSurfacIOPMroot", 16));
  CHECK(85 + (image[85] >> 5 & 0x3fff) == 88 && image[85] >> 24 == 0x36);
  image[85] = want[85];
  image[10] = want[10];
  memcpy(image + 100, want + 100, 28 * 4);
  CHECK(!memcmp(image, want, sizeof image));                          // nothing else moved
  memcpy(image + 400, name, sizeof name);                             // one of them twice, or not there: nothing is changed
  memcpy(want, image, sizeof image);
  CHECK(xh_ios7_kernel("11D257", image, sizeof image) == -1 && !memcmp(image, want, sizeof image));
  image[400] = image[451] = 0;                                        // the platform's verdict is not there
  memcpy(want, image, sizeof image);
  CHECK(xh_ios7_kernel("11D257", image, sizeof image) == -1 && !memcmp(image, want, sizeof image));
  image[451] = platform[1];
  image[7] = 0;
  memcpy(want, image, sizeof image);
  CHECK(xh_ios7_kernel("11D257", image, sizeof image) == -1 && !memcmp(image, want, sizeof image) && xh_ios7_kernel("11D257", image, 8) == -1);
}

static void test_ios16_kernel(void)
{
  static uint32_t image[400], want[400];
  const uint32_t platform[] = { 0xaa1603e0u, 0xd73f0918u, 0xaa0003e1u, 0xd2c28028u, 0x8a080008u, 0xd2c08009u };
  for (unsigned i = 0; i < 400; i++) image[i] = 0xd503201fu;
  memcpy(image + 100, platform, sizeof platform);
  image[121] = 0x35000ba8u; image[122] = 0xb4000ad5u; image[208] = 0xf9400fe8u;
  memcpy(want, image, sizeof image);
  CHECK(xh_ios16_kernel("11D257", image, sizeof image) == 0 && xh_ios16_kernel("24A446", image, sizeof image) == 0 && xh_ios16_kernel(NULL, image, sizeof image) == 0 &&
        !memcmp(image, want, sizeof image));
  CHECK(xh_ios16_kernel("20H392", image, sizeof image) == 1 && image[101] == 0xd2800000u && image[122] == 0x14000056u);
  image[101] = want[101]; image[122] = want[122];
  CHECK(!memcmp(image, want, sizeof image));                          // nothing else moved
  image[101] = 0xd63f0100u;                                           // the call in a kernel depac has made plain
  CHECK(xh_ios16_kernel("20H392", image, sizeof image) == 1 && image[101] == 0xd2800000u && image[122] == 0x14000056u);
  image[101] = want[101]; image[122] = want[122];
  CHECK(xh_ios16_kernel("20H392", image, 208 * 4) == -1 && xh_ios16_kernel("20H392", image, 8) == -1 && !memcmp(image, want, sizeof image));    // cut off
  image[208] = 0; memcpy(want, image, sizeof image);                  // the way behind is another
  CHECK(xh_ios16_kernel("20H392", image, sizeof image) == -1 && !memcmp(image, want, sizeof image));
  image[208] = 0xf9400fe8u; memcpy(image + 300, platform, sizeof platform); memcpy(want, image, sizeof image);     // twice
  CHECK(xh_ios16_kernel("20H392", image, sizeof image) == -1 && !memcmp(image, want, sizeof image));
}

static void test_ios16(void)
{
  // the breakpoint message: not read at all unless boot() said an iOS 16 build; then only text with a known prefix
  xh_tasks_brk_text(false);
  CHECK(!xh_brk_text_wanted());
  xh_tasks_brk_text(true);
  CHECK(xh_brk_text_wanted());
  xh_tasks_brk_text(false);
  {
    char t1[0xa1] = "XPC API Misuse: Dropped last reference", t2[0xa1] = "BUG IN CLIENT OF LIBDISPATCH: Assertion failed", t3[0xa1] = "/private/var/mobile/secret.txt typed words",
         t4[0xa1] = "xpc API Misuse", t5[0xa1] = "XPC API", t6[0xa1] = "XPC API Misuse\x01hidden";
    CHECK(xh_brk_text_pick(t1, 0x40) == strlen("XPC API Misuse: Dropped last reference"));
    CHECK(xh_brk_text_pick(t2, 0x60) == strlen("BUG IN CLIENT OF LIBDISPATCH: Assertion failed"));
    CHECK(xh_brk_text_pick(t3, 0x60) == 0 && xh_brk_text_pick(t4, 0x20) == 0 && xh_brk_text_pick(t5, 0x20) == 0);
    CHECK(xh_brk_text_pick(t6, 0x20) == strlen("XPC API Misuse"));      // cut at the first unprintable byte
  }
  char args[1024], before[1024], added[512];
  unsigned skipped, nfix;
  // Another build (iOS 27, watchOS, a bench folder with none): not one byte changes, in the boot arguments or the fixup list.
  const char *others[] = { "24A446", "24B156", "24S118", "20F66", "20H391", "", NULL };
  for (unsigned i = 0; i < sizeof others / sizeof *others; i++) {
    snprintf(args, sizeof args, "-v debug=0x14e oneios-disable-jobs=com.apple.accessibility.axassetsd,com.apple.imagent");
    memcpy(before, args, sizeof args);
    CHECK(xh_ios16_boot_args(others[i], args, sizeof args, added, sizeof added, &skipped) == 0 && !memcmp(args, before, sizeof args) && !*added && !skipped);
    char list[200] = "a.01,1,aa,bb";
    unsigned n = (unsigned)strlen(list) + 1;
    memcpy(list + n, "x", 2);
    CHECK(xh_ios16_fixups(others[i], list, n, sizeof list) == n && !xh_ios16_build(others[i]));
  }
  CHECK(xh_ios16_boot_args(NULL, args, sizeof args, added, sizeof added, &skipped) == 0 && !memcmp(args, before, sizeof args) && !xh_ios16_build(NULL));
  CHECK(xh_ios16_build("20H392") && !strcmp(XH_IOS16_BUILD, "20H392"));
  // 20H392: the switches the kernel patches 0140-0150 read, each once; a switch that is named stays as it is
  snprintf(args, sizeof args, "-v oneios-gpu-metal=1 ool_port_array_enforced=1");
  CHECK(xh_ios16_boot_args("20H392", args, sizeof args, added, sizeof added, &skipped) == 0);
  CHECK(strstr(args, " oneios-legacy-registered-ports=1") && strstr(args, " oneios-hid16=1") &&
        strstr(args, " oneios-mac-exec-skip=mediaserverd,TVRemoteConnectionService") && strstr(args, " oneios-ls-keep=3") &&
        strstr(args, " oneios-grant=configd:com.apple.networking.ionetworkstack.user-client"));
  // 0145 converts a touch element inside the queue's data-available notification: IOHIDFamily's own switch makes the touch screen's queue
  // (page 0x0d usage 4) send one at every event, else an element written to a non-empty queue reaches backboardd unconverted (stuck gesture)
  CHECK(strstr(args, " hidq_force_usage_pair=0xd0004") && strstr(added, "hidq_force_usage_pair"));
  CHECK(strstr(args, "oneios-gpu-metal=1") && !strstr(args, "oneios-gpu-metal=0") && strstr(args, "ool_port_array_enforced=1") && !strstr(args, "ool_port_array_enforced=0"));
  // launchd's extension watchdog is off (launchd_disable_all_timeouts=1), and the word is the FIRST of the line: launchd reads kern.bootargs,
  // which the kernel clips (0151) to what the reader asks for: launchd's first read has 128 bytes and is not told ENOMEM, so only the first 127 characters count
  CHECK(!strncmp(args, "launchd_disable_all_timeouts=1 -v oneios-gpu-metal=1 ool_port_array_enforced=1 ", 31 + 48) && strstr(added, "oneios-hid16") &&
        strstr(added, "launchd_disable_all_timeouts") && !strstr(added, "oneios-gpu-metal"));
  { char named[1024] = "-v launchd_disable_all_timeouts=0";                // a conf or --set that names it keeps its value
    CHECK(xh_ios16_boot_args("20H392", named, sizeof named, added, sizeof added, &skipped) == 0 && !strstr(named, "launchd_disable_all_timeouts=1") &&
          !strncmp(named, "-v launchd_disable_all_timeouts=0 ", 34) && !strstr(added, "launchd_disable_all_timeouts")); }
  // the idle jobs share the 607 characters of kern.bootargs with the switches (the owner-hide-vmm list takes 54): the most useful come first, the last may not fit
  CHECK(strstr(args, " oneios-disable-jobs=com.apple.accessibility.axassetsd,com.apple.suggestd,") && skipped <= 4 && strstr(added, "oneios-disable-jobs"));   // launchd_disable_all_timeouts=1 (31 characters) took the room of the last idle job or two
  CHECK(strlen(args) <= 607);
  CHECK(strlen(strstr(args, "oneios-disable-jobs=") + 20) < 256 - 1);
  // IsVirtualDevice is answered "no" to the two radio daemons that build a QMI client (locationd, WirelessRadioManagerd: libxpc's misuse abort otherwise)
  CHECK(strstr(args, " owner-hide-vmm=locationd,WirelessRadioManagerd") && strstr(added, "owner-hide-vmm"));
  { char hide[1024]; snprintf(hide, sizeof hide, "-v owner-hide-vmm=CommCenter,locationd");
    CHECK(xh_ios16_boot_args("20H392", hide, sizeof hide, added, sizeof added, &skipped) == 0 && strstr(hide, "owner-hide-vmm=CommCenter,locationd,WirelessRadioManagerd ") && !strstr(hide, "owner-hide-vmm=CommCenter,locationd,WirelessRadioManagerd,")); }
  // a second call adds nothing
  memcpy(before, args, sizeof args);
  CHECK(xh_ios16_boot_args("20H392", args, sizeof args, added, sizeof added, &skipped) == 0 && !memcmp(args, before, sizeof args) && !*added);
  // the kernel's disable-jobs list holds 255 characters: with the baseband's four jobs already there only some of the idle jobs fit
  snprintf(args, sizeof args, "-v");
  CHECK(xh_baseband_boot_args(args, sizeof args, false) == 0);
  CHECK(xh_ios16_boot_args("20H392", args, sizeof args, added, sizeof added, &skipped) == 0 && skipped > 0 && skipped < 8);
  { const char *v = strstr(args, "oneios-disable-jobs=") + 20; size_t n = strcspn(v, " "); CHECK(n <= 255 && n > 118 && strstr(v, "com.apple.imagent") && strstr(v, "com.apple.suggestd")); }
  // a long line (boot i2: 903 characters; watchdogd reads kern.bootargs into 608 bytes): the kernel clips it (0151), the baseband's jobs go first
  snprintf(args, sizeof args, "debug=0x14e serial=3 -v kt_fixed_zones=120 -no_slto_panic ml-timeout-lock-panic-scale=40 tlto_us=0 armcpu-self-ipi=1 armcpu-spi-ipi=1 "
           "use_contiguous_hint=0 interrupt-masked-debug-mode=0 sched_preemption_disable_debug_mode=0 wdt=-1 sheng-smp=1 oneios-data-wait=3000  asoft-display-ppi=458 "
           "offline-legacy-unit-scale=3 sheng-vsync=60");
  CHECK(xh_baseband_boot_args(args, sizeof args, false) == 0 && xh_ios16_boot_args("20H392", args, sizeof args, added, sizeof added, &skipped) == 0);
  CHECK(strstr(args, "oneios-hid16=1") && strstr(args, "asoft-bootargs-clip=1") && strstr(args, "oneios-disable-jobs=com.apple.accessibility.axassetsd"));
  CHECK(!strncmp(args, "launchd_disable_all_timeouts=1 debug=0x14e", 42) && strstr(args, "launchd_disable_all_timeouts=1") + 30 - args < 127);   // inside the 127 characters launchd sees
  // no room: nothing is changed
  snprintf(args, sizeof args, "-v");
  CHECK(xh_ios16_boot_args("20H392", args, 60, added, sizeof added, &skipped) == -1 && !strcmp(args, "-v"));
  // the text fixups: three, once, after what is there, each only where the original bytes match (the kernel's check)
  char list[1024] = "file.01,10,aa,bb";
  unsigned n = (unsigned)strlen(list) + 1, len = xh_ios16_fixups("20H392", list, n, sizeof list);
  CHECK(len == n + 67 + 53 + 31 && !strcmp(list + n, "dyld_shared_cache_arm64.07,a162c,e30302aa48462490,000080d2c0035fd6"));
  CHECK(!strcmp(list + n + 67, "dyld_shared_cache_arm64.03,15e1154,e8279f1a,28008052") && !strcmp(list + n + 67 + 53, "keybagd,cf5c,600000b4,1f2003d5") && list[len - 1] == 0);
  CHECK(xh_ios16_fixups("20H392", list, len, sizeof list) == len);                    // the image's xnuhost.conf may carry them: no second copy
  CHECK(xh_ios16_fixups("20H392", list, n, n + 100) == n + 67);                       // as many as fit, in order
  // the one call: another build leaves the whole configuration byte for byte as it was (iOS 27, watchOS, a bench folder)
  {
    static xh_config a, b;
    xh_config_defaults(&a);
    strcpy(a.boot_args, "-v debug=0x14e");
    strcpy(a.text_fixups, "x.01,1,aa,bb");
    a.text_fixups_length = 13;
    memcpy(&b, &a, sizeof a);
    const char *builds[] = { "24A446", "24S118", "", NULL };
    for (unsigned i = 0; i < 4; i++) {
      unsigned fx = 9;
      CHECK(xh_ios16_apply(builds[i], &b, &fx, added, sizeof added, &skipped) == 0 && fx == 0 && !*added && !memcmp(&a, &b, sizeof a));
    }
    CHECK(xh_ios16_apply("20H392", &b, &nfix, added, sizeof added, &skipped) == 0 && nfix == 3 && b.text_fixups_length == 13 + 67 + 53 + 31);
    CHECK(strstr(b.boot_args, " ool_port_array_enforced=0") && strstr(b.boot_args, " oneios-legacy-registered-ports=1") && strstr(b.boot_args, " allow_legacy_mach_msg=1"));
    memcpy(&b, &a, sizeof a);
    b.ios16_fixup = 0;                                                  // ios16-fixup=0: the boot arguments, no fixups
    CHECK(xh_ios16_apply("20H392", &b, &nfix, added, sizeof added, &skipped) == 0 && nfix == 0 && b.text_fixups_length == 13 && strstr(b.boot_args, "oneios-hid16=1"));
  }
  // the Metal variant (image set with <kernel>.gpuaddon and gpu not 2d: main() sets ios16_metal): the accelerator is no longer turned off
  // (oneios-gpu-metal=0 beats droidvm-gpu-metal), and the words the Metal path reads from the engine's default list, which the conf's boot-args= line
  // replaces, are named; the 2D variant is the PC runs' line unchanged
  {
    static xh_config two, three, conf3;
    const char *base = "debug=0x14e serial=3 -v kt_fixed_zones=120 -no_slto_panic ml-timeout-lock-panic-scale=40 tlto_us=0 armcpu-self-ipi=1 armcpu-spi-ipi=1 "
        "use_contiguous_hint=0 interrupt-masked-debug-mode=0 sched_preemption_disable_debug_mode=0 wdt=-1 sheng-smp=1 oneios-data-wait=3000 "
        "asoft-timezone=Europe/Istanbul asoft-exec-log=1 asoft-exit-log=1 asoft-display-ppi=458 offline-legacy-unit-scale=3 sheng-vsync=60 ";
    xh_config_defaults(&two);
    strcpy(two.boot_args, base);
    memcpy(&three, &two, sizeof two);
    memcpy(&conf3, &two, sizeof two);
    three.ios16_metal = 1;
    CHECK(xh_ios16_apply("20H392", &two, &nfix, added, sizeof added, &skipped) == 0 && strstr(two.boot_args, " oneios-gpu-metal=0 ") && !strstr(two.boot_args, "vgpu-3d") &&
          !strstr(two.boot_args, "droidvm-gpu-metal") && !strstr(two.boot_args, "asoft-memlimit") && !strstr(two.boot_args, "droidvm-gpu-clients"));
    CHECK(xh_ios16_apply("20H392", &three, &nfix, added, sizeof added, &skipped) == 0 && !strstr(three.boot_args, "oneios-gpu-metal") && strstr(three.boot_args, " vgpu-3d=1") &&
          strstr(three.boot_args, " droidvm-gpu-metal=1") && strstr(three.boot_args, " native-source-storage=1") &&
          strstr(three.boot_args, " asoft-memlimit=backboardd:900,*:96 ") && !strstr(three.boot_args, "droidvm-gpu-clients") && !strstr(three.boot_args, "oneios-iouc") && strstr(three.boot_args, " oneios-legacy-registered-ports=1") &&
          strstr(three.boot_args, " owner-hide-vmm=locationd,WirelessRadioManagerd") && !strstr(added, "oneios-gpu-metal") && strstr(added, "vgpu-3d") && strlen(three.boot_args) < 1000);
    // the words a conf names stay as they are (no second copy), and a conf that names oneios-gpu-metal=0 itself keeps it
    snprintf(conf3.boot_args, sizeof conf3.boot_args, "%s vgpu-3d=1 droidvm-gpu-metal=1 native-source-storage=1 oneios-gpu-metal=0 asoft-memlimit=backboardd:300", base);
    conf3.ios16_metal = 1;
    CHECK(xh_ios16_apply("20H392", &conf3, &nfix, added, sizeof added, &skipped) == 0 && strstr(conf3.boot_args, "oneios-gpu-metal=0") && !strstr(strstr(conf3.boot_args, "vgpu-3d=1") + 1, "vgpu-3d") &&
          !strstr(strstr(conf3.boot_args, "asoft-memlimit=") + 1, "asoft-memlimit"));
    // the S25's line (2026-12-16): the base above with the baseband's switches (baseband=off) and Metal; it once ran out of the kernel's
    // 1024 bytes ("no room in the boot arguments", exit 2) when hidq_force_usage_pair came in. Room is left for the vsync lock's page.
    {
      static xh_config s25;
      xh_config_defaults(&s25);
      strcpy(s25.boot_args, base);
      s25.ios16_metal = 1;
      CHECK(xh_baseband_boot_args(s25.boot_args, sizeof s25.boot_args, false) == 0 && xh_ios16_apply("20H392", &s25, &nfix, added, sizeof added, &skipped) == 0 &&
            strstr(s25.boot_args, " hidq_force_usage_pair=0xd0004") && strlen(s25.boot_args) + 32 < sizeof s25.boot_args);   // 64 before launchd_disable_all_timeouts=1 came in (31 characters, first in the line); the vsync words are shorter than that
    }
    // 0.2.0's line on the S25 (2026-12-29): the set's xnuhost.conf (asoft-display-ready=1), the app's words with asoft-vm-16k=1, and what main()
    // adds before and after (the display's, the baseband's, asoft-cache-file=2, the vsync lock's page). It ended with exit 2. The longest zone too.
    {
      static const char *const zones[] = { "Europe/Istanbul", "America/Argentina/ComodRivadavia" };
      for (unsigned i = 0; i < 2; i++) {
        static xh_config s25;
        xh_config_defaults(&s25);
        snprintf(s25.boot_args, sizeof s25.boot_args, "debug=0x14e serial=3 -v kt_fixed_zones=120 -no_slto_panic ml-timeout-lock-panic-scale=40 tlto_us=0 armcpu-self-ipi=1 "
            "armcpu-spi-ipi=1 use_contiguous_hint=0 interrupt-masked-debug-mode=0 sched_preemption_disable_debug_mode=0 wdt=-1 sheng-smp=1 oneios-data-wait=3000 asoft-display-ready=1 "
            "asoft-timezone=%s asoft-exec-log=1 asoft-exit-log=1 asoft-display-ppi=458 asoft-vm-16k=1", zones[i]);
        s25.ios16_metal = 1;
        CHECK(xh_display_boot_args(s25.boot_args, sizeof s25.boot_args, 3, 60) == 0 && xh_baseband_boot_args(s25.boot_args, sizeof s25.boot_args, false) == 0);
        const size_t before = strlen(s25.boot_args);
        const int got = xh_ios16_apply("20H392", &s25, &nfix, added, sizeof added, &skipped);
        printf("ios16 line, zone %s: %zu before, result %d, %zu after\n", zones[i], before, got, strlen(s25.boot_args));
        CHECK(got == 0);
        CHECK(!strncmp(s25.boot_args, "launchd_disable_all_timeouts=1 debug=", 37) && !strstr(s25.boot_args, "  ") && !strstr(s25.boot_args, "com.apple.imagent"));
        CHECK(strstr(s25.boot_args, " asoft-vm-16k=1 ") && strstr(s25.boot_args, " asoft-display-ready=1 ") && strstr(s25.boot_args, " allow_legacy_mach_msg=1") &&
              strstr(s25.boot_args, " asoft-memlimit=backboardd:900,*:96") && strstr(s25.boot_args, " owner-hide-vmm=locationd,WirelessRadioManagerd"));
        CHECK(strlen(s25.boot_args) + 20 + 32 < sizeof s25.boot_args);
      }
    }
    // another build: the flag changes nothing
    static xh_config other;
    xh_config_defaults(&other);
    strcpy(other.boot_args, "-v");
    other.ios16_metal = 1;
    CHECK(xh_ios16_apply("24A446", &other, &nfix, added, sizeof added, &skipped) == 0 && !strcmp(other.boot_args, "-v"));
  }
  // identity
  CHECK(xh_ios16_product_id[0] == 0xfd && xh_ios16_product_id[19] == 0xeb && sizeof xh_ios16_product_id == 20);
  CHECK(xh_ios16_serial_ok(XH_IOS16_SERIAL) && xh_ios16_serial_ok("ONEIOS16A56") && !xh_ios16_serial_ok("short") && !xh_ios16_serial_ok("lowercase12345") && !xh_ios16_serial_ok("WAYTOOLONGSERIAL0123456789"));
  // the configuration: ios16-fixup and ios16-serial, validated, defaults unset
  xh_config c;
  xh_config_defaults(&c);
  CHECK(c.ios16_fixup == -1 && !*c.ios16_serial);
  CHECK(xh_config_set(&c, "ios16-fixup", "0") == 0 && c.ios16_fixup == 0 && xh_config_set(&c, "ios16-fixup", "maybe") != 0);
  CHECK(xh_config_set(&c, "ios16-serial", "ASOFTTEST01") == 0 && !strcmp(c.ios16_serial, "ASOFTTEST01") && xh_config_set(&c, "ios16-serial", "bad") != 0 && !strcmp(c.ios16_serial, "ASOFTTEST01"));
}

static void test_stall_step(void)
{
  xh_stall s = { 0 };
  const uint64_t hz = 1000;
  CHECK(xh_stall_step(&s, true, 5, 100 * hz, hz) == 0);                              // first look
  CHECK(xh_stall_step(&s, true, 5, 102 * hz, hz) == 0);                              // not long enough
  CHECK(xh_stall_step(&s, true, 5, 103 * hz, hz) == 1);                              // reported at 3 s
  CHECK(xh_stall_step(&s, true, 5, 104 * hz, hz) == 0);                              // once
  CHECK(xh_stall_step(&s, true, 5, 133 * hz, hz) == 1);                              // again after 30 s
  CHECK(xh_stall_step(&s, true, 6, 134 * hz, hz) == 2);                              // it took a trap: over
  CHECK(xh_stall_step(&s, true, 6, 136 * hz, hz) == 0);                              // counted anew from there
  CHECK(xh_stall_step(&s, false, 6, 150 * hz, hz) == 0);                             // line down: nothing
  CHECK(xh_stall_step(&s, true, 6, 160 * hz, hz) == 0);
  CHECK(xh_stall_step(&s, true, 6, 162 * hz, hz) == 0);
  CHECK(xh_stall_step(&s, true, 6, 163 * hz, hz) == 1);
  CHECK(xh_stall_step(&s, false, 6, 164 * hz, hz) == 2);                             // gone idle: over
}

int main(void)
{
  test_depac();
  test_x1();
  test_x1_table();
  test_depac_map();
  test_depac_display_fixups();
  test_duo_fixups("");
  test_depac_no_pac_left();
  char dir[] = "/tmp/xnuhost-test-XXXXXX";
  if (!mkdtemp(dir)) return 2;
  xh_log_open(NULL, XH_LOG_ERROR);
  xh_virtio_translate = xh_ram;
  test_insn();
  test_ios7();
  test_ios16_kernel(); test_ios16();
  test_mmio();
  test_gic();
  test_gic_lines();
  test_gic_wake();
  test_sysreg();
  test_virtio_blk(dir);
  test_virtio_gpu();
  test_virtio_gpu3d();
  test_virtio_input();
  test_input_filter();
  test_input_keyboard();
  test_input_mouse();
  test_input_trackpad();
  test_input_osk();
  test_input_script();
  test_filter();
  test_host_event_states();
  test_queue_join();
  test_fault_access();
  test_stubcopy_boundaries();
  test_stubcopy_guard_pages();
  test_divert_frame();
  test_kstack_room();
  test_needs_place();
  test_perf();
  test_frame_path();
  test_frame_gap_probe();
  test_discard();
  test_ram_lock();
  test_ram_resident_pieces();
  test_pressure();
  test_ram_lock_session(dir);
  test_free_report();
  test_stall_step();
  if (!freopen("/dev/null", "w", stderr)) failures++;   // the refusals below print their reasons
  test_config(dir);
  test_overlay(dir);
  test_config_port(dir);
  char command[300];
  snprintf(command, sizeof command, "rm -rf %s", dir);
  if (system(command)) failures++;
  printf("xnuhost tests: %d checks, %d failed\n", checks, failures);
  return failures != 0;
}
