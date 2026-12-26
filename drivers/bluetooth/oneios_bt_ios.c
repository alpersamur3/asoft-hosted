/*
 * SPDX-License-Identifier: MIT
 *
 * OneiOS Bluetooth: the iOS H4 transport core. One client at a time: the kernel control
 * com.apple.uart.bluetooth (oneios_bt_ctl.c) or the device /dev/uart.bluetooth (oneios_bt_dev.c); a new
 * client empties the queue and resets the per-client answers.
 *
 * Ported from iOSPlus10 (2600-laurel-bluetooth-wcn3990.patch, bsd/dev/laurel_bt_ios.c, negroni 0332).
 * Kept: the client slot, the 64 KiB queue of whole H4 packets, the TX framing, the answers of
 * oneios_bt_h4.c (vendor commands never reach the controller), the log lines. Replaced: the UART.
 *   RX: the host bridge hands over whole HCI packets (drivers/bridge, channel OB_CH_HCI, the message
 *       type is the H4 indicator); they are queued with the indicator in front. No in-band sleep
 *       bytes: the phone's HAL keeps those to itself.
 *   TX: each framed packet goes to the host without its indicator, as the message type.
 *   Power follows the client (negroni 0335, which the Mi A3 port left out): the first client asks the
 *       host to open the controller (the HAL powers it and loads its firmware, a few seconds), the
 *       last one to close it. A send waits up to 60 s for the controller.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <kern/clock.h>
#include "oneios_bt.h"
#include "oneios_bridge.h"

extern kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
extern void thread_deallocate(thread_t);

#define RXQ_SIZE        (64u << 10)
#define WAIT_READY_S    60
#define PUMP_GUARD_MS   20u

#define OBT_SAY_PACKETS 40u

static LCK_GRP_DECLARE(ios_grp, "oneios_bt");
static LCK_MTX_DECLARE(ios_lock, &ios_grp);     /* state, queue, owner */
static LCK_MTX_DECLARE(tx_lock, &ios_grp);      /* TX framing and packet order */

static struct {
	bool started, failed;
	volatile uint32_t host_state;           /* OB_HCI_STATE_* as the host last said */
	uint32_t owner, unit;
	uint8_t q[RXQ_SIZE];
	uint32_t qh, qt, qn;
	struct obt_shim shim;
	uint8_t rx[OBT_H4_MAX];                 /* bridge worker only */
	uint8_t tx[OBT_H4_MAX];                 /* tx_lock */
	uint32_t txn;
	uint32_t n_tx, n_rx, n_local, n_drop;
	uint32_t said_tx, said_rx;              /* commands and events logged for this client (the first OBT_SAY_PACKETS) */
	uint8_t address[6];
	int pump_event;
} t;
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX /* united: macOS only */

/*
 * HCI trace (0094, a debugging aid): every command with its opcode, every event with its status and the opcode it
 * answers, connection and disconnection with status, handle and reason, and the ACL traffic of each handle (one line for a
 * new handle, then at each power of two per direction). Advertising and inquiry reports and Number Of Completed Packets
 * are left out: they flood. OBT_TRACE_LINES lines in all (not reset when a client comes and goes).
 */
#define OBT_TRACE_LINES 5000u
#define OBT_TRACE_HANDLES 8
static volatile uint32_t trace_lines;
static volatile uint32_t trace_gen;             /* bumped by a Disconnection Complete: the handle tables start over */
static struct trace_acl {
	uint32_t gen;
	uint16_t handle[OBT_TRACE_HANDLES];
	uint32_t count[OBT_TRACE_HANDLES];
	uint32_t used;
} trace_acl_tx, trace_acl_rx;                   /* tx: the tx_lock holder; rx: the bridge worker */

static bool
trace_room(void)
{
	return __atomic_load_n(&trace_lines, __ATOMIC_RELAXED) < OBT_TRACE_LINES;
}

