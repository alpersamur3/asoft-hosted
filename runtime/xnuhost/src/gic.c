// SPDX-License-Identifier: MIT
// The interrupt controller of xnuhost's board: a GICv3 with the register set ArmCpu
// (https://github.com/UniXNU/ArmCpu, commit 1604083, ArmCpu.cpp) programs and reads: distributor and
// redistributor frames by MMIO, the CPU interface by ICC_* system registers. A hosted kernel can use
// the irq_* host calls instead; both drive this state. Priorities are not modelled beyond the
// priority mask being zero or not: the board's interrupts are few and XNU runs them at one level.
#include "xnuhost.h"
#include <string.h>

#define NIDS (32 + XH_GIC_SPIS)
#define WORDS (NIDS / 32)

typedef struct {
  uint32_t enabled, pending, level, active;   // SGIs 0-15 and PPIs 16-31
  uint32_t group_enable;                      // ICC_IGRPEN1_EL1
  uint32_t pmr;
  uint32_t waker;
  uint8_t  priority[32];
} gic_cpu;

static struct {
  pthread_mutex_t lock;
  unsigned ncpu;
  uint32_t ctlr;
  uint32_t enabled[WORDS], pending[WORDS], level[WORDS], active[WORDS];   // word 0 unused
  uint8_t  priority[NIDS];
  uint8_t  target[NIDS];                      // CPU index, from GICD_IROUTER
  uint32_t icfgr[NIDS / 16];
  gic_cpu  cpu[XH_MAX_CPUS];
  uint64_t dist_base, redist_base;
  uint64_t lock_takes, lock_waits;           // written under the lock
  unsigned depth;                            // how many times the owner holds the lock now (it is recursive); under the lock
  uint64_t wake;                             // CPUs whose wake is owed once the outermost take is released; under the lock
} g;
_Static_assert(XH_MAX_CPUS <= 64, "g.wake has one bit per CPU");

// The hooks. notify tells a CPU the state of its line (under the lock) and returns true when that CPU must be woken; the GIC
// collects those and calls wake for each once the outermost take of the lock is released (xh_cpu_line / xh_cpu_wake).
bool (*xh_gic_notify)(unsigned cpu, bool line);
void (*xh_gic_wake)(unsigned cpu);

// Highest-priority-by-number pending and enabled interrupt of a CPU, or NONE. Lock held.
static uint32_t best(unsigned c)
{
  gic_cpu *p = &g.cpu[c];
  if (!p->group_enable || p->pmr == 0) return XH_INTID_NONE;
  uint32_t level = p->level | (xh_cpu_timer_due(c) ? 1u << XH_INTID_VTIMER : 0);     // the timer line is a level
  uint32_t local = (p->pending | level) & p->enabled & ~p->active;
  if (local) return (uint32_t)__builtin_ctz(local);
  if (!(g.ctlr & 2) && !(g.ctlr & 1)) return XH_INTID_NONE;
  for (unsigned w = 1; w < WORDS; w++) {
    uint32_t bits = (g.pending[w] | g.level[w]) & g.enabled[w] & ~g.active[w];
    if (w == WORDS - 1) bits &= 0x0fffffff;   // 1020-1023 are not interrupts
    while (bits) {
      unsigned id = w * 32 + (unsigned)__builtin_ctz(bits);
      if (g.target[id] == c) return id;
      bits &= bits - 1;
    }
  }
  return XH_INTID_NONE;
}

// Tells every CPU the state of its line. Called with the lock held; the notify hook must not take it.
// Still used where a change can move any CPU's line: xh_gic_enable (it can retarget an SPI and turns the distributor
// on) and the distributor writes that can move several SPIs (GICD_CTLR, the enable, pending and active banks). These are rare.
static void update_cpu(unsigned c);
static void update(void)
{
  for (unsigned c = 0; c < g.ncpu; c++) update_cpu(c);
}

// The same for one CPU: a change that can move only that CPU's line (its SGI, PPI, the ack or EOI of one of its
// interrupts, an SPI routed to it). best(c) reads only CPU c's interface and the SPIs whose target is c, so no other
// line can move. Every ack and EOI used to compute and tell all lines under the one lock: a best() scan per vCPU per
// interrupt step, and a signal to each CPU with a line up (upstream babb0983, host-overhead 2026-11-15). Lock held.
static void update_cpu(unsigned c)
{
  if (xh_gic_notify && c < g.ncpu && xh_gic_notify(c, best(c) != XH_INTID_NONE)) g.wake |= 1ull << c;
}

