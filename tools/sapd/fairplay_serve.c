// SPDX-License-Identifier: MIT
/*
 * liboneios-fairplay.dylib: FairPlay daemon companion for fairplayd.H2 on hosted iOS boots.
 *
 * Modes:
 * - Native passthrough + exit safety net (default when the kernel registers
 *   com_apple_driver_FairPlayIOKit or AvpFairPlayDriver via 0118): lets Apple's real fairplayd.H2
 *   run unmodified against our software FairPlayIOKit bridge so legitimate Apple ID / Music /
 *   App Store flows are never artificially denied by our stub. If real fairplayd.H2 returns from
 *   main() (which goes through dyld -> libSystem exit(), bypassing __DATA,__interpose on exit/_exit
 *   as observed in S24 Ultra boot12) or calls exit()/_exit() during startup (within 15 s) before
 *   staying resident, an atexit() handler + __attribute__((destructor)) + interposed exit/_exit
 *   catches the premature exit and falls back to the fast-fail MIG serve loop (reusing any live
 *   Mach receive ports fairplayd.H2 already checked in to) so AMS/Music/AppStore/Weather never hang.
 * - Fast-fail MIG responder (automatic on older kernels without com_apple_driver_FairPlayIOKit or
 *   AvpFairPlayDriver, or when ONEIOS_FP_FORCE_STUB=1 is set): checks in to com.apple.fairplayd
 *   and com.apple.fairplayd.versioned on direct per-port mach_msg worker threads (avoiding
 *   Protobox's Mach trap 20 denial), replies KERN_FAILURE, and calls mach_msg_destroy() to release
 *   complex OOL VM descriptors/vouchers on MIG 1200/1202.
 *
 * No DRM bypass, no fake licenses, no private framework imports, no hardcoded shared-cache offsets.
 * Set ONEIOS_FP_WATCH_ONLY=1 to opt out completely (pure passthrough, no exit fallback).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <os/log.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

extern mach_port_t bootstrap_port;
extern kern_return_t bootstrap_check_in(mach_port_t bp, const char *service_name, mach_port_t *server_port);

#define ONEIOS_INTERPOSE(replacement, replacee) \
	__attribute__((used)) static const struct { \
		const void *replacement_fn; \
		const void *replacee_fn; \
	} _oneios_interpose_##replacee \
	__attribute__((section("__DATA,__interpose"))) = { \
		(const void *)(replacement), \
		(const void *)(replacee) \
	};

typedef struct {
	mach_msg_header_t Head;
	NDR_record_t NDR;
	kern_return_t RetCode;
} oneios_mig_reply_error_t;

typedef struct {
	const char *name;
	mach_port_t port;
} fairplay_port_ctx_t;

static bool g_bridge_passthrough;
static bool g_fallback_entered;
static struct timespec g_start_ts;

/* Ports checked in by real fairplayd.H2 before an unexpected startup exit, reused on fallback. */
static pthread_mutex_t g_checked_mu = PTHREAD_MUTEX_INITIALIZER;
static struct {
	char name[64];
	mach_port_t port;
} g_checked_ports[4];
static size_t g_checked_count;

static void
record_checked_port(const char *service_name, mach_port_t port)
{
	if (service_name == NULL || !MACH_PORT_VALID(port)) {
		return;
	}
	pthread_mutex_lock(&g_checked_mu);
	for (size_t i = 0; i < g_checked_count; ++i) {
		if (strcmp(g_checked_ports[i].name, service_name) == 0) {
			g_checked_ports[i].port = port;
			pthread_mutex_unlock(&g_checked_mu);
			return;
		}
	}
	if (g_checked_count < sizeof(g_checked_ports) / sizeof(g_checked_ports[0])) {
		strlcpy(g_checked_ports[g_checked_count].name, service_name,
		    sizeof(g_checked_ports[g_checked_count].name));
		g_checked_ports[g_checked_count].port = port;
		g_checked_count++;
	}
	pthread_mutex_unlock(&g_checked_mu);
}