#define OBT_TRACE(fmt, ...) do { \
		uint32_t n_ = __atomic_fetch_add(&trace_lines, 1u, __ATOMIC_RELAXED); \
		if (n_ < OBT_TRACE_LINES) { \
			printf("ASOFT BT: trace #%u: " fmt, n_ + 1u, ##__VA_ARGS__); \
			if (n_ + 1u == OBT_TRACE_LINES) { \
				printf("ASOFT BT: trace: the %u lines are used; no more\n", OBT_TRACE_LINES); \
			} \
		} \
	} while (0)

static void
trace_acl(struct trace_acl *tb, const char *dir, uint16_t handle, uint32_t length)
{
	uint32_t gen = __atomic_load_n(&trace_gen, __ATOMIC_RELAXED);
	if (tb->gen != gen) {
		bzero(tb, sizeof(*tb));
		tb->gen = gen;
	}
	for (uint32_t i = 0; i < tb->used; i++) {
		if (tb->handle[i] == handle) {
			uint32_t c = ++tb->count[i];
			if ((c & (c - 1)) == 0) {
				OBT_TRACE("ACL %s handle 0x%03x: %u packets so far (this one %u bytes)\n", dir, handle, c, length);
			}
			return;
		}
	}
	if (tb->used < OBT_TRACE_HANDLES) {
		tb->handle[tb->used] = handle;
		tb->count[tb->used] = 1;
		tb->used++;
	}
	OBT_TRACE("ACL %s handle 0x%03x: first packet, %u bytes\n", dir, handle, length);
}

/* Parameter bytes of the commands and events that decide a connection, never a peer's address or a key ("..": left out). */
static void
trace_hex(const char *what, unsigned code, const uint8_t *b, uint32_t n, uint32_t hide, uint32_t hidden)
{
	static const char digit[] = "0123456789abcdef";
	char s[3 * 48 + 1];
	uint32_t o = 0;

	for (uint32_t i = 0; i < n && i < 48u; i++) {
		bool h = i >= hide && i < hide + hidden;
		s[o++] = h ? '.' : digit[b[i] >> 4];
		s[o++] = h ? '.' : digit[b[i] & 15];
		s[o++] = ' ';
	}
	s[o] = 0;
	OBT_TRACE("%s 0x%04x bytes: %s\n", what, code, s);
}

static void
trace_command_bytes(const uint8_t *p, uint32_t n)
{
	const unsigned op = (unsigned)(p[1] | p[2] << 8);
	uint32_t len = p[3], hide = 0, hidden = 0;

	if (len > n - 4u) {
		len = n - 4u;
	}
	switch (op) {
	case 0x2043: hide = 3; hidden = 6; break;       /* LE Extended Create Connection: the peer address */
	case 0x200d: hide = 6; hidden = 6; break;       /* LE Create Connection: the peer address */
	case 0x2011: case 0x2012: hide = 1; hidden = 6; break;  /* filter accept list: the address */
	case 0x2005:                                    /* LE Set Random Address: its kind only */
		if (len == 6) {
			OBT_TRACE("command 0x2005: random address, top two bits %u\n", p[9] >> 6);
		}
		return;
	case 0x0401: case 0x0406: case 0x0c31: case 0x0c33: case 0x041d: case 0x080f: case 0x0c01: case 0x0c1a: case 0x2001: case 0x200b:
	case 0x200c: case 0x2013: case 0x2016: case 0x2024: case 0x2031: case 0x2041: case 0x2042: case 0x2074:
	case 0x207d:
		break;
	default:
		return;
	}
	trace_hex("command", op, p + 4, len, hide, hidden);
}

/*
 * What an ACL packet carries, from its first bytes only: L2CAP channel and code. SMP: the code alone (the rest can be a
 * key or an address). ATT: opcode and attribute handle, never a value (a keyboard's values are what is typed).
 * a: the HCI ACL header, n bytes in all.
 */
#define OBT_TRACE_L2CAP 300u
static volatile uint32_t trace_l2cap_lines, trace_done_lines;