// g.lock, counted: lock_waits is how often the lock was held by another thread when asked for (perf.c reports both;
// oneios-sync-perf: the figure the wake-outside-the-lock change is judged by). Both counters are written under the lock.
static void gic_lock(void)
{
  bool waited = pthread_mutex_trylock(&g.lock) != 0;
  if (waited) pthread_mutex_lock(&g.lock);
  g.lock_takes++;
  g.lock_waits += waited;
  g.depth++;
}

// Releases gic_lock(); the outermost release then sends the wakes the notify hook said were owed, after the unlock.
// The line word is stored under the lock; the wake is sent after it. That is safe because the wake carries no state: the
// target reads the word. For xh_cpu_idle the futex-wait compares that same word under the kernel's bucket lock, so a target that
// goes to sleep after the store does not sleep, and one already asleep is woken late by at most this thread's unlock. thread_run
// waits on another word (the iOS thread's to_host), which that compare does not cover: a signal that lands after its last look at the
// line is covered by the vCPU's signal handler, which kicks the iOS thread itself (xh_run_kick). tgkill only interrupts. A wake for a line the target has lowered again is a spurious wake-up, which every waiter already tolerates.
// The raiser always sends the wake it owes before it returns, so "the word reads 1" still means "signalled or about to be",
// which is all the skip in xh_cpu_line needs. (Upstream 34c7799c, "wake vCPUs outside global GIC lock".)
static void gic_unlock(void)
{
  uint64_t wake = 0;
  if (--g.depth == 0) { wake = g.wake; g.wake = 0; }
  pthread_mutex_unlock(&g.lock);
  while (wake) {
    unsigned c = (unsigned)__builtin_ctzll(wake);
    wake &= wake - 1;
    if (xh_gic_wake) xh_gic_wake(c);
  }
}

// For the host tests only: how many times the calling thread holds the lock (read without it; the tests are one thread).
unsigned xh_gic_depth(void) { return g.depth; }
// For the host tests only: the CPUs whose wake is owed and not sent yet.
uint64_t xh_gic_owed(void) { return g.wake; }

void xh_gic_lock_stats(uint64_t *takes, uint64_t *waits)
{
  pthread_mutex_lock(&g.lock);                // plain, so that the read does not count itself
  *takes = g.lock_takes;
  *waits = g.lock_waits;
  pthread_mutex_unlock(&g.lock);
}

void xh_gic_init(unsigned ncpu, uint64_t dist_base, uint64_t redist_base)
{
  // Recursive: the notify hook, called with the lock held, asks xh_gic_pending for the calling CPU.
  pthread_mutexattr_t attr;
  pthread_mutexattr_init(&attr);
  pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
  pthread_mutex_init(&g.lock, &attr);
  g.lock_takes = g.lock_waits = 0;
  g.depth = 0;
  g.wake = 0;
  memset(g.enabled, 0, sizeof g.enabled);
  memset(g.pending, 0, sizeof g.pending);
  memset(g.level, 0, sizeof g.level);
  memset(g.active, 0, sizeof g.active);
  memset(g.target, 0, sizeof g.target);
  memset(g.cpu, 0, sizeof g.cpu);
  g.ncpu = ncpu;
  g.ctlr = 0;
  g.dist_base = dist_base;
  g.redist_base = redist_base;
  for (unsigned c = 0; c < XH_MAX_CPUS; c++) { g.cpu[c].pmr = 0xff; g.cpu[c].waker = 6; }
}

bool xh_gic_pending(unsigned cpu)
{
  gic_lock();
  bool yes = best(cpu) != XH_INTID_NONE;
  gic_unlock();
  return yes;
}

void xh_gic_set_spi(unsigned intid, bool level)
{
  if (intid < 32 || intid >= NIDS) return;
  gic_lock();
  if (level) g.level[intid / 32] |= 1u << (intid % 32); else g.level[intid / 32] &= ~(1u << (intid % 32));
  update_cpu(g.target[intid]);
  gic_unlock();
}

