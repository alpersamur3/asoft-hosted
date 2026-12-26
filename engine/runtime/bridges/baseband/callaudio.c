// SPDX-License-Identifier: MIT
// The sound of a phone call placed or answered by iOS: see callaudio.h.
#define _GNU_SOURCE
#include "callaudio.h"
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CA_SOURCES 8

#define LOG(ca, ...) do { if ((ca)->cfg.log) { fprintf((ca)->cfg.log, "callaudio: " __VA_ARGS__); fputc('\n', (ca)->cfg.log); fflush((ca)->cfg.log); } } while (0)

bool br_callaudio_state_active(uint8_t state)
{
  switch (state) {
  case CA_STATE_ORIGINATION: case CA_STATE_CONVERSATION: case CA_STATE_CC_IN_PROGRESS: case CA_STATE_ALERTING:
  case CA_STATE_HOLD: case CA_STATE_SETUP:
    return true;
  default:
    return false;
  }
}

bool br_callaudio_mode_over_ip(uint8_t mode) { return mode == CA_MODE_LTE || mode == CA_MODE_WLAN || mode == CA_MODE_NR5G; }

typedef struct { bool active, over_ip; int subscription; } want;

struct br_callaudio {
  br_callaudio_config cfg;
  pthread_mutex_t mu;
  pthread_cond_t cv, settled;
  pthread_t thr;
  bool started, stop, ended;
  want src[CA_SOURCES];
  uint64_t gen, applied;           // what was set (counted), what the thread has applied
  // The thread's own: what audioserver was told.
  bool on;
  int on_state, on_slot;           // g_call_state and g_call_sim_slot (1, 2) as sent
  ab *b;
  uint32_t handle[2];              // media.audio_flinger, media.audio_policy
  bool have[2];
  ab_parcel parcel;
  br_callaudio_stats stats;
};

