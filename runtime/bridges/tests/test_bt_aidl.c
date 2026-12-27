// SPDX-License-Identifier: MIT
// The AIDL Bluetooth HAL client (bt/hci_aidl.c) against a real binder driver: a private binderfs on the build host
// (`make test-binder`). A child process plays servicemanager (the context manager) and
// android.hardware.bluetooth.IBluetoothHci/default as the S25 Ultra's QTI HAL is seen to behave: it checks our
// callback's descriptor first (libbinder_ndk's AIBinder_associateClass asks for it, INTERFACE_TRANSACTION), calls
// back from its own thread with two-way calls, and for a command before it answers the command.
//
// Scenarios: a HAL that works (probe, open, the descriptor check, initializationComplete, HCI Reset and Read BD_ADDR
// answered with Command Complete, ACL echoed, close); no HAL registered; a HAL that never completes initialisation
// (the timeout); a HAL whose initialisation fails (another client holds it: ALREADY_INITIALIZED).
// Not tested here: the real libbinder_ndk, SELinux, the QTI HAL itself. That is `bridgectl bt` on the phone.
#define _GNU_SOURCE
#include "bridges/bridges.h"
#include "../wifi/aidl.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/android/binder.h>
#include <linux/android/binderfs.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures, checks;
#define CHECK(cond) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); fflush(stdout); } } while (0)
static void log_line(int level, const char *line) { printf("  [%s] %s\n", level == 0 ? "E" : level == 1 ? "I" : "D", line); fflush(stdout); }

#define HCI "android.hardware.bluetooth.IBluetoothHci"
#define CALLBACKS "android.hardware.bluetooth.IBluetoothHciCallbacks"
#define OBJ_HAL 0x48414cull
enum { MODE_OK, MODE_ABSENT, MODE_SILENT, MODE_BUSY };

// ================================ the fake servicemanager + HAL (child) ================================
static ab *fake;
static int fake_mode, fake_log = -1;
static uint32_t callback;
static bool have_callback;

static void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void note(const char *fmt, ...)
{
  char line[256];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(line, sizeof line - 1, fmt, ap);
  va_end(ap);
  if (n < 0) return;
  if (n > (int)sizeof line - 2) n = (int)sizeof line - 2;
  line[n++] = '\n';
  (void)!write(fake_log, line, (size_t)n);
}

static char descriptor[96];
static int read_descriptor(void *ctx, ab_reader *r) { (void)ctx; return ab_get_string(r, descriptor, sizeof descriptor) ? 0 : -EPROTO; }

// One callback with a byte[] (code 1, 2, 4, 5) or initializationComplete's status (3).
static int call_back(uint32_t code, const uint8_t *bytes, size_t length, int32_t status)
{
  ab_parcel p;
  ab_init(&p);
  ab_put_token(&p, CALLBACKS);
  if (code == 3) ab_put_i32(&p, status);
  else ab_put_bytes(&p, bytes, length);
  return ab_call(fake, callback, code, &p, NULL, NULL, NULL);
}

// What the HAL's own thread does after initialize(): the descriptor check, then initializationComplete.
static void *init_thread(void *arg)
{
  (void)arg;
  ab_parcel p;
  ab_init(&p);
  int rc = ab_call(fake, callback, AB_INTERFACE, &p, NULL, read_descriptor, NULL);
  note("descriptor %d %s", rc, descriptor);
  if (fake_mode == MODE_SILENT) return NULL;
  rc = call_back(3, NULL, 0, fake_mode == MODE_BUSY ? 1 : 0);
  note("initializationComplete %d", rc);
  return NULL;
}

struct event { uint8_t bytes[16]; size_t length; uint32_t code; };
static void *event_thread(void *arg)
{
  struct event *e = arg;
  int rc = call_back(e->code, e->bytes, e->length, 0);
  if (rc) note("callback %u failed %d", e->code, rc);
  return NULL;
}
// A callback from another thread, finished before the caller's call is answered (a HAL that holds a lock across it).
static void call_back_from_thread(uint32_t code, const uint8_t *bytes, size_t length)
{
  struct event e = { .length = length, .code = code };
  memcpy(e.bytes, bytes, length < sizeof e.bytes ? length : sizeof e.bytes);
  pthread_t t;
  if (pthread_create(&t, NULL, event_thread, &e) == 0) pthread_join(t, NULL);
}