// An edge: the SPI becomes pending now, whatever the line does next (no line state is kept), and stays pending until a vCPU takes it
// (xh_gic_ack clears pending) or the guest clears it. For a device whose interrupt is a pulse with no ack register (reims, G1).
void xh_gic_pulse_spi(unsigned intid)
{
  if (intid < 32 || intid >= NIDS) return;
  gic_lock();
  g.pending[intid / 32] |= 1u << (intid % 32);
  update_cpu(g.target[intid]);
  gic_unlock();
}

void xh_gic_set_ppi(unsigned cpu, unsigned intid, bool level)
{
  if (cpu >= g.ncpu || intid < 16 || intid >= 32) return;
  gic_lock();
  if (level) g.cpu[cpu].level |= 1u << intid; else g.cpu[cpu].level &= ~(1u << intid);
  update_cpu(cpu);
  gic_unlock();
}

static void send_sgi_locked(unsigned cpu, unsigned sgi)
{
  if (cpu >= g.ncpu || sgi >= 16) return;
  g.cpu[cpu].pending |= 1u << sgi;
  update_cpu(cpu);
}

void xh_gic_send_sgi(unsigned cpu, unsigned sgi)
{
  if (cpu >= g.ncpu || sgi >= 16) return;
  gic_lock();
  send_sgi_locked(cpu, sgi);
  gic_unlock();
}

uint32_t xh_gic_ack(unsigned cpu)
{
  gic_lock();
  uint32_t id = best(cpu);
  if (id < 32) {
    g.cpu[cpu].pending &= ~(1u << id);
    g.cpu[cpu].active |= 1u << id;
  } else if (id != XH_INTID_NONE) {
    g.pending[id / 32] &= ~(1u << (id % 32));
    g.active[id / 32] |= 1u << (id % 32);
  }
  if (id != XH_INTID_NONE) {
    __atomic_add_fetch(&g_vcpu[cpu].stat_acks, 1, __ATOMIC_RELAXED);
    if (id == XH_INTID_VTIMER) {
      xh_vcpu *v = &g_vcpu[cpu];
      v->stat_timer++;
      uint64_t now = xh_counter(), due = v->timer_deadline;
      if (!v->timer_acked && v->timer_armed && now >= due) { v->timer_acked = true; xh_hist_add(&v->perf.h[XP_T_ACK], xh_ticks_ns(now - due));
        static unsigned late_lines;                 // under g.lock
        if (xh_ticks_ns(now - due) > 20000000ull && late_lines < 300 && ++late_lines)
          LOGI("timer: cpu%u took its timer interrupt %llu ms late; at the signal (%llu us after the deadline): state %u (1 host call, 2 masked, 4 signal came), pc %#llx, lr %#llx %#llx %#llx %#llx; xh_cpu_idle at %p",
               cpu, (unsigned long long)(xh_ticks_ns(now - due) / 1000000), (unsigned long long)(v->sig_state & 4 ? xh_ticks_ns(v->sig_at - due) / 1000 : 0), v->sig_state,
               (unsigned long long)v->sig_pc, (unsigned long long)v->sig_lr[0], (unsigned long long)v->sig_lr[1], (unsigned long long)v->sig_lr[2], (unsigned long long)v->sig_lr[3], (void *)xh_cpu_idle);
      }
    }
    else if (id < XH_SGI_COUNT || id >= XH_GIC_IPI_SPI) g_vcpu[cpu].stat_sgi++;
  }
  update_cpu(cpu);
  gic_unlock();
  return id;
}

void xh_gic_eoi(unsigned cpu, uint32_t intid)
{
  gic_lock();
  if (intid < 32) g.cpu[cpu].active &= ~(1u << intid);
  else if (intid < NIDS) g.active[intid / 32] &= ~(1u << (intid % 32));
  update_cpu(cpu);                            // a level line still high is pending again
  if (intid >= 32 && intid < NIDS && g.target[intid] != cpu) update_cpu(g.target[intid]);
  gic_unlock();
}