static void
trace_l2cap(const char *dir, const uint8_t *a, uint32_t n)
{
	if (n < 8u || ((a[1] >> 4) & 3u) == 1u) {       /* too short, or a continuation fragment */
		return;
	}
	const unsigned cid = (unsigned)(a[6] | a[7] << 8);
	uint32_t show = cid == 0x0006 || cid == 0x0007 ? 1u : cid == 0x0005 || cid == 0x0001 ? 4u : cid == 0x0004 ? 3u : 1u;

	if (show > n - 8u) {
		show = n - 8u;
	}
	if (__atomic_fetch_add(&trace_l2cap_lines, 1u, __ATOMIC_RELAXED) >= OBT_TRACE_L2CAP) {
		return;
	}
	OBT_TRACE("L2CAP %s cid 0x%04x, %u bytes\n", dir, cid, (unsigned)(a[4] | a[5] << 8));
	if (cid <= 0x0007u) {
		trace_hex("L2CAP code, cid", cid, a + 8, show, 0, 0);
	}
}

/* h: a whole H4 packet from the controller (rx[0] = type) */
static void
trace_rx(const uint8_t *h, uint32_t n)
{
	if (!trace_room() || n < 2) {
		return;
	}
	if (h[0] == 2 && n >= 3) {
		trace_l2cap("rx", h + 1, n - 1u);
		trace_acl(&trace_acl_rx, "rx", (uint16_t)((h[1] | h[2] << 8) & 0x0fff), n - 1u);
		return;
	}
	if (h[0] != 4 || n < 4) {
		return;
	}
	const uint8_t ev = h[1];
	switch (ev) {
	case 0x02: case 0x22: case 0x2f:                /* inquiry results */
		return;
	case 0x13:                                      /* Number Of Completed Packets: the first OBT_TRACE_L2CAP */
		for (uint32_t i = 0; i < h[3] && 8u + 4u * i <= n; i++) {
			if (__atomic_fetch_add(&trace_done_lines, 1u, __ATOMIC_RELAXED) >= OBT_TRACE_L2CAP) {
				break;
			}
			OBT_TRACE("completed packets: handle 0x%03x, %u\n", (unsigned)((h[4 + 4 * i] | h[5 + 4 * i] << 8) & 0x0fff),
			    (unsigned)(h[6 + 4 * i] | h[7 + 4 * i] << 8));
		}
		return;
	case 0x0e:
		if (n >= 7) {
			OBT_TRACE("event Command Complete for 0x%04x, status 0x%02x\n", (unsigned)(h[4] | h[5] << 8), h[6]);
			const unsigned op = (unsigned)(h[4] | h[5] << 8);
			if (op == 0x1005 || op == 0x2002 || op == 0x2060 || op == 0x0c31 || op == 0x0c33) {
				trace_hex("returns", op, h + 6, n - 6u, 0, 0);
			}
		}
		return;
	case 0x0f:
		if (n >= 7) {
			OBT_TRACE("event Command Status for 0x%04x, status 0x%02x\n", (unsigned)(h[5] | h[6] << 8), h[3]);
		}
		return;
	case 0x03:
		if (n >= 6) {
			OBT_TRACE("event Connection Complete: status 0x%02x, handle 0x%03x\n", h[3], (unsigned)((h[4] | h[5] << 8) & 0x0fff));
		}
		return;
	case 0x05:
		if (n >= 7) {
			OBT_TRACE("event Disconnection Complete: status 0x%02x, handle 0x%03x, reason 0x%02x\n", h[3],
			    (unsigned)((h[4] | h[5] << 8) & 0x0fff), h[6]);
			__atomic_fetch_add(&trace_gen, 1u, __ATOMIC_RELAXED);
		}
		return;
	case 0x3e:
		if (h[3] == 0x02 || h[3] == 0x0d) {             /* LE advertising reports, extended ones */
			return;
		}
		if ((h[3] == 0x01 || h[3] == 0x0a) && n >= 8) {
			OBT_TRACE("event LE Connection Complete (subevent 0x%02x): status 0x%02x, handle 0x%03x\n", h[3], h[4],
			    (unsigned)((h[5] | h[6] << 8) & 0x0fff));
			const uint32_t at = h[3] == 0x01 ? 15u : 27u;   /* interval, past the address(es) */
			if (n >= at + 6u) {
				OBT_TRACE("  role %u, peer address type %u, interval %u, latency %u, timeout %u\n", h[7], h[8],
				    (unsigned)(h[at] | h[at + 1] << 8), (unsigned)(h[at + 2] | h[at + 3] << 8), (unsigned)(h[at + 4] | h[at + 5] << 8));
			}
		} else if (h[3] == 0x03 || h[3] == 0x04 || h[3] == 0x07 || h[3] == 0x0c || h[3] == 0x14) {
			trace_hex("event LE meta", h[3], h + 4, n - 4u, 0, 0);
		} else {
			OBT_TRACE("event LE meta, subevent 0x%02x, %u bytes\n", h[3], n - 1u);
		}
		return;
	case 0x01: case 0x0c:                           /* Inquiry Complete, Read Remote Version Complete */
		trace_hex("event", ev, h + 3, n - 3u, 0, 0);
		return;
	case 0xff:                                      /* vendor event: its first two bytes */
		trace_hex("event", ev, h + 3, n - 3u < 2u ? n - 3u : 2u, 0, 0);
		return;
	default:
		OBT_TRACE("event 0x%02x, %u bytes\n", ev, h[2]);
		return;
	}
}

