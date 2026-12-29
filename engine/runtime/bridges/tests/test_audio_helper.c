// SPDX-License-Identifier: MIT
// Host test of the AAudio helper (audio/aaudio_helper.c, compiled in here with its main renamed) against a fake
// AAudio: a DAC that takes bursts of 1600 frames from a buffer of 2 bursts at its own rate (the phone's
// deep-buffer track: burst 1600, buffer 3200), and a microphone that gives 48 kHz in real time. A producer plays
// the guest: 240-frame periods every 5 ms on a clock that runs faster or slower than the DAC's.
// Checks: no underrun of the helper or of the DAC after the start, no overflow, the drift steered the right way,
// the latency bounded, the microphone's periods reach the socket, the stop is clean.
#define main helper_main
#include "../audio/aaudio_helper.c"
#undef main
#include <math.h>
#include <sys/syscall.h>
#include <sys/wait.h>

static int failures, checks;
#define CHECK(c) do { checks++; if (!(c)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

// ---- the fake AAudio ----------------------------------------------------------------------------
struct AAudioStreamBuilderStruct { int direction, rate, channels; };
struct AAudioStreamStruct {
  int direction, rate, channels, burst, buffer;
  bool started;
  struct timespec t0;
  int64_t written, skipped, read;
  uint64_t dac_underflows, nonzero;
  int peak;                                               // the largest |sample| written (the test resets it)
};
static double dac_ppm;                                  // the DAC's rate against the producer's clock
static double dac_stall_s;                              // a new track takes nothing for this long after its first write

static double elapsed(const struct timespec *t0) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (t.tv_sec - t0->tv_sec) + (t.tv_nsec - t0->tv_nsec) / 1e9; }
// Frames the DAC has taken: whole bursts on its clock; when it finds less than a burst, it plays silence (an
// underflow) and the missing frames are skipped.
static int64_t pulled(AAudioStream *s)
{
  if (!s->started) return 0;
  double t = elapsed(&s->t0) - (s->direction == AAUDIO_DIRECTION_OUTPUT ? dac_stall_s : 0);
  if (t < 0) return 0;
  int64_t at = (int64_t)(t * s->rate * (1 + dac_ppm / 1e6) / s->burst) * s->burst - s->skipped;
  if (at > s->written) { s->dac_underflows++; s->skipped += at - s->written; at = s->written; }
  return at;
}

