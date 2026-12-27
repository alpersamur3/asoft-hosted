// SPDX-License-Identifier: MIT
// Bluetooth back end: the phone's Bluetooth HAL as a stable-AIDL service on /dev/binder,
// android.hardware.bluetooth.IBluetoothHci/<instance> (V1).
//
// The Galaxy S25 Ultra (Android 17) registers no HIDL Bluetooth HAL: its controller is behind the AIDL
// service android.hardware.bluetooth@aidl-service-qti (vendor manifest bluetooth_hci.xml, library
// android.hardware.bluetooth-V1-ndk.so), so hci_hidl.c finds nothing there ("no ...@1.x::IBluetoothHci").
// The HAL owns power, the UART and the firmware download; its only client is Android's Bluetooth app,
// which is gone in a session (a zygote child), so the HAL is free.
//
// The interface, as the phone's android.hardware.bluetooth-V1-ndk.so has it (BpBluetoothHci and
// BpBluetoothHciCallbacks: the code each proxy passes to AIBinder_transact; interface hash
// f0eb2eb6d3b970cef8fb1b6e22c4ec39a4da5119):
//   IBluetoothHci          1 close()  2 initialize(IBluetoothHciCallbacks)  3 sendAclData(byte[])
//                          4 sendHciCommand(byte[])  5 sendIsoData(byte[])  6 sendScoData(byte[])
//   IBluetoothHciCallbacks 1 aclDataReceived(byte[])  2 hciEventReceived(byte[])  3 initializationComplete(Status)
//                          4 isoDataReceived(byte[])  5 scoDataReceived(byte[])
// Every callback is a two-way call (flags FLAG_CLEAR_BUF only), answered with the status header alone. Status:
// 0 SUCCESS, 1 ALREADY_INITIALIZED, 2 UNABLE_TO_OPEN_INTERFACE, 3 HARDWARE_INITIALIZATION_ERROR, 4 UNKNOWN.
// Our callback object goes out with the VINTF stability word (aidl.h), or the vendor HAL could not call it.
//
// The binder protocol and the parcels are wifi/aidl.h's (the supplicant client's): no Android library, xnuhost
// stays static. Two threads, as hci_hidl.c: aidl.h's looper answers the HAL's calls into us; the caller thread
// makes ours, in order, from a queue the guest fills. ONEIOS_BINDER names another binder device (the PC test).
// Needs root (KernelSU's domain): servicemanager checks the caller's context for find, the HAL must be allowed to
// call back.
#define _GNU_SOURCE
#include "bridges/bridges.h"
#include "bridges/port.h"
#include "../wifi/aidl.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BT_AIDL_HCI       "android.hardware.bluetooth.IBluetoothHci"
#define BT_AIDL_CALLBACKS "android.hardware.bluetooth.IBluetoothHciCallbacks"
#define BT_AIDL_VERSION   1
#define BT_AIDL_HASH      "f0eb2eb6d3b970cef8fb1b6e22c4ec39a4da5119"
enum { HCI_CLOSE = 1, HCI_INITIALIZE = 2, HCI_SEND_ACL = 3, HCI_SEND_COMMAND = 4, HCI_SEND_ISO = 5, HCI_SEND_SCO = 6 };
enum { CB_ACL = 1, CB_EVENT = 2, CB_INIT_COMPLETE = 3, CB_ISO = 4, CB_SCO = 5 };

// The AIDL service name: <descriptor>/<the port's bluetooth.hal_instance, else "default">. false: the port names no instance.
bool br_hci_aidl_name(char *out, size_t size)
{
  const char *instance = br_port_text_or("bluetooth.hal_instance", BR_SHAPE_SNAKE31, "default");
  if (!*instance) return false;
  return snprintf(out, size, "%s/%s", BT_AIDL_HCI, instance) < (int)size;
}

#ifdef __linux__
#include <pthread.h>
#include <time.h>

static const char *why(int rc) { return rc == -ETIMEDOUT ? "no answer in 5 s" : rc == -EREMOTEIO ? "the HAL answered with an error" : strerror(rc < 0 ? -rc : rc); }

#define INIT_TIMEOUT_MS 15000      // initialize() to initializationComplete: power-up and the firmware download
#define QUEUE_PACKETS 512u
#define CALLBACK_ID 0x4f6e6542744169ull   // our callback object's id ("OneBtAi"), what its calls come with
#define DEATH_COOKIE 0x4f6e6941ull