/* p: a whole H4 packet from bluetoothd (p[0] = type); local: this driver answered it itself */
static void
trace_tx(const uint8_t *p, uint32_t n, bool local)
{
	if (!trace_room() || n < 3) {
		return;
	}
	if (p[0] == 1 && n >= 4) {
		OBT_TRACE("command 0x%04x, %u parameter bytes%s\n", (unsigned)(p[1] | p[2] << 8), p[3], local ? " (answered here)" : "");
		trace_command_bytes(p, n);
	} else if (p[0] == 2) {
		trace_l2cap("tx", p + 1, n - 1u);
		trace_acl(&trace_acl_tx, "tx", (uint16_t)((p[1] | p[2] << 8) & 0x0fff), n - 1u);
	}
}
#endif /* united */

bool
obt_ios_ready(void)
{
	return t.started && t.host_state == OB_HCI_STATE_READY;
}

/* ios_lock held */
static void
q_put(const uint8_t *p, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		t.q[t.qh] = p[i];
		t.qh = (t.qh + 1u) % RXQ_SIZE;
	}
	t.qn += n;
}

uint32_t
obt_ios_take(uint8_t *b, uint32_t max)
{
	uint32_t n = 0;

	lck_mtx_lock(&ios_lock);
	while (n < max && t.qn) {
		b[n++] = t.q[t.qt];
		t.qt = (t.qt + 1u) % RXQ_SIZE;
		t.qn--;
	}
	lck_mtx_unlock(&ios_lock);
	return n;
}

uint32_t
obt_ios_queued(void)
{
	return t.qn;
}

/* one whole packet toward the client (dropped without a client or room) */
static void
deliver(const uint8_t *p, uint32_t n)
{
	uint32_t owner;

	lck_mtx_lock(&ios_lock);
	owner = t.owner;
	if (owner && RXQ_SIZE - t.qn >= n) {
		q_put(p, n);
	} else {
		t.n_drop++;
		owner = 0;
	}
	lck_mtx_unlock(&ios_lock);
	if (owner == 1) {
		obt_ctl_wakeup();
		thread_wakeup((event_t)&t.pump_event);
	} else if (owner == 2) {
		obt_dev_wakeup();
	} else if (owner == 3) {
		obt_sk_wakeup();
		thread_wakeup((event_t)&t.pump_event);
	}
}