aaudio_result_t AAudio_createStreamBuilder(AAudioStreamBuilder **b) { *b = calloc(1, sizeof **b); return AAUDIO_OK; }
const char *AAudio_convertResultToText(aaudio_result_t r) { return r ? "error" : "ok"; }
void AAudioStreamBuilder_setDirection(AAudioStreamBuilder *b, aaudio_direction_t v) { b->direction = v; }
void AAudioStreamBuilder_setSampleRate(AAudioStreamBuilder *b, int32_t v) { b->rate = v; }
void AAudioStreamBuilder_setChannelCount(AAudioStreamBuilder *b, int32_t v) { b->channels = v; }
void AAudioStreamBuilder_setFormat(AAudioStreamBuilder *b, aaudio_format_t v) { (void)b; (void)v; }
void AAudioStreamBuilder_setPerformanceMode(AAudioStreamBuilder *b, aaudio_performance_mode_t v) { (void)b; (void)v; }
void AAudioStreamBuilder_setSharingMode(AAudioStreamBuilder *b, aaudio_sharing_mode_t v) { (void)b; (void)v; }
void AAudioStreamBuilder_setUsage(AAudioStreamBuilder *b, aaudio_usage_t v) { (void)b; (void)v; }
void AAudioStreamBuilder_setContentType(AAudioStreamBuilder *b, aaudio_content_type_t v) { (void)b; (void)v; }
void AAudioStreamBuilder_setInputPreset(AAudioStreamBuilder *b, aaudio_input_preset_t v) { (void)b; (void)v; }
aaudio_result_t AAudioStreamBuilder_delete(AAudioStreamBuilder *b) { free(b); return AAUDIO_OK; }
static AAudioStream *last_out, *last_in;
aaudio_result_t AAudioStreamBuilder_openStream(AAudioStreamBuilder *b, AAudioStream **out)
{
  AAudioStream *s = calloc(1, sizeof *s);
  s->direction = b->direction; s->rate = b->rate; s->channels = b->channels;
  s->burst = s->direction == AAUDIO_DIRECTION_OUTPUT ? 1600 : 960;
  s->buffer = 3 * s->burst;
  *out = s;
  if (s->direction == AAUDIO_DIRECTION_OUTPUT) last_out = s; else last_in = s;
  return AAUDIO_OK;
}
aaudio_result_t AAudioStream_requestStart(AAudioStream *s) { clock_gettime(CLOCK_MONOTONIC, &s->t0); s->started = s->direction == AAUDIO_DIRECTION_INPUT; return AAUDIO_OK; }
aaudio_result_t AAudioStream_requestStop(AAudioStream *s) { (void)s; return AAUDIO_OK; }
aaudio_result_t AAudioStream_close(AAudioStream *s) { (void)s; return AAUDIO_OK; }    // kept for the checks
aaudio_result_t AAudioStream_write(AAudioStream *s, const void *buffer, int32_t frames, int64_t timeout_ns)
{
  // The DAC starts with the first write, as a track starts when its buffer gets data.
  if (!s->started) { clock_gettime(CLOCK_MONOTONIC, &s->t0); s->started = true; }
  struct timespec t0;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  while (s->written + frames - pulled(s) > s->buffer) {
    if (elapsed(&t0) * 1e9 > timeout_ns) return 0;
    struct timespec nap = { 0, 500000 };
    nanosleep(&nap, NULL);
  }
  const int16_t *pcm = buffer;
  for (int i = 0; i < frames * s->channels; i++) { if (pcm[i]) s->nonzero++; if (abs(pcm[i]) > s->peak) s->peak = abs(pcm[i]); }
  s->written += frames;
  return frames;
}
aaudio_result_t AAudioStream_read(AAudioStream *s, void *buffer, int32_t frames, int64_t timeout_ns)
{
  (void)timeout_ns;
  while ((int64_t)(elapsed(&s->t0) * s->rate) < s->read + frames) { struct timespec nap = { 0, 500000 }; nanosleep(&nap, NULL); }
  int16_t *pcm = buffer;
  for (int i = 0; i < frames * s->channels; i++) pcm[i] = (int16_t)(100 + (s->read + i / s->channels) % 1000);
  s->read += frames;
  return frames;
}
aaudio_result_t AAudioStream_setBufferSizeInFrames(AAudioStream *s, int32_t frames) { if (frames > 0 && frames <= 3 * s->burst) s->buffer = frames; return s->buffer; }
aaudio_result_t AAudioStream_getTimestamp(AAudioStream *s, clockid_t clock, int64_t *position, int64_t *time_ns)
{
  struct timespec t;
  clock_gettime(clock, &t);
  *position = pulled(s);
  *time_ns = (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
  return s->started ? AAUDIO_OK : AAUDIO_ERROR_INVALID_STATE;
}
int32_t AAudioStream_getFramesPerBurst(AAudioStream *s) { return s->burst; }
int32_t AAudioStream_getBufferSizeInFrames(AAudioStream *s) { return s->buffer; }
int32_t AAudioStream_getBufferCapacityInFrames(AAudioStream *s) { return 3 * s->burst; }
int32_t AAudioStream_getSampleRate(AAudioStream *s) { return s->rate; }
int32_t AAudioStream_getChannelCount(AAudioStream *s) { return s->channels; }
int32_t AAudioStream_getDeviceId(AAudioStream *s) { (void)s; return 3; }
int32_t AAudioStream_getSessionId(AAudioStream *s) { (void)s; return -1; }
int32_t AAudioStream_getXRunCount(AAudioStream *s) { return (int32_t)s->dac_underflows; }
aaudio_sharing_mode_t AAudioStream_getSharingMode(AAudioStream *s) { (void)s; return AAUDIO_SHARING_MODE_SHARED; }
aaudio_performance_mode_t AAudioStream_getPerformanceMode(AAudioStream *s) { (void)s; return AAUDIO_PERFORMANCE_MODE_NONE; }
int64_t AAudioStream_getFramesWritten(AAudioStream *s) { return s->written; }
int64_t AAudioStream_getFramesRead(AAudioStream *s) { return pulled(s); }

// ---- the test -----------------------------------------------------------------------------------
static int guest_fd;
static void *run_helper(void *arg)
{
  char fd[16];
  snprintf(fd, sizeof fd, "%d", *(int *)arg);
  char *argv[] = { (char *)"oneios-audio", fd, NULL };
  return (void *)(intptr_t)helper_main(2, argv);
}

static void send_header(uint8_t kind, bool output, uint8_t channels, uint32_t value)
{
  struct au_header h = { .kind = kind, .output = output, .channels = channels, .value = value };
  CHECK(send(guest_fd, &h, sizeof h, MSG_NOSIGNAL) == sizeof h);
}

// The guest: SECONDS of 240-frame periods of a quiet sine, its clock `ppm` faster than the DAC's.
static void play(double seconds, double ppm)
{
  struct { struct au_header h; int16_t pcm[480]; } p;
  double period_ns = 5e6 / (1 + ppm / 1e6), phase = 0;
  struct timespec start, at;
  clock_gettime(CLOCK_MONOTONIC, &start);
  for (unsigned n = 0; n < seconds * 200; n++) {
    p.h = (struct au_header){ .kind = AU_PCM, .output = 1, .channels = 2, .value = 240 };
    for (unsigned i = 0; i < 240; i++) { p.pcm[2 * i] = p.pcm[2 * i + 1] = (int16_t)(1000 * sin(phase)); phase += 2 * M_PI * 440 / 48000; }
    CHECK(send(guest_fd, &p, sizeof p, MSG_NOSIGNAL) == sizeof p);
    int64_t next = (int64_t)((n + 1) * period_ns);
    at.tv_sec = start.tv_sec + (time_t)((start.tv_nsec + next) / 1000000000);
    at.tv_nsec = (start.tv_nsec + next) % 1000000000;
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &at, NULL);
  }
}