static int fake_incoming(void *ctx, uint64_t object, uint32_t code, uint32_t flags, ab_reader *r, ab_parcel *reply)
{
  (void)ctx; (void)flags;
  if (object == 0) {                                   // servicemanager
    char name[128];
    if (code != 1 || !ab_get_token(r, "android.os.IServiceManager") || !ab_get_string(r, name, sizeof name)) return AB_UNKNOWN_TRANSACTION;
    note("getService %s", name);
    ab_put_ok(reply);
    if (fake_mode != MODE_ABSENT && !strcmp(name, HCI "/default")) ab_put_local(reply, OBJ_HAL);
    else ab_put_null_binder(reply);
    return 0;
  }
  if (object != OBJ_HAL) return AB_UNKNOWN_TRANSACTION;
  if (ab_standard(code, HCI, 1, "f0eb2eb6d3b970cef8fb1b6e22c4ec39a4da5119", reply)) return 0;
  if (!ab_get_token(r, HCI)) { note("bad token for code %u", code); return AB_BAD_TYPE; }
  const uint8_t *bytes = NULL;
  size_t length = 0;
  switch (code) {
  case 1:                                              // close
    note("close");
    if (have_callback) ab_release(fake, callback);
    have_callback = false;
    break;
  case 2: {                                            // initialize
    uint64_t local = 0;
    if (!ab_get_binder(r, &callback, &local) || r->bad) { note("initialize without a callback"); return AB_BAD_TYPE; }
    ab_acquire(fake, callback);
    have_callback = true;
    note("initialize");
    pthread_t t;
    if (pthread_create(&t, NULL, init_thread, NULL) == 0) pthread_detach(t);
    break;
  }
  case 3: case 4: case 5: case 6:                      // sendAclData, sendHciCommand, sendIsoData, sendScoData
    if (!ab_get_bytes(r, &bytes, &length) || r->bad) return AB_BAD_TYPE;
    note("send %u, %zu bytes", code, length);
    if (code == 4 && length >= 3) {
      uint8_t cc[12] = { 0x0e, 4, 1, bytes[0], bytes[1], 0x00 };
      size_t n = 6;
      if (bytes[0] == 0x09 && bytes[1] == 0x10) { static const uint8_t a[6] = { 0x66, 0x55, 0x44, 0x33, 0x22, 0x11 }; memcpy(cc + 6, a, 6); cc[1] = 10; n = 12; }
      call_back_from_thread(2, cc, n);                 // hciEventReceived before sendHciCommand is answered
    } else if (code == 3) {
      call_back_from_thread(1, bytes, length < 16 ? length : 16);   // aclDataReceived: the same packet back
    }
    break;
  default: return AB_UNKNOWN_TRANSACTION;
  }
  ab_put_ok(reply);
  return 0;
}

static pid_t start_fake(int mode, int *log_fd)
{
  int fds[2];
  if (pipe(fds)) return -1;
  pid_t pid = fork();
  if (pid == 0) {
    close(fds[0]);
    fake_log = fds[1];
    fake_mode = mode;
    fake = ab_open(NULL, fake_incoming, NULL, NULL);
    if (!fake || ab_context_manager(fake)) { printf("fake: no binder or not the context manager: %s\n", strerror(errno)); _exit(91); }
    note("ready");
    for (;;) pause();
  }
  close(fds[1]);
  *log_fd = fds[0];
  // the fake is the context manager once it says so
  char c;
  char first[8] = { 0 };
  for (size_t n = 0; n < 6 && read(fds[0], &c, 1) == 1; n++) first[n] = c;
  if (strncmp(first, "ready", 5)) printf("fake did not start: %s\n", first);
  return pid;
}

static char *stop_fake(pid_t pid, int log_fd)
{
  static char text[8192];
  size_t n = 0;
  usleep(100000);
  kill(pid, SIGKILL);
  waitpid(pid, NULL, 0);
  for (ssize_t got; n < sizeof text - 1 && (got = read(log_fd, text + n, sizeof text - 1 - n)) > 0;) n += (size_t)got;
  text[n] = 0;
  close(log_fd);
  return text;
}

// ================================ the client (parent) ================================
static volatile int state = -1;
static volatile unsigned packets;
static uint8_t last[32];
static volatile size_t last_length;
static volatile uint8_t last_type;
static void on_rx(void *ctx, uint8_t type, const uint8_t *p, size_t length)
{
  (void)ctx;
  memcpy(last, p, length < sizeof last ? length : sizeof last);
  last_length = length;
  last_type = type;
  __atomic_add_fetch(&packets, 1, __ATOMIC_RELEASE);
}
static void on_state(void *ctx, int s) { (void)ctx; state = s; }
static bool wait_for(volatile int *v, int value, unsigned ms) { for (unsigned i = 0; i < ms / 10 && *v != value; i++) usleep(10000); return *v == value; }
static bool wait_packets(unsigned n) { for (unsigned i = 0; i < 300 && __atomic_load_n(&packets, __ATOMIC_ACQUIRE) < n; i++) usleep(10000); return packets >= n; }

