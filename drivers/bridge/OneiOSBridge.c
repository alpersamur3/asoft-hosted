// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// The guest end of the OneiOS bridge channel: a virtio-mmio device at /arm-io/bridge, compatible
// "oneios,bridge", whose host end is runtime/bridges/devices/bridge_dev.rs in xnuhost. It carries the
// small messages of oneios_bridge_proto.h (haptic requests, Bluetooth HCI packets).
//
// The transport (window lookup, split virtqueues from one contiguous region, a worker that sleeps on
// the device's interrupt with a polling guard) follows UniXNU-droidvm's virtio-net transport
// (https://github.com/Droid-VM/UniXNU-droidvm, commit f9121cd, package/DroidVMVirtioNet.c and
// DroidVMDmaRegion.h, BSD-2-Clause-Patent). Changes: two message queues instead of ethernet frames, a
// hello exchange, per-channel handlers.
//
// oneios-bridge=0 leaves the device alone.
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/misc_protos.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <vm/vm_kern_xnu.h>
#include <sys/errno.h>
#include "oneios_bridge.h"

extern void IOSleep(unsigned milliseconds);
extern void delay(int usec);
void oneios_power_request(void);     // the graceful-shutdown hook (defined weak below; a guest helper overrides it)
extern uint64_t kvtophys(vm_offset_t va);
// ArmCpu (the GIC): a handler for one SPI, run in the primary interrupt context before the EOI; 0 when attached.
extern int armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context, uint32_t *readback, uint64_t *router);

enum {
    OB_SLOTS = 16,                  // messages in flight per direction
    OB_POLL_MS = 10,
    OB_GUARD_MS = 100,              // with the interrupt, the worker looks anyway after this long
    VIRTQ_DESC_F_WRITE = 2, VIRTQ_AVAIL_F_NO_INTERRUPT = 1,
};
struct ob_desc { uint64_t address; uint32_t length; uint16_t flags, next; };
_Static_assert(sizeof(struct ob_desc) == 16 && sizeof(struct ob_header) == 8, "wire layout");
_Static_assert(OB_OSLOG_MAX_CHUNK <= OB_MAX_PAYLOAD, "oslog chunk fits bridge payload");

// One page per queue: descriptors at 0, the driver (available) ring at 1024, the device (used) ring at 2048.
static struct {
    uintptr_t registers;
    vm_offset_t region;             // 2 ring pages, then OB_SLOTS transmit and OB_SLOTS receive buffers
    uint64_t region_pa;
    uint8_t *tx_ring, *rx_ring;
    uint8_t (*tx_data)[OB_MAX_MESSAGE], (*rx_data)[OB_MAX_MESSAGE];
    uint16_t tx_head, rx_used;
#if XNU_HOSTED
    uint16_t tx_key_used;          // next used-ring entry to examine while a key request is outstanding
    uint16_t tx_key_length[OB_SLOTS];
    uint16_t tx_key_slots;         // pending sensitive slots, observed by the bridge worker
#endif
    bool up, interrupt;
    volatile uint32_t channels;     // from the host's hello
    volatile uint32_t features;     // optional extended HELLO; zero on old hosts
    struct { oneios_bridge_handler fn; void *context; } listener[OB_CH_COUNT];
} ob;

static LCK_GRP_DECLARE(ob_group, "oneios_bridge");
static LCK_MTX_DECLARE(ob_tx_lock, &ob_group);
static LCK_MTX_DECLARE(ob_oslog_lock, &ob_group);
static uint8_t ob_oslog_buf[OB_OSLOG_MAX_CHUNK];
static void *ob_oslog_node;
volatile uint64_t oneios_oslog_drops;

// For a host rig reading guest memory, and for the log.
volatile uint32_t oneios_bridge_stage;          // 1 found, 2 mapped, 3 up, 4 worker running, 5 hello answered
volatile uint64_t oneios_bridge_counts[4];      // sent, received, send failures, interrupts
char oneios_bridge_status[64];