static void speaker_case(double ppm)
{
  fprintf(stderr, "-- the guest's clock %+.0f ppm against the DAC's\n", ppm);
  send_header(AU_START, true, 2, 48000);
  play(6, ppm);
  pthread_mutex_lock(&ring_lock);
  struct out_stats s = ostat;
  unsigned fill = ring_count;
  pthread_mutex_unlock(&ring_lock);
  AAudioStream *dac = last_out;
  int64_t queued = dac->written - pulled(dac);
  send_header(AU_STOP, true, 0, 0);
  CHECK(s.underruns == 0);
  CHECK(s.overflows == 0);
  CHECK(dac->dac_underflows == 0);
  CHECK(s.in == 6 * 48000);
  CHECK(s.peak >= 990 && s.peak <= 1000);               // the report's peak: the producer's sine of amplitude 1000 (-30.3 dBFS)
  CHECK(dac->nonzero > 2 * 5 * 48000);                  // the tone reached the DAC
  if (ppm > 0) CHECK(s.slips_down > 0 && s.slips_up == 0);
  if (ppm < 0) CHECK(s.slips_up > 0 && s.slips_down == 0);
  if (ppm == 0) CHECK(s.slips_up + s.slips_down < 50);
  CHECK(FRAMES_MS((unsigned)queued + fill) < 120);       // ring + AAudio's buffer of 67 ms + a burst
}