/* From the host (the bridge's worker thread): an HCI packet or the controller's state. */
static void
from_host(void *context __unused, uint16_t type, const uint8_t *payload, uint32_t length)
{
	if (type == OB_HCI_STATE && length >= sizeof(struct ob_hci_state)) {
		struct ob_hci_state s;
		memcpy(&s, payload, sizeof(s));
		t.host_state = s.state;
		if (s.state == OB_HCI_STATE_READY) {
			if (obt_addr_ok(s.bd_addr)) {
				memcpy(t.address, s.bd_addr, 6);
				oneios_bt_adt_publish(s.bd_addr);
			}
			OBT_SAY("host: controller ready, address %02x:%02x:%02x:%02x:%02x:%02x%s\n", s.bd_addr[0], s.bd_addr[1],
			    s.bd_addr[2], s.bd_addr[3], s.bd_addr[4], s.bd_addr[5],
			    obt_addr_ok(s.bd_addr) ? "" : " (not a usable one: the device tree's stays)");
		} else {
			OBT_SAY("host: controller %s\n", s.state == OB_HCI_STATE_FAILED ? "failed (the HAL did not initialise it)" : "off");
		}
		return;
	}
	if (type < OB_HCI_ACL || type > OB_HCI_ISO || length == 0 || length + 1u > OBT_H4_MAX) {
		return;                         /* a controller sends ACL, SCO, events and ISO */
	}
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX /* united: macOS only */
	/* Qualcomm controllers send their firmware's log as ACL data on handles 0x2EDC and 0x2EDD (Linux btqca); no link */
	if (type == OB_HCI_ACL && length >= 2 && payload[1] == 0x2e && (payload[0] == 0xdc || payload[0] == 0xdd)) {
		return;
	}
#endif /* united */
	t.rx[0] = (uint8_t)type;
	memcpy(t.rx + 1, payload, length);
	if (obt_h4_frame_len(t.rx, length + 1u) != (int)(length + 1u)) {
		t.n_drop++;                     /* its own length field disagrees */
		return;
	}
	if (type == OB_HCI_EVENT) {
		(void)obt_fix_event(&t.shim, t.rx, length + 1u);
		/* the controller's first events: a Command Complete (0x0e) with its command and status */
		if (t.said_rx < OBT_SAY_PACKETS) {
			t.said_rx++;
			if (t.rx[1] == 0x0e && length >= 6) {
				OBT_SAY("controller: Command Complete for 0x%04x, status 0x%02x\n", (unsigned)(t.rx[4] | t.rx[5] << 8), t.rx[6]);
			} else {
				OBT_SAY("controller: event 0x%02x, %u bytes\n", t.rx[1], length);
			}
		}
	}
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX /* united: macOS only */
	trace_rx(t.rx, length + 1u);
#endif /* united */
	t.n_rx++;
	deliver(t.rx, length + 1u);
}

/* The control client's data is enqueued by one thread only (ctl_enqueuedata order; ctl_rcvd asks for more). */
static void
pump_thread(void *arg __unused, wait_result_t w __unused)
{
	for (;;) {
		uint64_t deadline;

		obt_ctl_pump();
		obt_sk_pump();
		clock_interval_to_deadline(PUMP_GUARD_MS, NSEC_PER_MSEC, &deadline);
		assert_wait_deadline((event_t)&t.pump_event, THREAD_UNINT, deadline);
		(void)thread_block(THREAD_CONTINUE_NULL);
	}
}

static int
wait_ready(void)
{
	for (unsigned i = 0; t.host_state == OB_HCI_STATE_OFF && !t.failed && i < WAIT_READY_S * 10; i++) {
		obt_sleep_ms(100);
	}
	return t.host_state == OB_HCI_STATE_READY ? 0 : EIO;
}

