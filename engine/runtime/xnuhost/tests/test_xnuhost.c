// SPDX-License-Identifier: MIT
// Unit tests of xnuhost's portable parts on the build host: instruction decoding, device emulation,
// the interrupt controller, the virtio devices (driven as a guest driver would), the seccomp filter
// (run in a small BPF interpreter), configuration and the disk store. No Apple files.
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "xnuhost.h"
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
// The display helper's own buffers: none (0), one to write into (1), all still shown (-1).
static int fake_ring_mode;
static xh_display fake_ring;
static unsigned ring_shown, ring_unshown;
int xh_display_ring_take(xh_display *out, int timeout_ms) { (void)timeout_ms; if (fake_ring_mode <= 0) return fake_ring_mode; *out = fake_ring; out->slot = 1; return 1; }

void xh_display_ring_show(const xh_display *taken, bool shown) { if (taken->slot == 1) { if (shown) ring_shown++; else ring_unshown++; } }
unsigned xh_task_filter(struct xs_filter_insn *f, uint64_t text_lo, uint64_t text_hi, int ram_fd, int trap_fd);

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
  fake_state.keys = 2;                                                          // power up, volume up down: both changed
  const xh_input_ev kdrop[] = { { now, 0, 3, 0 }, { now, 1, 116, 0 }, { now, 0, 0, 0 } };
  xh_input_feed(&k, kdrop, 3, now, counter, hz);
  n = input_take(&d, got, 32);
  CHECK(n == 3 && got[0].code == 115 && got[0].value == 1 && got[1].code == 116 && got[1].value == 0 && got[2].type == 0 && k.sent_keys == 2);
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
  unsigned n = xh_task_filter(f, lo, hi, 5, 6);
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
  CHECK(bpf_run(f, n, 222, lo + 0x100, (const uint64_t[6]){ 0, 0, 0, 0, 5, 0 }, arm) == (uint32_t)ALLOW);
  CHECK(bpf_run(f, n, 222, lo + 0x100, (const uint64_t[6]){ 0, 0, 0, 0, 6, 0 }, arm) == (uint32_t)ALLOW);
  CHECK(bpf_run(f, n, 222, lo + 0x100, (const uint64_t[6]){ 0, 0, 0, 0, 0xffffffffffffffffull, 0 }, arm) == (uint32_t)ALLOW);
  CHECK(bpf_run(f, n, 222, lo + 0x100, (const uint64_t[6]){ 0, 0, 0, 0, 7, 0 }, arm) == TRAP);
  CHECK(bpf_run(f, n, 98, lo + 0x100, none, 0xc000003e) == (uint32_t)KILL);     // another architecture's call
  CHECK(xh_task_filter(f, 0xfffff000ull, 0x100001000ull, 5, 6) == 0);           // text across a 4 GiB line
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