static pthread_t helper;
static void helper_up(const char *linger)
{
  static int pair[2];
  setenv("ONEIOS_AUDIO_LINGER_S", linger, 1);
  setenv("ASOFT_AUDIO_MIC_AHEAD_S", "0", 1);            // the microphone opens at its first START (the case below counts from it)
  CHECK(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair) == 0);
  guest_fd = pair[0];
  CHECK(pthread_create(&helper, NULL, run_helper, &pair[1]) == 0);
}
static void helper_down(void)
{
  close(guest_fd);                                       // xnuhost goes: the helper stops its streams and returns
  void *rc;
  pthread_join(helper, &rc);
  CHECK(rc == 0);
  CHECK(!out_dir.stream && !in_dir.stream);
}

// The report's peak level in integers (no libm in the Android build): tenths of a dB below full scale, and its text.
static void peak_cases(void)
{
  CHECK(peak_db_tenths(32768) == 0);
  CHECK(peak_db_tenths(16384) == -60);                    // -6.02 dB
  CHECK(peak_db_tenths(3277) == -200);                    // -20.0 dB
  CHECK(peak_db_tenths(1000) == -303);                    // -30.31 dB
  CHECK(peak_db_tenths(1) == -903);                       // -90.31 dB
  for (unsigned p = 1; p <= 32768; p += 7) {              // against libm, within a tenth
    int want = (int)lround(200.0 * log10((double)p / 32768.0));
    CHECK(abs(peak_db_tenths(p) - want) <= 1);
  }
  char text[24];
  peak_text(text, sizeof text, 0);
  CHECK(strcmp(text, "silent") == 0);
  peak_text(text, sizeof text, 1000);
  CHECK(strcmp(text, "-30.3 dBFS") == 0);
  peak_text(text, sizeof text, 32768);
  CHECK(strcmp(text, "0.0 dBFS") == 0);
}

// One UI's media volume under the speaker stream: a fake audio policy (one stream, one device) behind the helper's
// AudioSystem calls.
static struct { int low, high, index, gets, sets, inits, refuse; bool muted; } policy;
static int policy_get(int stream, int *index, unsigned device) { policy.gets++; if (stream != 3 || device != 0x2) return -22; *index = policy.index; return 0; }
static int policy_set(int stream, int index, bool muted, unsigned device)
{
  policy.sets++;
  if (policy.refuse) return policy.refuse;
  if (stream != 3 || device != 0x2 || index < policy.low || index > policy.high) return -22;
  policy.index = index; policy.muted = muted;
  return 0;
}
static int policy_set_old(int stream, int index, unsigned device) { return policy_set(stream, index, false, device); }
static int policy_init(int stream, int low, int high) { policy.inits++; if (stream != 3) return -22; policy.low = low; policy.high = high; return 0; }
static int policy_top(const struct media_attributes *a, int *index) { if (a->usage != 1 || a->content_type != 2 || a->tags[0]) return -22; *index = policy.high; return 0; }
static void policy_is(int low, int high, int index) { memset(&policy, 0, sizeof policy); policy.low = low; policy.high = high; policy.index = index; policy.muted = true; }
static void media_cases(void)
{
  CHECK(sizeof(struct media_attributes) == 272);          // audio_attributes_t: four 32-bit fields and 256 bytes of tags
  media.get = policy_get; media.set = policy_set; media.set_old = NULL; media.init = policy_init; media.top = policy_top;
  media_want = MEDIA_TOP; media_steps = 15;
  policy_is(0, 15, 4);                                    // the index held at its top: 4 of 15 goes there, unmuted, once
  media_hold(true, 0);
  CHECK(policy.index == 15 && policy.sets == 1 && !policy.muted && policy.inits == 0);
  media_hold(false, 0);
  CHECK(policy.index == 15 && policy.sets == 1);          // already there: no second set
  policy_is(0, 25, 4);                                    // a phone with 25 steps: its own top
  media_hold(false, 0);
  CHECK(policy.index == 25);
  policy_is(0, 15, 4);                                    // an index asked for; one above the top is the top
  media_want = 9; media_hold(false, 0);
  CHECK(policy.index == 9);
  media_want = 99; media_hold(false, 0);
  CHECK(policy.index == 15);
  media_want = MEDIA_TOP;
  policy_is(-1, -1, 0);                                   // an audioserver that restarted in the session: no range
  media_hold(false, 0);
  CHECK(policy.inits == 1 && policy.low == 0 && policy.high == 15 && policy.index == 15);
  policy_is(0, 15, 4);                                    // a refusal: logged, nothing else
  policy.refuse = -1;
  media_hold(false, 0);
  CHECK(policy.index == 4 && policy.sets == 1);
  policy_is(0, 15, 4);                                    // Android 15 and before: no `muted`
  media.set = NULL; media.set_old = policy_set_old;
  media_hold(false, 0);
  CHECK(policy.index == 15);
  policy_is(0, 15, 4);                                    // no AudioSystem::getMaxVolumeIndexForAttributes: 15 steps taken
  media.top = NULL;
  media_hold(false, 0);
  CHECK(policy.index == 15 && policy.inits == 0);
  // The thread: one look at a time, the open waits for it; "keep" and a missing AudioSystem ask nothing.
  media.set = policy_set; media.top = policy_top;
  policy_is(0, 15, 4);
  media_hold_start(true, 300);
  CHECK(!atomic_load(&media_busy) && policy.index == 15);
  policy_is(0, 15, 4);
  media_want = MEDIA_KEEP;
  media_hold_start(true, 300);
  CHECK(policy.gets == 0 && policy.sets == 0 && policy.index == 4);
  media_want = MEDIA_TOP;
  media.get = NULL;
  media_hold_start(true, 300);
  CHECK(policy.gets == 0 && policy.sets == 0);
  media.get = policy_get;
}