// A trapped MMIO access must be a single load/store with a plain base register.
static uint32_t ob_read32(unsigned offset) {
    uint32_t value;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(value) : "r"(ob.registers + offset) : "memory");
    return value;
}
static void ob_write32(unsigned offset, uint32_t value) {
    __asm__ volatile("str %w0, [%1]\n\tdsb oshst" :: "r"(value), "r"(ob.registers + offset) : "memory");
}
static void ob_write64(unsigned offset, uint64_t value) {
    ob_write32(offset, (uint32_t)value);
    ob_write32(offset + 4, (uint32_t)(value >> 32));
}
static inline void ob_barrier(void) { __asm__ volatile("dmb osh" ::: "memory"); }
static uint64_t ob_pa(const void *p) { return ob.region_pa + ((vm_offset_t)p - ob.region); }

#if XNU_HOSTED
static void ob_wipe(uint8_t *buffer, uint32_t length) {
    volatile uint8_t *bytes = buffer;
    while (length--) *bytes++ = 0;
}

// The caller holds ob_tx_lock. Only the used ring gives ownership of a TX buffer back to the guest.
static void ob_tx_erase_keys(uint16_t used) {
    uint16_t slots = __atomic_load_n(&ob.tx_key_slots, __ATOMIC_RELAXED);
    if (!slots) return;
    ob_barrier();
    const volatile uint32_t *ring = (const volatile uint32_t *)(ob.tx_ring + 2052);
    while (ob.tx_key_used != used && slots) {
        uint32_t id = ring[(ob.tx_key_used++ % OB_SLOTS) * 2];
        if (id < OB_SLOTS && (slots & (1u << id))) {
            ob_wipe(ob.tx_data[id], ob.tx_key_length[id]);
            slots &= (uint16_t)~(1u << id);
        }
    }
    __atomic_store_n(&ob.tx_key_slots, slots, __ATOMIC_RELAXED);
}

static void ob_tx_check_keys(void) {
    if (!__atomic_load_n(&ob.tx_key_slots, __ATOMIC_RELAXED)) return;
    lck_mtx_lock(&ob_tx_lock);
    const volatile uint16_t *used = (const volatile uint16_t *)(ob.tx_ring + 2048);
    ob_tx_erase_keys(used[1]);
    lck_mtx_unlock(&ob_tx_lock);
}
#endif