enum { OP_OPEN = 1, OP_CLOSE, OP_SEND, OP_QUIT };
typedef struct { uint8_t op, type; uint16_t length; uint8_t *data; } work;

typedef struct {
  ab *b;
  br_hci *hci;
  pthread_t caller;
  pthread_mutex_t lock;           // the service handle, the queue, the initialisation state
  pthread_cond_t more;
  work queue[QUEUE_PACKETS];
  unsigned head, count;
  uint32_t service;
  bool have_service;
  bool waiting_init;              // initialize() returned, initializationComplete not yet
  uint64_t dropped, events;
  char name[128];
} aidl_bt;

static unsigned init_timeout_ms(void)
{
  const char *t = getenv("ONEIOS_BT_INIT_TIMEOUT_MS");  // the PC test's short wait
  long v = t ? strtol(t, NULL, 10) : 0;
  return v > 0 && v < 600000 ? (unsigned)v : INIT_TIMEOUT_MS;
}

// A call of the HAL into our callback object (or, with ab's context, any object of this connection: there is one).
static int incoming(void *ctx, uint64_t object, uint32_t code, uint32_t flags, ab_reader *r, ab_parcel *reply)
{
  aidl_bt *b = ctx;
  (void)flags;
  if (object != CALLBACK_ID) return AB_UNKNOWN_TRANSACTION;
  if (ab_standard(code, BT_AIDL_CALLBACKS, BT_AIDL_VERSION, BT_AIDL_HASH, reply)) return 0;
  if (code < CB_ACL || code > CB_SCO) return AB_UNKNOWN_TRANSACTION;
  if (!ab_get_token(r, BT_AIDL_CALLBACKS)) return AB_BAD_TYPE;           // libbinder's answer to a wrong interface token
  if (code == CB_INIT_COMPLETE) {
    int32_t status = ab_get_i32(r);
    if (r->bad) return AB_BAD_TYPE;
    pthread_mutex_lock(&b->lock);
    bool expected = b->waiting_init;
    b->waiting_init = false;
    pthread_mutex_unlock(&b->lock);
    static const char *const names[] = { "success", "already initialized", "unable to open the interface", "hardware initialization error", "unknown" };
    br_log(status ? 0 : 1, "bluetooth: HAL initialisation %s (status %d: %s)%s", status ? "failed" : "complete: the controller is on", status,
           status >= 0 && status <= 4 ? names[status] : "?", expected ? "" : " (not waited for)");
    br_hci_set_state(b->hci, status == 0 ? 1 : 2);
  } else {
    const uint8_t *packet;
    size_t length;
    if (!ab_get_bytes(r, &packet, &length) || r->bad) return AB_BAD_TYPE;
    static const uint8_t h4[] = { [CB_ACL] = 2, [CB_EVENT] = 4, [CB_ISO] = 5, [CB_SCO] = 3 };
    if (__atomic_fetch_add(&b->events, 1, __ATOMIC_RELAXED) == 0)
      br_log(1, "bluetooth: first packet from the controller (H4 type %u, %zu bytes)", h4[code], length);
    br_hci_deliver(b->hci, h4[code], packet, length);                     // before the buffer goes back to the driver
  }
  ab_put_ok(reply);
  return 0;
}

static void died(void *ctx, uint64_t cookie)
{
  aidl_bt *b = ctx;
  if (cookie != DEATH_COOKIE) return;
  pthread_mutex_lock(&b->lock);
  bool had = b->have_service;
  b->have_service = false;
  b->waiting_init = false;
  pthread_mutex_unlock(&b->lock);
  if (!had) return;
  br_log(0, "bluetooth: the HAL process died (init restarts it; the guest's next open finds it again)");
  if (b->hci) br_hci_set_state(b->hci, 2);
}

static void drop_service(aidl_bt *b)
{
  pthread_mutex_lock(&b->lock);
  bool had = b->have_service;
  uint32_t handle = b->service;
  b->have_service = false;
  pthread_mutex_unlock(&b->lock);
  if (had) ab_release(b->b, handle);         // the death notification goes with the last reference
}