// iOS's volume (the guest's raw of steps): onto the media index, or onto the samples.
#define VOLUME(raw, steps) ((unsigned)(steps) << 16 | (unsigned)(raw))
static void wait_idle(void) { for (unsigned i = 0; i < 400 && atomic_load(&media_busy); i++) { struct timespec nap = { 0, 5000000 }; nanosleep(&nap, NULL); } }
static void volume_cases(void)
{
  // The gain: the guest engine's arithmetic (staged/audio.rs), within a count of libm's.
  CHECK(gain_q15(58, 58) == 32768 && gain_q15(0, 58) == 0 && gain_q15(59, 58) == 32768 && gain_q15(5, 0) == 32768);
  for (unsigned raw = 1; raw < 58; raw++) CHECK(abs((int)gain_q15(raw, 58) - (int)lround(32768.0 * pow(10.0, ((double)raw - 58.0) / 20.0))) <= 1);
  // The index: the same share of 0..top; iOS's 16 key positions (58 dB * n / 16, rounded as audiomxd sends them) are the
  // 16 indexes, only 0 is mute.
  CHECK(media_index(58, 58, 15) == 15 && media_index(0, 58, 15) == 0 && media_index(1, 58, 15) == 1 && media_index(57, 58, 15) == 15);
  CHECK(media_index(29, 58, 15) == 8 && media_index(29, 58, 25) == 13 && media_index(70, 58, 15) == 15 && media_index(3, 0, 15) == 15);
  for (unsigned n = 0; n <= 16; n++) {
    const int index = media_index((unsigned)lround(58.0 * n / 16.0), 58, 15);
    CHECK(index == (n == 0 ? 0 : n == 16 ? 15 : (int)n) || index == (int)n - 1);
  }
  for (unsigned raw = 1; raw <= 58; raw++) CHECK(media_index(raw, 58, 15) >= media_index(raw - 1, 58, 15));
  // Following: nothing set by the guest leaves One UI's index; a volume goes onto it and the samples stay whole.
  media.get = policy_get; media.set = policy_set; media.set_old = NULL; media.init = policy_init; media.top = policy_top;
  media_want = MEDIA_FOLLOW; media_steps = 15;
  atomic_store(&guest_volume, 0); atomic_store(&out_gain, UNITY);
  policy_is(0, 15, 4);
  media_hold(true, 0);
  CHECK(policy.gets == 0 && policy.sets == 0 && policy.index == 4);
  media_hold(true, VOLUME(29, 58));
  CHECK(policy.index == 8 && policy.sets == 1 && !policy.muted && atomic_load(&out_gain) == UNITY && atomic_load(&media_index_now) == 8);
  media_hold(false, VOLUME(29, 58));
  CHECK(policy.sets == 1);                                // already there
  media_hold(false, VOLUME(0, 58));
  CHECK(policy.index == 0 && atomic_load(&out_gain) == UNITY);
  media_hold(false, VOLUME(58, 58));
  CHECK(policy.index == 15);
  policy.refuse = -1;                                     // the set refused: the samples carry it, the index stays
  media_hold(false, VOLUME(38, 58));
  CHECK(policy.index == 15 && atomic_load(&out_gain) == gain_q15(38, 58) && atomic_load(&media_index_now) == 15);
  media_hold(false, VOLUME(38, 58));                      // asked again at the next look (its log line only once)
  CHECK(policy.sets == 5 && atomic_load(&out_gain) == gain_q15(38, 58));
  policy.refuse = 0;                                      // and taken again: back to whole samples
  media_hold(false, VOLUME(38, 58));
  CHECK(policy.index == 10 && atomic_load(&out_gain) == UNITY);
  // A volume as it arrives: the look runs on its thread, the newest value wins.
  policy_is(0, 15, 4);
  volume_changed(VOLUME(14, 58));
  volume_changed(VOLUME(43, 58));
  wait_idle();
  CHECK(!atomic_load(&media_busy) && policy.index == 11 && atomic_load(&out_gain) == UNITY);
  // Not on the index: kept, held at the top or at an index, or no AudioSystem: the samples carry it at once.
  policy_is(0, 15, 4);
  media_want = MEDIA_KEEP;
  volume_changed(VOLUME(29, 58));
  CHECK(policy.gets == 0 && policy.sets == 0 && atomic_load(&out_gain) == gain_q15(29, 58));
  media_want = MEDIA_TOP;
  volume_changed(VOLUME(48, 58));
  media_hold_start(false, 300);
  CHECK(policy.index == 15 && atomic_load(&out_gain) == gain_q15(48, 58));
  media_want = MEDIA_FOLLOW;
  media.get = NULL;
  policy_is(0, 15, 4);
  volume_changed(VOLUME(0, 58));
  CHECK(policy.sets == 0 && atomic_load(&out_gain) == 0);
  media.get = policy_get;
  // The samples' gain over a chunk: whole samples untouched, a held gain as it is, a change ramped across the chunk.
  int16_t frames[8] = { 1000, -1000, 1000, -1000, 1000, -1000, 1000, -1000 };
  scale(frames, 4, UNITY, UNITY);
  CHECK(frames[0] == 1000 && frames[7] == -1000);
  scale(frames, 4, 16384, 16384);
  CHECK(frames[0] == 500 && frames[1] == -500 && frames[6] == 500 && frames[7] == -500);
  int16_t ramp[8] = { 1000, 1000, 1000, 1000, 1000, 1000, 1000, 1000 };
  scale(ramp, 4, UNITY, 0);
  CHECK(ramp[0] == 750 && ramp[2] == 500 && ramp[4] == 250 && ramp[6] == 0 && ramp[1] == ramp[0]);
  int16_t edge[2] = { -32768, 32767 };
  scale(edge, 1, 0, UNITY);
  CHECK(edge[0] == -32768 && edge[1] == 32767);
  // The session's end: the index back as it was found before the first set (here media_cases' first: 4).
  CHECK(atomic_load(&media_found) == 4);
  policy_is(0, 15, 11);
  media_restore();
  CHECK(policy.index == 4 && policy.sets == 1 && !atomic_load(&media_busy));
  media_restore();                                        // already there: no set
  CHECK(policy.sets == 1);
  policy_is(0, 15, 11);
  media_want = MEDIA_KEEP;                                // kept: never touched
  media_restore();
  CHECK(policy.gets == 0 && policy.index == 11);
  media_want = MEDIA_FOLLOW;
  atomic_store(&guest_volume, 0); atomic_store(&out_gain, UNITY);
}