static bool ob_buffers(void) {
    const uint64_t size = 2 * 4096 + 2 * (uint64_t)OB_SLOTS * OB_MAX_MESSAGE;
    vm_offset_t address = 0;
    if (ob.region) return true;
    if (kmem_alloc_contig(kernel_map, &address, size, 0, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_PERMANENT, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) return false;
    ob.region = address;
    ob.region_pa = kvtophys(address);
    uint8_t *at = (uint8_t *)address;
    ob.tx_ring = at;
    ob.rx_ring = at + 4096;
    ob.tx_data = (uint8_t (*)[OB_MAX_MESSAGE])(at + 2 * 4096);
    ob.rx_data = (uint8_t (*)[OB_MAX_MESSAGE])(at + 2 * 4096 + (uint64_t)OB_SLOTS * OB_MAX_MESSAGE);
    return true;
}

static bool ob_reset(void) {
    ob_write32(0x70, 0);
    for (unsigned waited = 0; ob_read32(0x70); ++waited) {
        if (waited > 1000) return false;
        delay(1);
    }
    return true;
}

static bool ob_queue(unsigned queue, uint8_t *page) {
    ob_write32(0x30, queue);
    if (ob_read32(0x44) || ob_read32(0x34) < OB_SLOTS) return false;
    memset(page, 0, 4096);
    *(volatile uint16_t *)(page + 1024) = VIRTQ_AVAIL_F_NO_INTERRUPT;
    uint64_t physical = ob_pa(page);
    ob_barrier();
    ob_write32(0x38, OB_SLOTS);
    ob_write64(0x80, physical);
    ob_write64(0x90, physical + 1024);
    ob_write64(0xa0, physical + 2048);
    ob_write32(0x44, 1);
    return true;
}

static const char *ob_bring_up(void) {
    if (!ob_reset()) return "reset";
    ob_write32(0x70, 1);
    ob_write32(0x70, 3);
    ob_write32(0x14, 1);
    if (!(ob_read32(0x10) & 1)) return "no VIRTIO_F_VERSION_1";
    ob_write32(0x24, 0); ob_write32(0x20, 0);
    ob_write32(0x24, 1); ob_write32(0x20, 1);
    ob_write32(0x70, 11);
    if (!(ob_read32(0x70) & 8)) return "features refused";
    if (ob_read32(0x100) != OB_PROTO_VERSION) return "another protocol version";
    if (!ob_queue(OB_QUEUE_TX, ob.tx_ring)) return "transmit queue";
    if (!ob_queue(OB_QUEUE_RX, ob.rx_ring)) return "receive queue";
    // Every receive buffer is posted before DRIVER_OK.
    struct ob_desc *descriptors = (struct ob_desc *)ob.rx_ring;
    volatile uint16_t *available = (volatile uint16_t *)(ob.rx_ring + 1024);
    for (uint16_t i = 0; i < OB_SLOTS; ++i) {
        descriptors[i] = (struct ob_desc){ob_pa(ob.rx_data[i]), OB_MAX_MESSAGE, VIRTQ_DESC_F_WRITE, 0};
        available[2 + i] = i;
    }
    ob_barrier();
    available[1] = OB_SLOTS;
    ob.rx_used = 0;
    ob.tx_head = 0;
    ob_write32(0x70, 15);
    if ((ob_read32(0x70) & 0x4f) != 15) return "device not ready";
    ob_barrier();
    ob_write32(0x50, OB_QUEUE_RX);
    return NULL;
}

int oneios_bridge_send(uint16_t channel, uint16_t type, const void *payload, uint32_t length) {
    if (!ob.up || length > OB_MAX_PAYLOAD) { oneios_bridge_counts[2]++; return -1; }
    lck_mtx_lock(&ob_tx_lock);
    volatile uint16_t *used = (volatile uint16_t *)(ob.tx_ring + 2048);
    ob_barrier();
    const uint16_t taken = used[1];
#if XNU_HOSTED
    ob_tx_erase_keys(taken);
#endif
    if ((uint16_t)(ob.tx_head - taken) >= OB_SLOTS) {         // the host has not taken the earlier ones
        lck_mtx_unlock(&ob_tx_lock);
        oneios_bridge_counts[2]++;
        return -1;
    }
    uint16_t slot = ob.tx_head % OB_SLOTS;
    uint8_t *buffer = ob.tx_data[slot];
    struct ob_header header = {channel, type, length};
    memcpy(buffer, &header, sizeof(header));
    if (length) memcpy(buffer + sizeof(header), payload, length);
#if XNU_HOSTED
    if (channel == OB_CH_KEYSTORE) {
        if (!__atomic_load_n(&ob.tx_key_slots, __ATOMIC_RELAXED)) ob.tx_key_used = taken;
        ob.tx_key_length[slot] = (uint16_t)(sizeof(header) + length);
        __atomic_fetch_or(&ob.tx_key_slots, (uint16_t)(1u << slot), __ATOMIC_RELAXED);
    }
#endif
    struct ob_desc *descriptors = (struct ob_desc *)ob.tx_ring;
    volatile uint16_t *available = (volatile uint16_t *)(ob.tx_ring + 1024);
    descriptors[slot] = (struct ob_desc){ob_pa(buffer), (uint32_t)sizeof(header) + length, 0, 0};
    available[2 + slot] = slot;
    ob_barrier();
    available[1] = ++ob.tx_head;
    ob_barrier();
    ob_write32(0x50, OB_QUEUE_TX);
#if XNU_HOSTED
    if (channel == OB_CH_KEYSTORE) ob_tx_erase_keys(used[1]);
#endif
    lck_mtx_unlock(&ob_tx_lock);
    oneios_bridge_counts[0]++;
    return 0;
}

void oneios_bridge_listen(uint16_t channel, oneios_bridge_handler fn, void *context) {
    if (channel >= OB_CH_COUNT) return;
    ob.listener[channel].context = context;
    ob_barrier();
    ob.listener[channel].fn = fn;
}

bool oneios_bridge_ready(void) { return ob.up && ob.channels != 0; }
uint32_t oneios_bridge_channels(void) { return ob.channels; }
uint32_t oneios_bridge_features(void) { return ob.features; }

static void ob_dispatch(uint8_t *message, uint32_t written) {
    struct ob_header header;
    if (written < sizeof(header)) return;
    memcpy(&header, message, sizeof(header));
#if XNU_HOSTED
    if (header.channel == OB_CH_KEYSTORE) {
        if (header.length <= written - sizeof(header) && ob.listener[OB_CH_KEYSTORE].fn) {
            ob.listener[OB_CH_KEYSTORE].fn(ob.listener[OB_CH_KEYSTORE].context, header.type,
                                         message + sizeof(header), header.length);
        }
        ob_wipe(message, written);
        return;
    }
#endif
    if (header.length > written - sizeof(header)) return;
    const uint8_t *payload = message + sizeof(header);
    if (header.channel == OB_CH_CONTROL) {
        if (header.type == OB_CTL_HELLO && header.length >= sizeof(struct ob_ctl_hello)) {
            struct ob_ctl_hello hello;
            memcpy(&hello, payload, sizeof(hello));
            ob.channels = hello.channels;
            ob.features = 0;
            if (header.length >= sizeof(struct ob_ctl_hello_ext)) {
                struct ob_ctl_hello_ext ext;
                memcpy(&ext, payload, sizeof(ext));
                if (ext.version == OB_PROTO_VERSION) ob.features = ext.features;
            }
            oneios_bridge_stage = 5;
            snprintf(oneios_bridge_status, sizeof(oneios_bridge_status), "up, host channels %#x", hello.channels);
            printf("ONEIOS BRIDGE: on: host protocol %u, channels %#x (1 control, 2 haptics, 4 Bluetooth)\n", hello.version, hello.channels);
        } else if (header.type == OB_CTL_SHUTDOWN) {
            // The return asked for a graceful power-off (xnuhost's return-graceful-ms). Hand it to the power-off path
            // so iOS shuts down the way it does for the user, then halts; xnuhost kills at the limit either way.
            printf("ONEIOS BRIDGE: host asked for a graceful shutdown (return)\n");
            oneios_power_request();
        }
        return;
    }
    if (header.channel < OB_CH_COUNT && ob.listener[header.channel].fn)
        ob.listener[header.channel].fn(ob.listener[header.channel].context, header.type, payload, header.length);
}

static void ob_rx_poll(void) {
    struct ob_desc *descriptors = (struct ob_desc *)ob.rx_ring;
    volatile uint16_t *available = (volatile uint16_t *)(ob.rx_ring + 1024);
    volatile uint16_t *used = (volatile uint16_t *)(ob.rx_ring + 2048);
    const volatile uint32_t *ring = (const volatile uint32_t *)(ob.rx_ring + 2052);
    uint16_t head = available[1];
    unsigned returned = 0;
    while (used[1] != ob.rx_used) {
        ob_barrier();
        uint32_t id = ring[(ob.rx_used % OB_SLOTS) * 2];
        uint32_t written = ring[(ob.rx_used % OB_SLOTS) * 2 + 1];
        if (id < OB_SLOTS) {
            if (written <= OB_MAX_MESSAGE) { oneios_bridge_counts[1]++; ob_dispatch(ob.rx_data[id], written); }
            descriptors[id] = (struct ob_desc){ob_pa(ob.rx_data[id]), OB_MAX_MESSAGE, VIRTQ_DESC_F_WRITE, 0};
            available[2 + (head + returned) % OB_SLOTS] = (uint16_t)id;
            ++returned;
        }
        ++ob.rx_used;
    }
    if (returned) {
        ob_barrier();
        available[1] = (uint16_t)(head + returned);
        ob_barrier();
        ob_write32(0x50, OB_QUEUE_RX);
        uint32_t interrupts = ob_read32(0x60) & 3;
        if (interrupts) ob_write32(0x64, interrupts);
    }
}

// The device's interrupt, in the primary interrupt context: the line is level, so it is acknowledged here.
static void ob_interrupt(void *context) {
    (void)context;
    uint32_t status = ob_read32(0x60) & 3;
    if (status) ob_write32(0x64, status);
    __atomic_fetch_add(&oneios_bridge_counts[3], 1, __ATOMIC_RELAXED);
    thread_wakeup_prim((event_t)&oneios_bridge_counts, FALSE, THREAD_AWAKENED);
}

static void ob_worker(void *parameter, wait_result_t result) {
    (void)parameter; (void)result;
    oneios_bridge_stage = 4;
    struct ob_ctl_hello hello = {OB_PROTO_VERSION, 0};
    (void)oneios_bridge_send(OB_CH_CONTROL, OB_CTL_HELLO, &hello, sizeof(hello));
    // The receive queue's VIRTQ_AVAIL_F_NO_INTERRUPT is off while the worker sleeps on the interrupt.
    if (ob.interrupt) { *(volatile uint16_t *)(ob.rx_ring + 1024) = 0; ob_barrier(); }
    for (;;) {
        const uint64_t seen = __atomic_load_n(&oneios_bridge_counts[3], __ATOMIC_RELAXED);
        ob_rx_poll();
#if XNU_HOSTED
        ob_tx_check_keys();
#endif
        if (!ob.interrupt) { IOSleep(OB_POLL_MS); continue; }
        uint64_t deadline;
        clock_interval_to_deadline(OB_GUARD_MS, NSEC_PER_MSEC, &deadline);
        assert_wait_deadline((event_t)&oneios_bridge_counts, THREAD_UNINT, deadline);
        if (__atomic_load_n(&oneios_bridge_counts[3], __ATOMIC_RELAXED) != seen) clear_wait(current_thread(), THREAD_AWAKENED);
        else (void)thread_block(THREAD_CONTINUE_NULL);
    }
}

// ---- /dev/oneios-oslog (root-only live os_log forwarder to OB_CH_OSLOG) -----------------------
// OneiOSBridge.c compiles in the Mach universe (osfmk/libsa defines dev_t as long and clock_t as
// struct clock *, which conflict with BSD's <sys/types.h>). Declare the exact BSD cdevsw/devfs/uio
// ABI here (matching bsd/sys/conf.h with 32-bit dev_t so arm64e PAC type discriminators match).
typedef int32_t ob_dev_t;
#define OB_MAKEDEV(x, y) ((ob_dev_t)(((x) << 24) | (y)))
#define OB_DEVFS_CHAR 0

struct buf;
struct proc;
struct tty;
struct uio;
struct ucred;
struct vfs_context;

typedef int  ob_open_close_t(ob_dev_t, int, int, struct proc *);
typedef int  ob_read_write_t(ob_dev_t, struct uio *, int);
typedef int  ob_ioctl_t(ob_dev_t, unsigned long, char *, int, struct proc *);
typedef int  ob_stop_t(struct tty *, int);
typedef int  ob_reset_t(int);
typedef int  ob_select_t(ob_dev_t, int, void *, struct proc *);
typedef int  ob_mmap_t(void);
typedef void ob_strategy_t(struct buf *);
typedef int  ob_rsvd_t(void);
typedef void ob_empty_t(void);

struct cdevsw {
    ob_open_close_t *d_open;
    ob_open_close_t *d_close;
    ob_read_write_t *d_read;
    ob_read_write_t *d_write;
    ob_ioctl_t      *d_ioctl;
    ob_stop_t       *d_stop;
    ob_reset_t      *d_reset;
    struct tty      **d_ttys;
    ob_select_t     *d_select;
    ob_mmap_t       *d_mmap;
    ob_strategy_t   *d_strategy;
    ob_rsvd_t       *d_reserved_1;
    ob_rsvd_t       *d_reserved_2;
    int             d_type;
};
_Static_assert(sizeof(struct cdevsw) == 112, "cdevsw layout");

extern int enodev(void);
extern void enodev_strat(void);
extern int cdevsw_add(int index, const struct cdevsw *csw);
extern void *devfs_make_node(ob_dev_t dev, int chrblk, uint32_t uid, uint32_t gid, int perms, const char *fmt, ...);
extern int64_t uio_resid(struct uio *a_uio);
extern int uiomove(const char *cp, int n, struct uio *uio);
extern struct vfs_context *vfs_context_current(void);
extern struct ucred *vfs_context_ucred(struct vfs_context *ctx);
extern uint32_t kauth_cred_getuid(struct ucred *cred);

static int ob_oslog_open(ob_dev_t dev, int flags, int devtype, struct proc *p) {
    (void)dev; (void)flags; (void)devtype; (void)p;
    struct vfs_context *ctx = vfs_context_current();
    struct ucred *cred = ctx ? vfs_context_ucred(ctx) : NULL;
    if (!cred || kauth_cred_getuid(cred) != 0) return EPERM;
    return 0;
}

static int ob_oslog_close(ob_dev_t dev, int flags, int devtype, struct proc *p) {
    (void)dev; (void)flags; (void)devtype; (void)p;
    return 0;
}

static int ob_oslog_write(ob_dev_t dev, struct uio *uio, int ioflag) {
    (void)dev; (void)ioflag;
    if (!uio) return EINVAL;
    if (!oneios_bridge_ready() || !(oneios_bridge_channels() & (1u << OB_CH_OSLOG))) return ENXIO;
    int error = 0;
    lck_mtx_lock(&ob_oslog_lock);
    while (uio_resid(uio) > 0) {
        int64_t resid = uio_resid(uio);
        int chunk = resid > (int64_t)OB_OSLOG_MAX_CHUNK ? (int)OB_OSLOG_MAX_CHUNK : (int)resid;
        error = uiomove((char *)ob_oslog_buf, chunk, uio);
        if (error != 0) break;
        if (oneios_bridge_send(OB_CH_OSLOG, OB_OSLOG_DATA, ob_oslog_buf, (uint32_t)chunk) != 0) {
            __atomic_fetch_add(&oneios_oslog_drops, 1, __ATOMIC_RELAXED);
        }
    }
    lck_mtx_unlock(&ob_oslog_lock);
    return error;
}

static const struct cdevsw ob_oslog_cdevsw = {
    .d_open = ob_oslog_open,
    .d_close = ob_oslog_close,
    .d_read = (ob_read_write_t *)(ob_empty_t *)&enodev,
    .d_write = ob_oslog_write,
    .d_ioctl = (ob_ioctl_t *)(ob_empty_t *)&enodev,
    .d_stop = (ob_stop_t *)(ob_empty_t *)&enodev,
    .d_reset = (ob_reset_t *)(ob_empty_t *)&enodev,
    .d_ttys = NULL,
    .d_select = (ob_select_t *)(ob_empty_t *)&enodev,
    .d_mmap = (ob_mmap_t *)(ob_empty_t *)&enodev,
    .d_strategy = (ob_strategy_t *)(ob_empty_t *)&enodev_strat,
    .d_reserved_1 = (ob_rsvd_t *)&enodev,
    .d_reserved_2 = (ob_rsvd_t *)&enodev,
    .d_type = 0,
};

static void ob_oslog_register(void) {
    if (ob_oslog_node) return;
    int major = cdevsw_add(-1, &ob_oslog_cdevsw);
    if (major < 0) {
        printf("ONEIOS BRIDGE: /dev/oneios-oslog failed: cdevsw_add returned %d\n", major);
        return;
    }
    ob_oslog_node = devfs_make_node(OB_MAKEDEV(major, 0), OB_DEVFS_CHAR, 0, 0, 0600, "oneios-oslog");
    if (!ob_oslog_node) {
        printf("ONEIOS BRIDGE: /dev/oneios-oslog failed: devfs_make_node returned NULL\n");
        return;
    }
    printf("ONEIOS BRIDGE: /dev/oneios-oslog ready\n");
}

void oneios_bridge_start(void) {
    static bool tried;
    uint32_t enabled = 1;
    DTEntry armio, node;
    const void *value;
    unsigned int size;
    uint64_t ranges[3], reg[2];
    if (tried) return;
    tried = true;
    PE_parse_boot_argn("oneios-bridge", &enabled, sizeof(enabled));
    if (!enabled) { printf("ONEIOS BRIDGE: off: oneios-bridge=0\n"); return; }
    if (SecureDTLookupEntry(NULL, "/arm-io", &armio) != kSuccess ||
        SecureDTGetProperty(armio, "ranges", &value, &size) != kSuccess || size < sizeof(ranges)) return;
    memcpy(ranges, value, sizeof(ranges));
    if (SecureDTLookupEntry(NULL, "/arm-io/bridge", &node) != kSuccess) {
        printf("ONEIOS BRIDGE: off: no /arm-io/bridge in the device tree (haptics and Bluetooth have no host)\n");
        return;
    }
    oneios_bridge_stage = 1;
    if (SecureDTGetProperty(node, "reg", &value, &size) != kSuccess || size != sizeof(reg)) return;
    memcpy(reg, value, sizeof(reg));
    if (reg[0] < ranges[0] || reg[1] < 0x108 || reg[1] > ranges[2] || reg[0] - ranges[0] > ranges[2] - reg[1]) return;
    ob.registers = ml_io_map((vm_offset_t)(reg[0] - ranges[0] + ranges[1]), 0x1000);
    if (!ob.registers || ob_read32(0x00) != 0x74726976 || ob_read32(0x04) != 2 || ob_read32(0x08) != OB_VIRTIO_DEVICE_ID) {
        printf("ONEIOS BRIDGE: off: no bridge device at /arm-io/bridge\n");
        return;
    }
    oneios_bridge_stage = 2;
    if (!ob_buffers()) { printf("ONEIOS BRIDGE: off: no memory for the queues\n"); return; }
    const char *why = ob_bring_up();
    if (why) {
        printf("ONEIOS BRIDGE: off: %s\n", why);
        (void)ob_reset();
        return;
    }
    oneios_bridge_stage = 3;
    ob.up = true;
    // The window's interrupt: xnuhost's tree calls it "interrupts", DarwinBoot's "droidvm,intid". Without one the worker polls.
    uint32_t intid = 0;
    if ((SecureDTGetProperty(node, "droidvm,intid", &value, &size) == kSuccess && size == sizeof(intid)) ||
        (SecureDTGetProperty(node, "interrupts", &value, &size) == kSuccess && size == sizeof(intid))) {
        memcpy(&intid, value, sizeof(intid));
        ob.interrupt = armcpu_spi_attach(intid, false, ob_interrupt, NULL, NULL, NULL) == 0;
    }
    thread_t thread;
    if (kernel_thread_start(ob_worker, NULL, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    else printf("ONEIOS BRIDGE: no worker thread: nothing from the host is received\n");
    ob_oslog_register();
}

// Touch, buttons and the light sensor's HID device: the hosted kernel's HID archive (kernel/patches/oneios-hosted/hid,
// OneiOSHidInput.cpp), which subclasses the kernel collection's IOHIDDevice and so is linked only into a kernel built
// for that collection (kernel/build-hosted.sh). Weak: a kernel linked without the archive starts none.
__attribute__((weak)) void oneios_hid_input_start(void) {}
// The speaker and the microphone: the hosted kernel's audio archive (kernel/patches/oneios-hosted/audio,
// OneiOSAudio.c: UniXNU-droidvm's virtio-snd transport and IOAudio2Devices). Weak: a kernel without it has none.
__attribute__((weak)) void oneios_audio_start(void) {}
// The Wi-Fi, en0 on the phone's radio: the hosted kernel's network archive (kernel/patches/oneios-hosted/net,
// OneiOSWifi.cpp: the Wi-Fi controller and interface under the collection's IOEthernetController and
// IOEthernetInterface, UniXNU-droidvm's virtio-net transport). Weak: a kernel without it has no network interface.
__attribute__((weak)) void oneios_net_start(void) {}
// The video encoder and decoder: the hosted kernel's codec archive (kernel/patches/oneios-hosted/codec, OneiOSCodec.c:
// UniXNU-droidvm's virtio-media transport, VideoToolbox's paravirtualized codec host and user client). It drives
// xnuhost's "droidvm,virtio-media" device (runtime/bridges/encoder) so iOS's VideoToolbox encodes HEVC/H.264 and
// CMPhoto writes HEIC. Weak: a kernel without the archive publishes no codec (VideoToolbox keeps its software codecs).
__attribute__((weak)) void oneios_codec_start(void) {}
__attribute__((weak)) void oneios_baseband_start(void) {}
// The graceful shutdown the return asks for (OB_CTL_SHUTDOWN above). The real power-off is a guest userspace helper
// the Mac builds (userland/helpers/oneios-shutdown, docs/booter.md "The return"), which runs iOS's clean power-off so
// SpringBoard tears down and persists its boot overlay for the next boot. Weak default: nothing, so a kernel or image
// without the helper is simply killed at return-graceful-ms, exactly as before (the way back is never at risk).
__attribute__((weak)) void oneios_power_request(void) {}

void oneios_drivers_start(void) {
    oneios_bridge_start();
    (void)oneios_haptic_start();
    oneios_vibrator_start();
    oneios_button_haptics_start();
    oneios_bt_start();
    oneios_backlight_start();
    oneios_battery_start();
    oneios_thermal_start();
    oneios_camera_start();
    oneios_hid_input_start();   // after the backlight: the light sensor's device listens to its readings
    oneios_net_start();
    oneios_audio_start();
    oneios_codec_start();
    oneios_baseband_start();
}