void xh_gic_enable(unsigned cpu, uint32_t intid, bool enable)
{
  gic_lock();
  if (intid < 32) {
    if (enable) g.cpu[cpu].enabled |= 1u << intid; else g.cpu[cpu].enabled &= ~(1u << intid);
  } else if (intid < NIDS) {
    if (enable) { g.enabled[intid / 32] |= 1u << (intid % 32); g.target[intid] = (uint8_t)cpu; }
    else g.enabled[intid / 32] &= ~(1u << (intid % 32));
  }
  if (enable) { g.ctlr |= 3; g.cpu[cpu].group_enable = 1; }             // the host-call path needs no register setup
  update();
  gic_unlock();
}

// The state SIGQUIT shows (main thread, xh_cpu_dump_all): each CPU interface, ArmCpu's IPI SPIs (1008 + core) and
// whatever other SPI is pending, with where it would go. For a vCPU that waits without a wake: is an interrupt held
// here that it cannot take (group off, priority mask 0, not enabled, routed to another CPU)?
void xh_gic_dump(void)
{
  gic_lock();
  LOGI("gic: distributor ctlr %#x", g.ctlr);
  for (unsigned c = 0; c < g.ncpu; c++) {
    const gic_cpu *p = &g.cpu[c];
    uint32_t id = best(c);
    LOGI("gic: cpu%u: group %u pmr %#x waker %#x; SGI/PPI enabled %#x pending %#x active %#x level %#x; best %u",
         c, p->group_enable, p->pmr, p->waker, p->enabled, p->pending, p->active, p->level, id);
  }
  for (unsigned id = XH_GIC_IPI_SPI; id < XH_GIC_IPI_SPI + g.ncpu && id < NIDS; id++) {
    uint32_t b = 1u << (id % 32);
    unsigned w = id / 32;
    LOGI("gic: IPI SPI %u (for cpu%u): enabled %u pending %u active %u level %u, routed to cpu%u",
         id, id - XH_GIC_IPI_SPI, !!(g.enabled[w] & b), !!(g.pending[w] & b), !!(g.active[w] & b), !!(g.level[w] & b),
         g.target[id]);
  }
  unsigned shown = 0;
  for (unsigned w = 1; w < WORDS && shown < 16; w++) {
    uint32_t bits = g.pending[w] | g.level[w] | g.active[w];
    while (bits && shown < 16) {
      unsigned id = w * 32 + (unsigned)__builtin_ctz(bits);
      bits &= bits - 1;
      if (id >= XH_GIC_IPI_SPI && id < XH_GIC_IPI_SPI + g.ncpu) continue;
      uint32_t b = 1u << (id % 32);
      LOGI("gic: SPI %u: enabled %u pending %u active %u level %u, routed to cpu%u", id, !!(g.enabled[w] & b),
           !!(g.pending[w] & b), !!(g.active[w] & b), !!(g.level[w] & b), g.target[id]);
      shown++;
    }
  }
  gic_unlock();
}