static void connect_hal(aidl_bt *b)
{
  ab_parcel p;
  uint32_t handle = 0;
  int32_t specific = 0;
  int rc = ab_find_service(b->b, b->name, 0, &handle, &specific);
  if (rc) {
    br_log(0, "bluetooth: off: no %s from servicemanager: %s%s", b->name, why(rc),
           rc == -ENOENT ? " (not registered, or SELinux denies find to this domain)" : "");
    br_hci_set_state(b->hci, 2);
    return;
  }
  (void)ab_watch(b->b, handle, DEATH_COOKIE);
  pthread_mutex_lock(&b->lock);
  b->service = handle;
  b->have_service = true;
  b->waiting_init = true;
  pthread_mutex_unlock(&b->lock);
  ab_init(&p);
  ab_put_token(&p, BT_AIDL_HCI);
  ab_put_local(&p, CALLBACK_ID);
  rc = ab_call(b->b, handle, HCI_INITIALIZE, &p, &specific, NULL, NULL);
  if (rc) {
    pthread_mutex_lock(&b->lock);
    b->waiting_init = false;
    pthread_mutex_unlock(&b->lock);
    br_log(0, "bluetooth: off: IBluetoothHci::initialize: %s%s", why(rc), rc == -EREMOTEIO ? " (another client holds the HAL? Android's Bluetooth must be off)" : "");
    drop_service(b);
    br_hci_set_state(b->hci, 2);
    return;
  }
  br_log(1, "bluetooth: AIDL HAL %s found, initialising (power and firmware are the HAL's)", b->name);
}

static void disconnect_hal(aidl_bt *b)
{
  ab_parcel p;
  pthread_mutex_lock(&b->lock);
  bool have = b->have_service;
  uint32_t handle = b->service;
  b->waiting_init = false;
  pthread_mutex_unlock(&b->lock);
  if (!have) return;
  ab_init(&p);
  ab_put_token(&p, BT_AIDL_HCI);
  int rc = ab_call(b->b, handle, HCI_CLOSE, &p, NULL, NULL, NULL);
  drop_service(b);
  br_log(rc ? 0 : 1, "bluetooth: HAL closed%s%s (%llu packets from the controller, %llu dropped: queue full)", rc ? ": " : "", rc ? why(rc) : "",
         (unsigned long long)__atomic_load_n(&b->events, __ATOMIC_RELAXED), (unsigned long long)b->dropped);
}

static void send_packet(aidl_bt *b, const work *w)
{
  static const uint8_t code[] = { [1] = HCI_SEND_COMMAND, [2] = HCI_SEND_ACL, [3] = HCI_SEND_SCO, [5] = HCI_SEND_ISO };
  ab_parcel p;
  pthread_mutex_lock(&b->lock);
  bool have = b->have_service;
  uint32_t handle = b->service;
  pthread_mutex_unlock(&b->lock);
  if (!have || w->type > 5 || !code[w->type]) return;
  ab_init(&p);
  ab_put_token(&p, BT_AIDL_HCI);
  ab_put_bytes(&p, w->data, w->length);
  int rc = ab_call(b->b, handle, code[w->type], &p, NULL, NULL, NULL);
  if (rc) br_log(0, "bluetooth: sending an H4 type %u packet to the HAL: %s", w->type, why(rc));
}

// Our calls into the HAL, one at a time and in the guest's order. The guest's threads only queue (they hold the
// bridge device's lock); a HAL that is slow to answer delays Bluetooth, not the guest.
static void *caller(void *arg)
{
  aidl_bt *b = arg;
  struct timespec init_deadline = { 0 };
  for (;;) {
    pthread_mutex_lock(&b->lock);
    while (!b->count) {
      if (b->waiting_init) {
        if (!init_deadline.tv_sec) {
          unsigned ms = init_timeout_ms();
          clock_gettime(CLOCK_MONOTONIC, &init_deadline);
          init_deadline.tv_sec += ms / 1000;
          init_deadline.tv_nsec += (long)(ms % 1000) * 1000000L;
          if (init_deadline.tv_nsec >= 1000000000L) { init_deadline.tv_sec++; init_deadline.tv_nsec -= 1000000000L; }
        }
        if (pthread_cond_timedwait(&b->more, &b->lock, &init_deadline) == ETIMEDOUT && b->waiting_init && !b->count) {
          b->waiting_init = false;
          pthread_mutex_unlock(&b->lock);
          br_log(0, "bluetooth: off: no initializationComplete from the HAL in %u ms (is the HAL allowed to call into this domain? "
                    "look for avc denials with scontext=...hal_bluetooth in dmesg)", init_timeout_ms());
          br_hci_set_state(b->hci, 2);
          pthread_mutex_lock(&b->lock);
        }
      } else {
        init_deadline.tv_sec = 0;
        pthread_cond_wait(&b->more, &b->lock);
      }
    }
    work w = b->queue[b->head];
    b->head = (b->head + 1) % QUEUE_PACKETS;
    b->count--;
    pthread_mutex_unlock(&b->lock);
    if (w.op == OP_OPEN) { init_deadline.tv_sec = 0; connect_hal(b); }
    else if (w.op == OP_CLOSE) disconnect_hal(b);
    else if (w.op == OP_SEND) send_packet(b, &w);
    free(w.data);
    if (w.op == OP_QUIT) { disconnect_hal(b); break; }
  }
  return NULL;
}