static uint64_t now_ms(void)
{
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

// ---- on /dev/binder ----
static void drop_binder(br_callaudio *ca)
{
  if (!ca->b) return;
  ab_close(ca->b);                 // a late reply would be read as the next call's: a fresh connection after a timeout
  ca->b = NULL;
  ca->have[0] = ca->have[1] = false;
}

static int binder_transact(void *ctx, const char *service, uint32_t code, const ab_parcel *p, int32_t *specific)
{
  br_callaudio *ca = ctx;
  unsigned i = strcmp(service, CA_AUDIO_FLINGER) ? 1 : 0;
  for (int attempt = 0; attempt < 2; attempt++) {
    if (!ca->b && !(ca->b = ab_open(NULL, NULL, NULL, NULL))) return errno ? -errno : -EIO;
    if (!ca->have[i]) {
      int rc = ab_find_service(ca->b, service, 2000, &ca->handle[i], specific);
      if (rc) return rc;
      ca->have[i] = true;
    }
    int rc = ab_call(ca->b, ca->handle[i], code, p, specific, NULL, NULL);
    if (rc == -ETIMEDOUT) { drop_binder(ca); return rc; }
    if (rc == -EPIPE || rc == -ENOENT) {            // audioserver restarted: look it up again, once
      ab_release(ca->b, ca->handle[i]);
      ca->have[i] = false;
      continue;
    }
    return rc;
  }
  return -EPIPE;
}

// ---- the calls ----
static int transact(br_callaudio *ca, const char *service, uint32_t code, const char *what)
{
  int32_t specific = 0;
  uint64_t t0 = now_ms();
  int rc = ca->cfg.transact(ca->cfg.transact_ctx, service, code, &ca->parcel, &specific);
  uint64_t took = now_ms() - t0;
  __atomic_add_fetch(&ca->stats.transactions, 1, __ATOMIC_RELAXED);
  if (rc) {
    __atomic_add_fetch(&ca->stats.failures, 1, __ATOMIC_RELAXED);
    LOG(ca, "%s: failed (%d%s, service error %d) after %llu ms", what, rc, rc == -ETIMEDOUT ? ": no answer" : rc == -EREMOTEIO ? ": refused" : "",
        (int)specific, (unsigned long long)took);
  } else LOG(ca, "%s: done in %llu ms", what, (unsigned long long)took);
  return rc;
}

static int set_parameters(br_callaudio *ca, const char *kv)
{
  ab_init(&ca->parcel);
  ab_put_token(&ca->parcel, CA_FLINGER_DESCRIPTOR);
  ab_put_i32(&ca->parcel, 0);                       // AUDIO_IO_HANDLE_NONE: the device's parameters
  ab_put_string(&ca->parcel, kv);
  char what[80];
  snprintf(what, sizeof what, "setParameters \"%s\"", kv);
  return transact(ca, CA_AUDIO_FLINGER, CA_CODE_SET_PARAMETERS, what);
}

static int set_phone_state(br_callaudio *ca, int mode)
{
  ab_init(&ca->parcel);
  ab_put_token(&ca->parcel, CA_POLICY_DESCRIPTOR);
  ab_put_i32(&ca->parcel, mode);
  ab_put_i32(&ca->parcel, ca->cfg.owner_uid);
  return transact(ca, CA_AUDIO_POLICY, CA_CODE_SET_PHONE_STATE, mode == CA_MODE_IN_CALL ? "setPhoneState IN_CALL" : "setPhoneState NORMAL");
}

static void send_slot(br_callaudio *ca, int slot)
{
  char kv[40];
  snprintf(kv, sizeof kv, "g_call_sim_slot=0x%02x", slot);
  set_parameters(ca, kv);
  ca->on_slot = slot;
}

static void send_state(br_callaudio *ca, int state)
{
  char kv[40];
  snprintf(kv, sizeof kv, "g_call_state=%d", state);
  set_parameters(ca, kv);
  ca->on_state = state;
}

// The first active source is the call the sound follows (the interfaces' order: qmux1's before qmux2's).
static void apply(br_callaudio *ca, const want *w, unsigned from)
{
  if (w) {
    int state = w->over_ip ? CA_CALL_OVER_IP : CA_CALL_CS;
    int slot = (w->subscription == 1 ? 1 : 0) + 1;
    if (!ca->on) {
      LOG(ca, "a call needs its sound (source %u, subscription %d, %s): Android's call path on", from, slot - 1, w->over_ip ? "over LTE/NR" : "CS");
      send_slot(ca, slot);
      send_state(ca, state);
      set_phone_state(ca, CA_MODE_IN_CALL);
      ca->on = true;
      __atomic_add_fetch(&ca->stats.calls_on, 1, __ATOMIC_RELAXED);
    } else {
      if (slot != ca->on_slot) { LOG(ca, "the call's subscription is now %d", slot - 1); send_slot(ca, slot); }
      if (state != ca->on_state) { LOG(ca, "the call now goes %s", w->over_ip ? "over LTE/NR" : "CS"); send_state(ca, state); }
    }
  } else if (ca->on) {
    LOG(ca, "no call needs its sound: Android's call path off");
    send_state(ca, CA_CALL_OFF);
    set_phone_state(ca, CA_MODE_NORMAL);
    ca->on = false;
    __atomic_add_fetch(&ca->stats.calls_off, 1, __ATOMIC_RELAXED);
  }
}

static void *worker(void *arg)
{
  br_callaudio *ca = arg;
  pthread_mutex_lock(&ca->mu);
  for (;;) {
    while (!ca->stop && ca->applied == ca->gen) pthread_cond_wait(&ca->cv, &ca->mu);
    bool stopping = ca->stop;
    uint64_t gen = ca->gen;
    want w = { 0 };
    bool any = false;
    unsigned from = 0;
    for (unsigned i = 0; i < CA_SOURCES && !any && !stopping; i++) if (ca->src[i].active) { w = ca->src[i]; any = true; from = i; }
    pthread_mutex_unlock(&ca->mu);
    apply(ca, any ? &w : NULL, from);
    pthread_mutex_lock(&ca->mu);
    ca->applied = gen;
    ca->stats.on = ca->on;
    pthread_cond_broadcast(&ca->settled);
    if (stopping) break;
  }
  pthread_mutex_unlock(&ca->mu);
  return NULL;
}

br_callaudio *br_callaudio_create(const br_callaudio_config *cfg)
{
  br_callaudio *ca = calloc(1, sizeof *ca);
  if (!ca) return NULL;
  if (cfg) ca->cfg = *cfg;
  if (!ca->cfg.transact) { ca->cfg.transact = binder_transact; ca->cfg.transact_ctx = ca; }
  for (unsigned i = 0; i < CA_SOURCES; i++) ca->src[i].subscription = -1;
  pthread_mutex_init(&ca->mu, NULL);
  pthread_cond_init(&ca->cv, NULL);
  pthread_cond_init(&ca->settled, NULL);
  if (pthread_create(&ca->thr, NULL, worker, ca)) { int e = errno; free(ca); errno = e ? e : EAGAIN; return NULL; }
  ca->started = true;
  return ca;
}

void br_callaudio_set(br_callaudio *ca, unsigned source, bool active, bool over_ip, int subscription)
{
  if (!ca || source >= CA_SOURCES) return;
  pthread_mutex_lock(&ca->mu);
  if (ca->ended) { pthread_mutex_unlock(&ca->mu); return; }
  want w = { active, active && over_ip, active ? subscription : -1 };
  if (memcmp(&ca->src[source], &w, sizeof w)) {
    ca->src[source] = w;
    ca->gen++;
    pthread_cond_signal(&ca->cv);
  }
  pthread_mutex_unlock(&ca->mu);
}

bool br_callaudio_settle(br_callaudio *ca, unsigned timeout_ms)
{
  struct timespec until;
  clock_gettime(CLOCK_REALTIME, &until);
  until.tv_sec += timeout_ms / 1000;
  until.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
  if (until.tv_nsec >= 1000000000L) { until.tv_sec++; until.tv_nsec -= 1000000000L; }
  pthread_mutex_lock(&ca->mu);
  int rc = 0;
  while (ca->applied != ca->gen && rc == 0) rc = pthread_cond_timedwait(&ca->settled, &ca->mu, &until);
  bool done = ca->applied == ca->gen;
  pthread_mutex_unlock(&ca->mu);
  return done;
}

bool br_callaudio_end(br_callaudio *ca, unsigned timeout_ms)
{
  if (!ca) return true;
  pthread_mutex_lock(&ca->mu);
  ca->ended = true;
  for (unsigned i = 0; i < CA_SOURCES; i++) ca->src[i] = (want){ false, false, -1 };
  ca->gen++;
  pthread_cond_signal(&ca->cv);
  pthread_mutex_unlock(&ca->mu);
  return br_callaudio_settle(ca, timeout_ms);
}

void br_callaudio_stats_get(br_callaudio *ca, br_callaudio_stats *out)
{
  pthread_mutex_lock(&ca->mu);
  out->on = ca->stats.on;
  pthread_mutex_unlock(&ca->mu);
  out->calls_on = __atomic_load_n(&ca->stats.calls_on, __ATOMIC_RELAXED);
  out->calls_off = __atomic_load_n(&ca->stats.calls_off, __ATOMIC_RELAXED);
  out->transactions = __atomic_load_n(&ca->stats.transactions, __ATOMIC_RELAXED);
  out->failures = __atomic_load_n(&ca->stats.failures, __ATOMIC_RELAXED);
}

void br_callaudio_destroy(br_callaudio *ca)
{
  if (!ca) return;
  pthread_mutex_lock(&ca->mu);
  ca->stop = true;
  ca->gen++;
  pthread_cond_signal(&ca->cv);
  pthread_mutex_unlock(&ca->mu);
  if (ca->started) pthread_join(ca->thr, NULL);
  drop_binder(ca);
  pthread_cond_destroy(&ca->settled);
  pthread_cond_destroy(&ca->cv);
  pthread_mutex_destroy(&ca->mu);
  free(ca);
}