// ---- CPU interface ------------------------------------------------------------------------------
bool xh_gic_sysreg(unsigned c, const xh_sys_insn *s, uint64_t *value)
{
  unsigned key = xh_sys_key(s);
  gic_cpu *p = &g.cpu[c];
  switch (key) {
  case XH_SYSREG(3, 0, 12, 12, 0):            // ICC_IAR1_EL1
    if (s->read) *value = xh_gic_ack(c);
    return true;
  case XH_SYSREG(3, 0, 12, 12, 1):            // ICC_EOIR1_EL1
    if (!s->read) xh_gic_eoi(c, (uint32_t)(*value & 0xffffff));
    return true;
  case XH_SYSREG(3, 0, 12, 12, 2):            // ICC_HPPIR1_EL1
    gic_lock();
    if (s->read) *value = best(c);
    gic_unlock();
    return true;
  case XH_SYSREG(3, 0, 12, 8, 0):             // ICC_IAR0_EL1: no group 0 interrupts
  case XH_SYSREG(3, 0, 12, 8, 2):             // ICC_HPPIR0_EL1
    if (s->read) *value = XH_INTID_NONE;
    return true;
  case XH_SYSREG(3, 0, 12, 12, 5):            // ICC_SRE_EL1: system registers on, bypass off
    if (s->read) *value = 7;
    return true;
  case XH_SYSREG(3, 0, 12, 12, 7):            // ICC_IGRPEN1_EL1
    gic_lock();
    if (s->read) *value = p->group_enable; else { p->group_enable = *value & 1; update_cpu(c); }
    gic_unlock();
    return true;
  case XH_SYSREG(3, 0, 4, 6, 0):              // ICC_PMR_EL1
    gic_lock();
    if (s->read) *value = p->pmr; else { p->pmr = *value & 0xff; update_cpu(c); }
    gic_unlock();
    return true;
  case XH_SYSREG(3, 0, 12, 11, 5): {          // ICC_SGI1R_EL1
    if (s->read) return true;
    unsigned sgi = (unsigned)(*value >> 24) & 15;
    gic_lock();                               // one take for all the targets of this write, and one set of wakes after it
    if (*value & (1ull << 40)) {              // IRM: all but self
      for (unsigned t = 0; t < g.ncpu; t++) if (t != c) send_sgi_locked(t, sgi);
    } else if (((*value >> 16) & 0xff) == 0) {    // Aff1 0: the board's CPUs are Aff0 0..7
      for (unsigned t = 0; t < g.ncpu && t < 16; t++) if (*value & (1ull << t)) send_sgi_locked(t, sgi);
    }
    gic_unlock();
    return true;
  }
  case XH_SYSREG(3, 0, 12, 12, 3):            // ICC_BPR1_EL1
  case XH_SYSREG(3, 0, 12, 12, 4):            // ICC_CTLR_EL1
  case XH_SYSREG(3, 0, 12, 12, 6):            // ICC_IGRPEN0_EL1
  case XH_SYSREG(3, 0, 12, 8, 1):             // ICC_EOIR0_EL1
  case XH_SYSREG(3, 0, 12, 8, 3):             // ICC_BPR0_EL1
  case XH_SYSREG(3, 0, 12, 11, 1):            // ICC_DIR_EL1
  case XH_SYSREG(3, 0, 12, 11, 3):            // ICC_RPR_EL1
  case XH_SYSREG(3, 0, 12, 11, 7):            // ICC_SGI0R_EL1
    if (s->read) *value = key == XH_SYSREG(3, 0, 12, 11, 3) ? 0xff : 0;
    return true;
  }
  return false;
}

// ---- distributor --------------------------------------------------------------------------------
static uint32_t *bank(uint64_t offset, unsigned *word)
{
  *word = (unsigned)(offset & 0x7f) / 4;
  if (*word == 0 || *word >= WORDS) return NULL;
  switch (offset & ~0x7full) {
  case 0x100: case 0x180: return g.enabled;
  case 0x200: case 0x280: return g.pending;
  case 0x300: case 0x380: return g.active;
  }
  return NULL;
}

static uint64_t dist_read(void *opaque, uint64_t off, unsigned size)
{
  (void)opaque;
  uint64_t v = 0;
  unsigned word;
  gic_lock();
  if (off == 0x0) v = g.ctlr;
  else if (off == 0x4) v = WORDS - 1;                          // GICD_TYPER: ITLinesNumber
  else if (off == 0x8) v = 0x43b;                              // GICD_IIDR: implementer Arm
  else if (off == 0xffe8) v = 0x3b;                            // GICD_PIDR2: architecture revision 3
  else if (off >= 0x80 && off < 0x100) v = 0xffffffff;         // GICD_IGROUPR: all group 1
  else if (off >= 0x100 && off < 0x400) {
    uint32_t *b = bank(off, &word);
    if (b) v = b[word] | (b == g.pending ? g.level[word] : 0);
  } else if (off >= 0x400 && off < 0x400 + NIDS) {
    for (unsigned i = 0; i < size && off - 0x400 + i < NIDS; i++) v |= (uint64_t)g.priority[off - 0x400 + i] << (i * 8);
  } else if (off >= 0xc00 && off < 0xc00 + NIDS / 4) v = g.icfgr[(off - 0xc00) / 4];
  else if (off >= 0x6000 && off < 0x6000 + 8 * NIDS) {
    v = g.target[(off - 0x6000) / 8];
    if (off & 4) v = 0;
  }
  gic_unlock();
  return v;
}