static mach_port_t
find_checked_port(const char *service_name)
{
	mach_port_t found = MACH_PORT_NULL;
	pthread_mutex_lock(&g_checked_mu);
	for (size_t i = 0; i < g_checked_count; ++i) {
		if (strcmp(g_checked_ports[i].name, service_name) == 0) {
			found = g_checked_ports[i].port;
			break;
		}
	}
	pthread_mutex_unlock(&g_checked_mu);
	return found;
}

static long
elapsed_ms_since_start(void)
{
	struct timespec now;
	if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
		return 0;
	}
	return (now.tv_sec - g_start_ts.tv_sec) * 1000L +
	    (now.tv_nsec - g_start_ts.tv_nsec) / 1000000L;
}

static void
say(const char *format, ...)
{
	static bool console_denied;
	char line[320];
	va_list ap;
	int n, fd;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n <= 0) {
		return;
	}
	if (n > (int)sizeof(line) - 1) {
		n = (int)sizeof(line) - 1;
	}
	os_log_with_type(OS_LOG_DEFAULT, OS_LOG_TYPE_DEFAULT, "%{public}s", line);
	if (!__atomic_load_n(&console_denied, __ATOMIC_RELAXED)) {
		fd = open("/dev/console", O_WRONLY | O_NOCTTY);
		if (fd >= 0) {
			(void)write(fd, line, (size_t)n);
			close(fd);
		} else if (errno == EPERM || errno == EACCES) {
			__atomic_store_n(&console_denied, true, __ATOMIC_RELAXED);
		}
	}
}

/*
 * Probe whether the hosted kernel's software FairPlayIOKit bridge (0118) registers Apple's real
 * driver classes (`com_apple_driver_FairPlayIOKit` for non-VMM or `AvpFairPlayDriver` for VMM).
 * Uses dlopen/dlsym so liboneios-fairplay.dylib stays linked to libSystem only.
 */
static bool
kernel_has_real_fairplay_driver(bool *has_main, bool *has_avp)
{
	typedef void *(*matching_fn_t)(const char *);
	typedef mach_port_t (*get_service_fn_t)(mach_port_t, void *);
	typedef kern_return_t (*obj_release_fn_t)(mach_port_t);

	*has_main = false;
	*has_avp = false;
	void *iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
	if (iokit == NULL) {
		return false;
	}
	matching_fn_t fn_matching = (matching_fn_t)dlsym(iokit, "IOServiceMatching");
	get_service_fn_t fn_get = (get_service_fn_t)dlsym(iokit, "IOServiceGetMatchingService");
	obj_release_fn_t fn_release = (obj_release_fn_t)dlsym(iokit, "IOObjectRelease");
	if (!fn_matching || !fn_get || !fn_release) {
		return false;
	}

	void *m1 = fn_matching("com_apple_driver_FairPlayIOKit");
	if (m1 != NULL) {
		mach_port_t svc = fn_get(MACH_PORT_NULL, m1);
		if (MACH_PORT_VALID(svc)) {
			*has_main = true;
			(void)fn_release(svc);
		}
	}
	void *m2 = fn_matching("AvpFairPlayDriver");
	if (m2 != NULL) {
		mach_port_t svc = fn_get(MACH_PORT_NULL, m2);
		if (MACH_PORT_VALID(svc)) {
			*has_avp = true;
			(void)fn_release(svc);
		}
	}
	return *has_main || *has_avp;
}

/*
 * Serve a single FairPlay MachService port directly with mach_msg().
 *
 * Why one thread per port instead of a Mach port set: Apple's Protobox sandbox for fairplayd.H2
 * denies Mach trap 20 (_kernelrpc_mach_port_move_member_trap), which silently leaves a port set
 * empty while launchd's checked-in receive ports sit unread and every AMS client hangs forever.
 * Receiving directly on each checked-in port avoids port-set manipulation completely.
 */