/* one whole H4 frame from userland, tx_lock held */
static int
tx_frame(uint8_t *p, uint32_t n)
{
	uint8_t ev[OBT_LOCAL_EVENT_MAX];
	unsigned len;

	if (p[0] == 1) {
		(void)obt_fix_command(p, n);
		len = obt_local_answer(&t.shim, p, n, ev);
		/* bluetoothd's first commands, and which of them this driver answers itself (Broadcom's vendor commands) */
		if (t.said_tx < OBT_SAY_PACKETS && n >= 4) {
			t.said_tx++;
			if (len) {
				OBT_SAY("bluetoothd: command 0x%04x, %u parameter bytes: answered here, status 0x%02x\n",
				    (unsigned)(p[1] | p[2] << 8), p[3], ev[6]);
			} else {
				OBT_SAY("bluetoothd: command 0x%04x, %u parameter bytes\n", (unsigned)(p[1] | p[2] << 8), p[3]);
			}
		}
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX /* united: macOS only */
		trace_tx(p, n, len != 0);
#endif /* united */
		if (len != 0) {
			t.n_local++;
			deliver(ev, len);
			return 0;
		}
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX /* united: macOS only */
	}
	if (p[0] != 1) {
		trace_tx(p, n, false);
#endif /* united */
	}
	t.n_tx++;
	return oneios_bridge_send(OB_CH_HCI, p[0], p + 1, n - 1u) == 0 ? 0 : EIO;
}

int
obt_ios_send(const uint8_t *b, uint32_t n)
{
	int e = wait_ready();

	lck_mtx_lock(&tx_lock);
	for (uint32_t i = 0; e == 0 && i < n; i++) {
		int fl;

		t.tx[t.txn++] = b[i];
		fl = obt_h4_frame_len(t.tx, t.txn);
		if (fl < 0) {
			t.txn = 0;              /* not an H4 frame start: drop the byte */
		} else if (fl > 0 && t.txn == (uint32_t)fl) {
			e = tx_frame(t.tx, t.txn);
			t.txn = 0;
		}
	}
	lck_mtx_unlock(&tx_lock);
	return e;
}

int
obt_ios_claim(uint32_t owner, uint32_t unit)
{
	int e = 0;

	lck_mtx_lock(&ios_lock);
	if (t.failed || !t.started) {
		e = ENXIO;                      /* Bluetooth off */
	} else if (t.owner) {
		e = EBUSY;
	} else {
		t.owner = owner;
		t.unit = unit;
		t.qh = t.qt = t.qn = 0;
		t.said_tx = t.said_rx = 0;
		bzero(&t.shim, sizeof(t.shim));
	}
	lck_mtx_unlock(&ios_lock);
	if (e == 0) {
		lck_mtx_lock(&tx_lock);
		t.txn = 0;
		lck_mtx_unlock(&tx_lock);
		t.host_state = OB_HCI_STATE_OFF;
		(void)oneios_bridge_send(OB_CH_HCI, OB_HCI_OPEN, NULL, 0);      /* power follows the client */
		OBT_SAY("ios: client %s connected; %s\n", owner == 1 ? "control" : owner == 2 ? "device" : "Skywalk pipe", oneios_bt_result());
	}
	return e;
}

void
obt_ios_release(uint32_t owner)
{
	bool was = false;

	lck_mtx_lock(&ios_lock);
	if (t.owner == owner) {
		t.owner = 0;
		t.qh = t.qt = t.qn = 0;
		was = true;
	}
	lck_mtx_unlock(&ios_lock);
	if (was) {
		(void)oneios_bridge_send(OB_CH_HCI, OB_HCI_CLOSE, NULL, 0);
	}
	OBT_SAY("ios: client gone (tx %u rx %u local %u dropped %u)\n", t.n_tx, t.n_rx, t.n_local, t.n_drop);
}

/* The pump thread looks now (the Skywalk pipe has bytes from bluetoothd). */
void
obt_ios_kick(void)
{
	thread_wakeup((event_t)&t.pump_event);
}

void
obt_ios_start(void)
{
	thread_t th;

	if (kernel_thread_start(pump_thread, NULL, &th) != KERN_SUCCESS) {
		obt_ios_fail("no pump thread");
		return;
	}
	thread_deallocate(th);
	oneios_bridge_listen(OB_CH_HCI, from_host, NULL);
	t.started = true;
}

void
obt_ios_fail(const char *why __unused)
{
	t.failed = true;
}