static void dist_write(void *opaque, uint64_t off, unsigned size, uint64_t value)
{
  (void)opaque;
  unsigned word;
  gic_lock();
  // What can move: GICD_CTLR and the enable/pending/active banks, any CPU's line (update, all of them); a priority or
  // configuration write, none (best() reads neither); a routing change, the old and the new target only.
  if (off == 0x0) { g.ctlr = (uint32_t)value & 0x37; update(); }
  else if (off >= 0x100 && off < 0x400) {
    uint32_t *b = bank(off, &word);
    if (b) { if (off & 0x80) b[word] &= ~(uint32_t)value; else b[word] |= (uint32_t)value; }
    update();
  } else if (off >= 0x400 && off < 0x400 + NIDS) {
    for (unsigned i = 0; i < size && off - 0x400 + i < NIDS; i++) g.priority[off - 0x400 + i] = (uint8_t)(value >> (i * 8));
  } else if (off >= 0xc00 && off < 0xc00 + NIDS / 4) g.icfgr[(off - 0xc00) / 4] = (uint32_t)value;
  else if (off >= 0x6000 && off < 0x6000 + 8 * NIDS && !(off & 4)) {
    unsigned cpu = (unsigned)value & 0xff;                     // Aff0
    unsigned id = (unsigned)(off - 0x6000) / 8, old = g.target[id];
    g.target[id] = (uint8_t)(cpu < g.ncpu ? cpu : 0);
    update_cpu(old);
    if (g.target[id] != old) update_cpu(g.target[id]);
  } else update();
  gic_unlock();
}

// ---- redistributors: RD_base then SGI_base, 64 KiB each, per CPU --------------------------------
static uint64_t redist_read(void *opaque, uint64_t off, unsigned size)
{
  (void)opaque; (void)size;
  unsigned c = (unsigned)(off / 0x20000);
  uint64_t r = off % 0x20000, v = 0;
  if (c >= g.ncpu) return 0;
  gic_cpu *p = &g.cpu[c];
  gic_lock();
  if (r == 0x8) v = (uint64_t)c << 8 | (c == g.ncpu - 1 ? 0x10 : 0);     // GICR_TYPER low: number, Last
  else if (r == 0xc) v = c;                                              // GICR_TYPER high: affinity
  else if (r == 0x14) v = p->waker;
  else if (r == 0xffe8) v = 0x3b;
  else if (r == 0x10100 || r == 0x10180) v = p->enabled;
  else if (r == 0x10200 || r == 0x10280) v = p->pending | p->level;
  else if (r == 0x10300 || r == 0x10380) v = p->active;
  else if (r == 0x10080) v = 0xffffffff;                                 // GICR_IGROUPR0: all group 1
  else if (r >= 0x10400 && r < 0x10420) memcpy(&v, p->priority + (r - 0x10400), size < 8 ? size : 8);
  gic_unlock();
  if (r == 0x8 && size == 8) v |= (uint64_t)c << 32;
  return v;
}

static void redist_write(void *opaque, uint64_t off, unsigned size, uint64_t value)
{
  (void)opaque;
  unsigned c = (unsigned)(off / 0x20000);
  uint64_t r = off % 0x20000;
  if (c >= g.ncpu) return;
  gic_cpu *p = &g.cpu[c];
  gic_lock();
  if (r == 0x14) p->waker = (value & 2) ? 6 : 0;               // ChildrenAsleep follows ProcessorSleep
  else if (r == 0x10100) p->enabled |= (uint32_t)value;
  else if (r == 0x10180) p->enabled &= ~(uint32_t)value;
  else if (r == 0x10200) p->pending |= (uint32_t)value;
  else if (r == 0x10280) p->pending &= ~(uint32_t)value;
  else if (r == 0x10300) p->active |= (uint32_t)value;
  else if (r == 0x10380) p->active &= ~(uint32_t)value;
  else if (r >= 0x10400 && r < 0x10420) memcpy(p->priority + (r - 0x10400), &value, size < 8 ? size : 8);
  update_cpu(c);                                 // only this CPU's own SGI/PPI state changed
  gic_unlock();
}

void xh_gic_map(void)
{
  xh_mmio_add(&(xh_mmio_region){ .base = g.dist_base, .size = 0x10000, .name = "gicd", .read = dist_read, .write = dist_write });
  xh_mmio_add(&(xh_mmio_region){ .base = g.redist_base, .size = 0x20000ull * g.ncpu, .name = "gicr", .read = redist_read, .write = redist_write });
}