static void *
serve_one_port(void *arg)
{
	fairplay_port_ctx_t ctx = *(const fairplay_port_ctx_t *)arg;
	unsigned long handled = 0;

	say("oneios-fairplay-stub: serving %s (port %#x) directly with fast-fail MIG errors\n",
	    ctx.name, (unsigned)ctx.port);

	for (;;) {
		union {
			mach_msg_header_t Head;
			unsigned char space[8192];
		} req;
		kern_return_t kr = mach_msg(&req.Head, MACH_RCV_MSG, 0, sizeof(req), ctx.port,
		    MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);

		if (kr != KERN_SUCCESS) {
			if (handled < 32) {
				say("oneios-fairplay-stub: %s mach_msg recv failed %#x\n", ctx.name, kr);
			}
			if (kr == MACH_RCV_INVALID_NAME || kr == MACH_RCV_PORT_DIED ||
			    kr == MACH_RCV_PORT_CHANGED) {
				say("oneios-fairplay-stub: %s receive port invalid (%#x); stopping worker\n",
				    ctx.name, kr);
				break;
			}
			continue;
		}
		int id = req.Head.msgh_id;
		mach_msg_size_t req_size = req.Head.msgh_size;
		bool complex = (req.Head.msgh_bits & MACH_MSGH_BITS_COMPLEX) != 0;
		mach_port_t reply = req.Head.msgh_remote_port;
		handled++;
		if (MACH_PORT_VALID(reply)) {
			oneios_mig_reply_error_t rep;

			memset(&rep, 0, sizeof(rep));
			rep.Head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
			rep.Head.msgh_size = sizeof(rep);
			rep.Head.msgh_remote_port = reply;
			rep.Head.msgh_local_port = MACH_PORT_NULL;
			rep.Head.msgh_voucher_port = MACH_PORT_NULL;
			rep.Head.msgh_id = id + 100;
			rep.NDR = NDR_record;
			rep.RetCode = KERN_FAILURE;
			kr = mach_msg(&rep.Head, MACH_SEND_MSG, sizeof(rep), 0, MACH_PORT_NULL,
			    MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
			if (handled <= 32 || (handled % 100) == 0) {
				say("oneios-fairplay-stub: %s MIG id %d (size %u%s) -> KERN_FAILURE (send %#x, total %lu)\n",
				    ctx.name, id, (unsigned)req_size, complex ? ", complex" : "", kr, handled);
			}
		} else if (handled <= 32) {
			say("oneios-fairplay-stub: %s MIG id %d (size %u%s) had no reply port (total %lu)\n",
			    ctx.name, id, (unsigned)req_size, complex ? ", complex" : "", handled);
		}
		/*
		 * Release all complex OOL buffers, port descriptors, and vouchers attached to the
		 * request (MIG 1200 and 1202 always carry OOL VM descriptors) without touching our
		 * checked-in receive port (msgh_local_port) or the already-moved reply port.
		 */
		req.Head.msgh_local_port = MACH_PORT_NULL;
		req.Head.msgh_remote_port = MACH_PORT_NULL;
		req.Head.msgh_bits &= ~(mach_msg_bits_t)(MACH_MSGH_BITS_LOCAL_MASK | MACH_MSGH_BITS_REMOTE_MASK);
		mach_msg_destroy(&req.Head);
	}
	return NULL;
}

typedef void *oneios_xpc_object_t;
typedef void *oneios_xpc_type_t;
typedef void (^oneios_xpc_handler_t)(oneios_xpc_object_t);

static void
start_xpc_fast_fail(void)
{
	typedef oneios_xpc_object_t (*create_fn_t)(const char *, dispatch_queue_t, uint64_t);
	typedef void (*set_handler_fn_t)(oneios_xpc_object_t, oneios_xpc_handler_t);
	typedef void (*conn_op_fn_t)(oneios_xpc_object_t);
	typedef oneios_xpc_type_t (*get_type_fn_t)(oneios_xpc_object_t);

	create_fn_t fn_create = (create_fn_t)dlsym(RTLD_DEFAULT, "xpc_connection_create_mach_service");
	set_handler_fn_t fn_set_handler = (set_handler_fn_t)dlsym(RTLD_DEFAULT, "xpc_connection_set_event_handler");
	conn_op_fn_t fn_resume = (conn_op_fn_t)dlsym(RTLD_DEFAULT, "xpc_connection_resume");
	conn_op_fn_t fn_cancel = (conn_op_fn_t)dlsym(RTLD_DEFAULT, "xpc_connection_cancel");
	get_type_fn_t fn_get_type = (get_type_fn_t)dlsym(RTLD_DEFAULT, "xpc_get_type");
	oneios_xpc_type_t type_conn = dlsym(RTLD_DEFAULT, "_xpc_type_connection");

	if (!fn_create || !fn_set_handler || !fn_resume || !fn_cancel || !fn_get_type || !type_conn) {
		return;
	}
	static oneios_xpc_object_t listener;
	dispatch_queue_t q = dispatch_queue_create("com.oneios.fairplay.xpc", DISPATCH_QUEUE_SERIAL);
	/* XPC_CONNECTION_MACH_SERVICE_LISTENER == (1 << 0) */
	listener = fn_create("com.apple.fairplayd.xpc", q, 1ULL);
	if (listener == NULL) {
		return;
	}
	fn_set_handler(listener, ^(oneios_xpc_object_t event) {
		if (event != NULL && fn_get_type(event) == type_conn) {
			fn_set_handler(event, ^(__unused oneios_xpc_object_t msg) {});
			fn_resume(event);
			fn_cancel(event);
		}
	});
	fn_resume(listener);
	say("oneios-fairplay-stub: rejecting peers on com.apple.fairplayd.xpc (fast-fail)\n");
}

static void
fairplay_serve(void)
{
	static const char *const services[] = {
		"com.apple.fairplayd",
		"com.apple.fairplayd.versioned",
	};
	static fairplay_port_ctx_t active[sizeof(services) / sizeof(services[0])];
	size_t checked = 0;

	for (size_t i = 0; i < sizeof(services) / sizeof(services[0]); ++i) {
		mach_port_t sp = find_checked_port(services[i]);
		if (MACH_PORT_VALID(sp)) {
			mach_port_type_t ptype = 0;
			if (mach_port_type(mach_task_self(), sp, &ptype) == KERN_SUCCESS &&
			    (ptype & MACH_PORT_TYPE_RECEIVE) != 0) {
				active[checked].name = services[i];
				active[checked].port = sp;
				checked++;
				say("oneios-fairplay-stub: reusing %s (port %#x) checked in by fairplayd\n",
				    services[i], (unsigned)sp);
				continue;
			}
			say("oneios-fairplay-stub: recorded %s port %#x no longer holds receive right; "
			    "re-checking in\n", services[i], (unsigned)sp);
		}
		kern_return_t kr = bootstrap_check_in(bootstrap_port, services[i], &sp);
		if (kr == KERN_SUCCESS && MACH_PORT_VALID(sp)) {
			active[checked].name = services[i];
			active[checked].port = sp;
			checked++;
			say("oneios-fairplay-stub: checked in to %s (port %#x)\n",
			    services[i], (unsigned)sp);
		} else {
			say("oneios-fairplay-stub: bootstrap_check_in(%s) failed %#x\n", services[i], kr);
		}
	}
	if (checked == 0) {
		say("oneios-fairplay-stub: checked in to no FairPlay service; cannot enter fallback\n");
		return;
	}
	say("oneios-fairplay-stub: serving %zu FairPlay MachService(s) with fast-fail MIG errors (direct per-port)\n",
	    checked);
	start_xpc_fast_fail();

	for (size_t i = 0; i + 1 < checked; ++i) {
		pthread_t tid;
		int err = pthread_create(&tid, NULL, serve_one_port, &active[i]);
		if (err != 0) {
			say("oneios-fairplay-stub: pthread_create(%s) failed %d\n", active[i].name, err);
		} else {
			pthread_detach(tid);
		}
	}
	serve_one_port(&active[checked - 1]);
}

static kern_return_t
oneios_bootstrap_check_in(mach_port_t bp, const char *service_name, mach_port_t *server_port)
{
	kern_return_t kr = bootstrap_check_in(bp, service_name, server_port);
	if (kr == KERN_SUCCESS && service_name != NULL && server_port != NULL &&
	    MACH_PORT_VALID(*server_port)) {
		record_checked_port(service_name, *server_port);
	}
	return kr;
}

static void
maybe_enter_startup_fallback(const char *trigger, int status)
{
	if (!__atomic_load_n(&g_bridge_passthrough, __ATOMIC_ACQUIRE)) {
		return;
	}
	long ms = elapsed_ms_since_start();
	if (ms >= 15000L) {
		return;
	}
	if (__atomic_exchange_n(&g_fallback_entered, true, __ATOMIC_ACQ_REL)) {
		return;
	}
	say("oneios-fairplay-stub: real fairplayd exited early via %s(%d) after %ld ms -- "
	    "entering fast-fail MIG fallback so AMS does not hang\n",
	    trigger, status, ms);
	fairplay_serve();
}

static void
oneios_atexit_fallback(void)
{
	maybe_enter_startup_fallback("atexit/main-return", 0);
}

__attribute__((destructor))
static void
oneios_fairplay_stub_fini(void)
{
	maybe_enter_startup_fallback("destructor", 0);
}

static void __attribute__((noreturn))
oneios_exit(int status)
{
	maybe_enter_startup_fallback("exit", status);
	exit(status);
}

static void __attribute__((noreturn))
oneios__exit(int status)
{
	maybe_enter_startup_fallback("_exit", status);
	_exit(status);
}

ONEIOS_INTERPOSE(oneios_bootstrap_check_in, bootstrap_check_in)
ONEIOS_INTERPOSE(oneios_exit, exit)
ONEIOS_INTERPOSE(oneios__exit, _exit)

// ---- The kernel relay (owner, 2026-12-10) -------------------------------------------------------------------
// The FairPlay bridge hands every call it does not implement in software to this process and returns what this
// process answers: "next" (selector 1) gives [u32 id][u32 selector][u32 len][bytes], "answer" (selector 2) takes
// [u32 id][u32 status][u32 len][bytes]. Nothing is invented in the kernel; what a request means and what answers
// it is decided here, where sapd's signer (127.0.0.1:8099), CoreADI and the rest of user space are at hand.
#define ONEIOS_FP_RELAY_TYPE 0x4f4e45u   // the type the kernel's relay user client is opened with ("ONE")
#define ONEIOS_FP_RELAY_MAX  552u         // the bridge's largest frame (kScopedMaxInput)
#define ONEIOS_FP_RELAY_HEAD 12u

static io_connect_t g_relay = IO_OBJECT_NULL;
static pthread_t g_relay_thread;

// What the companion does with a relayed call. The frame semantics of Apple's multiplexed RPC are not mapped
// (ABI-fairplayd.md marks them [U]), so this logs the request and answers that it has no handler for the shape
// yet; the kernel then returns kIOReturnNotReady to the caller. The real work goes here: a handler fills `out`
// and `*outLen` and sets `*status` to kIOReturnSuccess.
static void
oneios_fairplay_handle_request(uint32_t selector, const uint8_t *in, size_t len, uint8_t *out, uint32_t *outLen,
                               uint32_t *status)
{
	(void)out;
	*outLen = 0;
	*status = kIOReturnNotReady;
	say("oneios-fairplay-relay: selector %u (%zu bytes, head %02x %02x %02x %02x): no handler for this shape yet\n",
	    selector, len, len > 0 ? in[0] : 0, len > 1 ? in[1] : 0, len > 2 ? in[2] : 0, len > 3 ? in[3] : 0);
}

static void *
oneios_fairplay_relay_loop(void *arg)
{
	(void)arg;
	uint8_t request[ONEIOS_FP_RELAY_HEAD + ONEIOS_FP_RELAY_MAX];
	uint8_t answer[ONEIOS_FP_RELAY_HEAD + ONEIOS_FP_RELAY_MAX];
	for (;;) {
		size_t outSize = sizeof request;
		kern_return_t kr = IOConnectCallStructMethod(g_relay, 1, NULL, 0, request, &outSize);
		if (kr == kIOReturnTimeout) {
			continue;                                  // nothing queued: the kernel's "next" waits a second
		}
		if (kr != KERN_SUCCESS) {
			break;
		}
		if (outSize < ONEIOS_FP_RELAY_HEAD) {
			continue;
		}
		uint32_t id = 0, selector = 0, len = 0;
		memcpy(&id, request, 4);
		memcpy(&selector, request + 4, 4);
		memcpy(&len, request + 8, 4);
		if (len > ONEIOS_FP_RELAY_MAX || ONEIOS_FP_RELAY_HEAD + (size_t)len > outSize) {
			continue;
		}
		uint32_t outLen = 0, status = kIOReturnNotReady;
		oneios_fairplay_handle_request(selector, request + ONEIOS_FP_RELAY_HEAD, len,
		                               answer + ONEIOS_FP_RELAY_HEAD, &outLen, &status);
		if (outLen > ONEIOS_FP_RELAY_MAX) {
			outLen = ONEIOS_FP_RELAY_MAX;
		}
		memcpy(answer, &id, 4);
		memcpy(answer + 4, &status, 4);
		memcpy(answer + 8, &outLen, 4);
		IOConnectCallStructMethod(g_relay, 2, answer, ONEIOS_FP_RELAY_HEAD + outLen, NULL, NULL);
	}
	return NULL;
}

static void
oneios_fairplay_relay_start(void)
{
	CFMutableDictionaryRef match = IOServiceMatching("FairPlayIOKit");
	if (match == NULL) {
		return;
	}
	io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, match);   // consumes `match`
	if (service == IO_OBJECT_NULL) {
		return;
	}
	kern_return_t kr = IOServiceOpen(service, mach_task_self(), ONEIOS_FP_RELAY_TYPE, &g_relay);
	IOObjectRelease(service);
	if (kr != KERN_SUCCESS) {
		g_relay = IO_OBJECT_NULL;
		return;
	}
	kr = IOConnectCallMethod(g_relay, 0, NULL, 0, NULL, 0, NULL, NULL, NULL, NULL);   // register
	if (kr != KERN_SUCCESS || pthread_create(&g_relay_thread, NULL, oneios_fairplay_relay_loop, NULL) != 0) {
		IOServiceClose(g_relay);
		g_relay = IO_OBJECT_NULL;
		return;
	}
	pthread_detach(g_relay_thread);
	say("oneios-fairplay-relay: registered with the kernel bridge; every call it does not implement comes here\n");
}