static void binderfs_add(const char *path)
{
  const char *slash = strrchr(path, '/');
  if (!slash || access(path, F_OK) == 0) return;
  char control[512];
  snprintf(control, sizeof control, "%.*s/binder-control", (int)(slash - path), path);
  int fd = open(control, O_RDWR | O_CLOEXEC);
  if (fd < 0) return;
  struct binderfs_device d = { 0 };
  snprintf(d.name, sizeof d.name, "%s", slash + 1);
  if (ioctl(fd, BINDER_CTL_ADD, &d)) printf("test_bt_aidl: %s: BINDER_CTL_ADD %s: %s\n", control, d.name, strerror(errno));
  close(fd);
}

int main(void)
{
  setvbuf(stdout, NULL, _IOLBF, 0);
  br_log_sink = log_line;
  const char *device = getenv("ONEIOS_BINDER");
  if (device) binderfs_add(device);
  if (!device || access(device, R_OK | W_OK)) { printf("test_bt_aidl: set ONEIOS_BINDER to a binderfs binder device (make test-binder does)\n"); return 77; }
  int log_fd;
  char *said;

  // 1. A HAL that works.
  pid_t pid = start_fake(MODE_OK, &log_fd);
  CHECK(br_hci_aidl_probe() == 1);
  br_hci *h = br_hci_open_aidl(on_rx, on_state, NULL);
  CHECK(h != NULL);
  if (!h) { stop_fake(pid, log_fd); printf("bt aidl: %d checks, %d failed\n", checks, failures + 1); return 1; }
  CHECK(br_hci_open(h) == 0);
  CHECK(wait_for(&state, 1, 3000));
  static const uint8_t reset[] = { 0x03, 0x0c, 0x00 }, read_address[] = { 0x09, 0x10, 0x00 }, acl[] = { 0x01, 0x20, 0x03, 0x00, 0xaa, 0xbb, 0xcc };
  CHECK(br_hci_send(h, 1, reset, sizeof reset) == 0);
  CHECK(wait_packets(1) && last_type == 4 && last_length == 6 && last[0] == 0x0e && last[3] == 0x03 && last[4] == 0x0c && last[5] == 0);
  CHECK(br_hci_send(h, 1, read_address, sizeof read_address) == 0);
  CHECK(wait_packets(2) && last_type == 4 && last_length == 12 && last[3] == 0x09 && last[4] == 0x10 && last[6] == 0x66 && last[11] == 0x11);
  CHECK(br_hci_send(h, 2, acl, sizeof acl) == 0);
  CHECK(wait_packets(3) && last_type == 2 && last_length == sizeof acl && !memcmp(last, acl, sizeof acl));
  CHECK(br_hci_send(h, 4, reset, sizeof reset) == -EINVAL);     // an event is the controller's, never sent
  br_hci_close(h);
  usleep(300000);
  said = stop_fake(pid, log_fd);
  printf("  fake said:\n%s", said);
  CHECK(strstr(said, "getService android.hardware.bluetooth.IBluetoothHci/default"));
  CHECK(strstr(said, "initialize\n"));
  CHECK(strstr(said, "descriptor 0 " CALLBACKS "\n"));          // the NDK's descriptor check of our callback
  CHECK(strstr(said, "initializationComplete 0\n"));
  CHECK(strstr(said, "send 4, 3 bytes") && strstr(said, "send 3, 7 bytes"));
  CHECK(strstr(said, "close\n"));
  CHECK(!strstr(said, "failed") && !strstr(said, "bad token"));

  // 2. No HAL registered.
  pid = start_fake(MODE_ABSENT, &log_fd);
  CHECK(br_hci_aidl_probe() == -ENOENT);
  state = -1;
  h = br_hci_open_aidl(on_rx, on_state, NULL);
  CHECK(h && br_hci_open(h) == 0 && wait_for(&state, 2, 3000));
  stop_fake(pid, log_fd);

  // 3. A HAL that never completes initialisation.
  setenv("ONEIOS_BT_INIT_TIMEOUT_MS", "400", 1);
  pid = start_fake(MODE_SILENT, &log_fd);
  state = -1;
  h = br_hci_open_aidl(on_rx, on_state, NULL);
  CHECK(h && br_hci_open(h) == 0 && wait_for(&state, 2, 3000));
  said = stop_fake(pid, log_fd);
  CHECK(strstr(said, "descriptor 0 " CALLBACKS "\n") && !strstr(said, "initializationComplete"));

  // 4. A HAL another client holds: initializationComplete(ALREADY_INITIALIZED).
  pid = start_fake(MODE_BUSY, &log_fd);
  state = -1;
  h = br_hci_open_aidl(on_rx, on_state, NULL);
  CHECK(h && br_hci_open(h) == 0 && wait_for(&state, 2, 3000));
  stop_fake(pid, log_fd);

  printf("bt aidl: %d checks, %d failed\n", checks, failures);
  return failures ? 1 : 0;
}