// What the helper does with the descriptors xnuhost had open when it started it (overlay review, 2026-11-23): in a child process of the test,
// a memfd like the guest's RAM, a pipe, a file and a duplicate of the log are open besides the socket; close_inherited leaves 0 to 2 and the socket
// and closes the rest, and says which. The child reports over the socket it kept.
static void inherited_cases(void)
{
  int sv[2];
  CHECK(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) == 0);
  pid_t pid = fork();
  if (pid == 0) {
    int extra[5], pipes[2], n = 0;
    extra[n++] = (int)syscall(SYS_memfd_create, "xnuhost-ram", 0u);      // no CLOEXEC: what posix_spawn would have handed over
    if (pipe(pipes)) _exit(2);
    extra[n++] = pipes[0]; extra[n++] = pipes[1];
    extra[n++] = open("/dev/null", O_RDONLY);
    extra[n++] = dup(2);
    char list[96], verdict[200];
    unsigned closed = close_inherited(sv[1], list, sizeof list);
    bool ok = closed >= (unsigned)n;
    for (int i = 0; i < n; i++) {
      char num[16];
      snprintf(num, sizeof num, "%d", extra[i]);
      ok = ok && fcntl(extra[i], F_GETFD) < 0 && strstr(list, num);
    }
    ok = ok && fcntl(0, F_GETFD) >= 0 && fcntl(1, F_GETFD) >= 0 && fcntl(2, F_GETFD) >= 0 && fcntl(sv[1], F_GETFD) >= 0;
    snprintf(verdict, sizeof verdict, "%s closed=%u list=%s", ok ? "ok" : "bad", closed, list);
    (void)!write(sv[1], verdict, strlen(verdict));
    _exit(0);
  }
  char verdict[200] = "";
  ssize_t got = pid > 0 ? recv(sv[0], verdict, sizeof verdict - 1, 0) : -1;
  if (got > 0) verdict[got] = 0;
  int status = 0;
  if (pid > 0) waitpid(pid, &status, 0);
  CHECK(got > 0 && !strncmp(verdict, "ok ", 3));
  if (got <= 0 || strncmp(verdict, "ok ", 3)) fprintf(stderr, "inherited_cases: %s\n", got > 0 ? verdict : "no answer");
  close(sv[0]); close(sv[1]);
}