static int enqueue(aidl_bt *b, uint8_t op, uint8_t type, const uint8_t *packet, size_t length)
{
  uint8_t *copy = NULL;
  if (length) {
    if (length > 0xffff || !(copy = malloc(length))) return -ENOMEM;
    memcpy(copy, packet, length);
  }
  pthread_mutex_lock(&b->lock);
  if (b->count == QUEUE_PACKETS) {
    b->dropped++;
    pthread_mutex_unlock(&b->lock);
    free(copy);
    return -EAGAIN;
  }
  b->queue[(b->head + b->count) % QUEUE_PACKETS] = (work){ op, type, (uint16_t)length, copy };
  b->count++;
  pthread_cond_signal(&b->more);
  pthread_mutex_unlock(&b->lock);
  return 0;
}

static int aidl_open(void *ctx) { return enqueue(ctx, OP_OPEN, 0, NULL, 0); }
static void aidl_close(void *ctx) { (void)enqueue(ctx, OP_CLOSE, 0, NULL, 0); }
static int aidl_send(void *ctx, uint8_t type, const uint8_t *packet, size_t length) { return enqueue(ctx, OP_SEND, type, packet, length); }

static const br_hci_backend aidl_backend = { .open = aidl_open, .send = aidl_send, .close = aidl_close };

br_hci *br_hci_open_aidl(br_hci_rx_fn rx, br_hci_state_fn state, void *ctx)
{
  aidl_bt *b = calloc(1, sizeof *b);
  if (!b) return NULL;
  if (!br_hci_aidl_name(b->name, sizeof b->name)) { br_log(0, "bluetooth: off: the port names no HAL instance"); free(b); return NULL; }
  pthread_mutex_init(&b->lock, NULL);
  pthread_condattr_t attr;
  pthread_condattr_init(&attr);
  pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
  pthread_cond_init(&b->more, &attr);
  b->hci = br_hci_create(&aidl_backend, b, rx, state, ctx);
  if (!b->hci) { free(b); return NULL; }
  if (!(b->b = ab_open(NULL, incoming, died, b))) {
    br_log(0, "bluetooth: off: binder: %s", strerror(errno));
    br_hci_destroy(b->hci);
    free(b);
    return NULL;
  }
  if (pthread_create(&b->caller, NULL, caller, b)) {
    br_log(0, "bluetooth: off: no caller thread");
    return NULL;                  // the looper runs: b stays (the bridge lives as long as xnuhost)
  }
  return b->hci;
}

int br_hci_aidl_probe(void)
{
  char name[128];
  if (!br_hci_aidl_name(name, sizeof name)) return -ENOENT;
  ab *b = ab_open(NULL, NULL, NULL, NULL);
  if (!b) return -ENODEV;
  uint32_t handle = 0;
  int32_t specific = 0;
  int rc = ab_find_service(b, name, 0, &handle, &specific);
  if (!rc) ab_release(b, handle);
  else if (rc == -ENOENT) br_log(1, "bluetooth: no AIDL HAL %s registered", name);
  else br_log(0, "bluetooth: asking servicemanager for %s: %s", name, why(rc));
  ab_close(b);
  return rc ? rc : 1;
}
#else
br_hci *br_hci_open_aidl(br_hci_rx_fn rx, br_hci_state_fn state, void *ctx) { (void)rx; (void)state; (void)ctx; return NULL; }
int br_hci_aidl_probe(void) { return -ENODEV; }
#endif