__attribute__((constructor))
static void
oneios_fairplay_stub_init(void)
{
	const char *name = getprogname();

	if (name == NULL || strncmp(name, "fairplayd", 9) != 0) {
		return;
	}
	(void)clock_gettime(CLOCK_MONOTONIC, &g_start_ts);
	if (getenv("ONEIOS_FP_WATCH_ONLY") != NULL) {
		say("oneios-fairplay-stub: opt-out (ONEIOS_FP_WATCH_ONLY); letting %s run unmodified\n", name);
		return;
	}
	if (getenv("ONEIOS_FP_FORCE_STUB") != NULL) {
		say("oneios-fairplay-stub: ONEIOS_FP_FORCE_STUB set in %s; entering fast-fail MIG serve loop\n", name);
		fairplay_serve();
		return;
	}
	bool has_main = false, has_avp = false;
	if (kernel_has_real_fairplay_driver(&has_main, &has_avp)) {
		__atomic_store_n(&g_bridge_passthrough, true, __ATOMIC_RELEASE);
		int rc = atexit(oneios_atexit_fallback);
		say("oneios-fairplay-stub: kernel bridge present (%s%s%s) -- letting real %s run natively "
		    "(15 s startup exit fallback armed: atexit=%d + destructor + interpose)\n",
		    has_main ? "com_apple_driver_FairPlayIOKit" : "",
		    (has_main && has_avp) ? " + " : "",
		    has_avp ? "AvpFairPlayDriver" : "",
		    name, rc);
		oneios_fairplay_relay_start();
		return;
	}
	say("oneios-fairplay-stub: neither com_apple_driver_FairPlayIOKit nor AvpFairPlayDriver present "
	    "in kernel -- entering fast-fail MIG serve loop in %s\n", name);
	fairplay_serve();
}