int main(void)
{
  setvbuf(stderr, NULL, _IOLBF, 0);
  keep_descriptors = true;                                // the helper runs in a thread of this process below: it keeps the test's own
  inherited_cases();
  peak_cases();
  media_cases();
  volume_cases();
  policy_is(0, 15, 4);                                    // the cases below open speaker streams with no volume set: One UI's index stays
  // 1. Drift, one stream per case (no linger).
  helper_up("0");
  dac_ppm = 0; speaker_case(0);
  dac_ppm = 2000; speaker_case(-2000);                    // the DAC 2000 ppm fast: the guest is slow against it
  dac_ppm = -2000; speaker_case(2000);
  // The microphone: about a second of 240-frame periods comes back, in order.
  send_header(AU_START, false, 1, 48000);
  struct { struct au_header h; int16_t pcm[AU_MAX_FRAMES]; } p;
  unsigned periods = 0, frames = 0;
  int16_t first = 0;
  struct timespec t0;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  while (elapsed(&t0) < 1.0) {
    ssize_t got = recv(guest_fd, &p, sizeof p, 0);
    if (got < (ssize_t)sizeof p.h || p.h.kind != AU_PCM) continue;
    if (!periods) first = p.pcm[0];
    periods++;
    frames += p.h.value;
  }
  send_header(AU_STOP, false, 0, 0);
  CHECK(periods >= 180 && periods <= 210);
  CHECK(frames == periods * 240);
  CHECK(first == 100);
  // The stream stays open and running after the STOP: a second recording has its periods at once, from the same stream.
  { struct timespec nap = { 0, 300000000 }; nanosleep(&nap, NULL); }
  while (recv(guest_fd, &p, sizeof p, MSG_DONTWAIT) > 0) { }
  send_header(AU_START, false, 1, 48000);
  periods = 0;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  while (elapsed(&t0) < 0.3) {
    ssize_t got = recv(guest_fd, &p, sizeof p, 0);
    if (got >= (ssize_t)sizeof p.h && p.h.kind == AU_PCM) periods++;
  }
  send_header(AU_STOP, false, 0, 0);
  CHECK(periods >= 45 && periods <= 70);
  CHECK(atomic_load(&mic_opens) == 1);
  helper_down();

  // 2. Linger: a START soon after a STOP takes the open stream (no new open, no stall); the stream closes after
  // the silence.
  fprintf(stderr, "-- linger 1 s; the new track stalls 200 ms\n");
  dac_ppm = 0;
  dac_stall_s = 0.2;
  helper_up("1");
  send_header(AU_START, true, 2, 48000);
  play(1, 0);
  pthread_mutex_lock(&ring_lock);
  CHECK(ostat.overflows == 0 && ostat.dropped == 0);      // the stall's audio waits in the ring, none is cut
  pthread_mutex_unlock(&ring_lock);
  send_header(AU_STOP, true, 0, 0);
  struct timespec nap = { 0, 500000000 };
  nanosleep(&nap, NULL);
  pthread_mutex_lock(&ring_lock);
  CHECK(ostat.played == ostat.in && ring_count == 0);      // the tail played after the STOP, nothing was cleared
  pthread_mutex_unlock(&ring_lock);
  AAudioStream *first_stream = last_out;
  CHECK(out_dir.stream != NULL);
  send_header(AU_START, true, 2, 48000);
  play(1, 0);
  CHECK(last_out == first_stream);
  pthread_mutex_lock(&ring_lock);
  CHECK(ostat.underruns == 0 && ostat.overflows == 0 && ostat.in == 48000);
  pthread_mutex_unlock(&ring_lock);
  CHECK(first_stream->dac_underflows == 0);
  // iOS's volume through the socket: onto the index, the tone at its own level; then refused: the tone scaled. (The
  // helper's own lookup found no AudioSystem on this host: the fake one is put in its place.)
  media.get = policy_get; media.set = policy_set; media.set_old = NULL; media.init = policy_init; media.top = policy_top;
  CHECK(policy.sets == 0 && policy.index == 4);            // no volume from the guest so far: One UI's index as it was
  send_header(AU_VOLUME, true, 0, VOLUME(29, 58));
  send_header(AU_VOLUME, true, 0, VOLUME(59, 58));         // above its range: not taken
  send_header(AU_VOLUME, true, 0, 29);                     // no range: not taken
  first_stream->peak = 0;
  play(0.5, 0);
  wait_idle();
  CHECK(policy.index == 8 && atomic_load(&guest_volume) == VOLUME(29, 58));
  CHECK(first_stream->peak >= 990 && first_stream->peak <= 1000);
  policy.refuse = -1;
  send_header(AU_VOLUME, true, 0, VOLUME(38, 58));         // -20 dB
  play(0.3, 0);
  wait_idle();
  first_stream->peak = 0;
  play(0.5, 0);
  CHECK(policy.index == 8 && atomic_load(&out_gain) == gain_q15(38, 58));
  CHECK(first_stream->peak >= 95 && first_stream->peak <= 101);
  policy.refuse = 0;
  send_header(AU_STOP, true, 0, 0);
  nap.tv_sec = 2; nap.tv_nsec = 600000000;
  nanosleep(&nap, NULL);
  CHECK(out_dir.stream == NULL);
  helper_down();
  CHECK(policy.index == 4);                               // the helper put One UI's index back as it went
  printf("test_audio_helper: %d checks, %d failed\n", checks, failures);
  return failures != 0;
}