static void test_host_event_states(void)
{
  CHECK(!xs_host_event_has_ack(XS_HOST_PENDING));
  CHECK(xs_host_event_has_ack(XS_HOST_OPS_ACK));
  CHECK(xs_host_event_has_ack(XS_HOST_TRAPPED));
  CHECK(XS_HOST_PENDING != XS_HOST_OPS_ACK && XS_HOST_OPS_ACK != XS_HOST_TRAPPED && XS_HOST_PENDING != XS_HOST_TRAPPED);
  // The stub's wait_for, wake and await and task.c's wait_word wait for "not 0", and the boot stop stores 1.
  CHECK(XS_HOST_PENDING == 0 && XS_HOST_TRAPPED == 1);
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
  CHECK(c.map_defer == 1 && c.map_join == 0 && c.map_trim == 60);                                                             // the queue joins nothing unless map-join=1
  CHECK(!*c.gpu_fence && xh_config_set(&c, "gpu-fence", "timestamp") == 0 && !strcmp(c.gpu_fence, "timestamp") && xh_config_set(&c, "gpu-fence", "sync-file") == 0 && !strcmp(c.gpu_fence, "sync-file")
        && xh_config_set(&c, "gpu-fence", "auto") == 0 && xh_config_set(&c, "gpu-fence", "wait") != 0 && !strcmp(c.gpu_fence, "auto"));
  CHECK(c.touch_sleep && xh_config_set(&c, "touch-sleep", "0") == 0 && !c.touch_sleep && xh_config_set(&c, "touch-sleep", "maybe") != 0);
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
  CHECK(xh_config_set(&c, "perf-log", "ten") == -1 && xh_config_set(&c, "perf-log", "-1") == -1);
  CHECK(xh_config_set(&c, "spin-host", "20") == 0 && c.spin_host == 20 && xh_config_set(&c, "spin-task", "5000") == -1);
  CHECK(xh_config_set(&c, "map-defer", "0") == 0 && c.map_defer == 0);
  // map-join: unset in the defaults (0 once the config is finished), a flag like map-defer
  CHECK(c.map_join == -1 && xh_config_set(&c, "map-join", "1") == 0 && c.map_join == 1 && xh_config_set(&c, "map-join", "0") == 0 && c.map_join == 0);
  CHECK(xh_config_set(&c, "map-join", "2") == -1 && xh_config_set(&c, "map-join", "x") == -1 && c.map_join == 0);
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
  g_mem.size = size;
  g_mem.host = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, g_mem.fd, 0);
  CHECK(g_mem.host != MAP_FAILED);
  memset(g_mem.host, 1, size / 2);
  lock_meminfo(info, 3000);
  xh_ram_lock_init(info, false);                         // not asked for (a rootless session): never
  xh_ram_lock_tick();
  usleep(50000);
  CHECK(locked_kb(g_mem.host) == 0);
  lock_meminfo(info, 1000);                              // 500 + 64 + 81 + 512 + 1 of the RAM itself is more than that
  xh_ram_lock_init(info, true);
  xh_ram_lock_tick();
  usleep(50000);
  CHECK(locked_kb(g_mem.host) == 0);
  lock_meminfo(info, 3000);
  xh_ram_lock_init(info, true);
  // the next tick after the refusal comes 30 s later; a new session starts at once
  for (int i = 0; i < 100 && locked_kb(g_mem.host) != size / 2 >> 10; i++) { xh_ram_lock_tick(); usleep(20000); }
  if (locked_kb(g_mem.host) == 0) { printf("ram lock: the session's lock was refused here: the rest is skipped\n"); goto out; }
  CHECK(locked_kb(g_mem.host) == size / 2 >> 10);
  usleep(100000);
  lock_meminfo(info, 199);
  for (int i = 0; i < 150 && locked_kb(g_mem.host); i++) { xh_ram_lock_tick(); usleep(20000); }
  CHECK(locked_kb(g_mem.host) == 0);
  lock_meminfo(info, 3000);
  for (int i = 0; i < 5; i++) { xh_ram_lock_tick(); usleep(20000); }
  CHECK(locked_kb(g_mem.host) == 0);                     // given up for good
out:
  xh_ram_lock_init(info, false);
  munmap(g_mem.host, size);
  close(g_mem.fd);
  g_mem = (xh_mem){ .fd = -1 };
}

// ---- free pages given back (discard.c, ram_discard; the kernel's free-page reporting, hosted 0058) ----------
static uint64_t memfd_held(int fd) { struct stat st; return fstat(fd, &st) == 0 ? (uint64_t)st.st_blocks * 512 : ~0ull; }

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
  FILE *patch = fopen("../../kernel/patches/oneios-hosted/0058-free-page-report.patch", "r"), *ours = fopen("include/xnuhost/free_report.h", "r");
  CHECK(patch && ours);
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
  patch = fopen("../../kernel/patches/oneios-hosted/0066-free-page-runs.patch", "r");
  ours = fopen("include/xnuhost/free_report_runs.h", "r");
  CHECK(patch && ours);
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

int main(void)
{
  char dir[] = "/tmp/xnuhost-test-XXXXXX";
  if (!mkdtemp(dir)) return 2;
  xh_log_open(NULL, XH_LOG_ERROR);
  xh_virtio_translate = xh_ram;
  test_insn();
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
  test_input_script();
  test_filter();
  test_host_event_states();
  test_queue_join();
  test_fault_access();
  test_stubcopy_boundaries();
  test_stubcopy_guard_pages();
  test_needs_place();
  test_perf();
  test_frame_path();
  test_frame_gap_probe();
  test_discard();
  test_ram_lock();
  test_ram_lock_session(dir);
  test_free_report();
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
