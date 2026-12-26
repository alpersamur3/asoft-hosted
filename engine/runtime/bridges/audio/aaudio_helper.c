// SPDX-License-Identifier: MIT
// oneios-audio: the AAudio end of the audio bridge (audio/backend.c explains why it is a process).
// Run by xnuhost as `oneios-audio FD`: FD is a SOCK_SEQPACKET socket carrying audio_proto.h.
//
// Output: 48 kHz S16 stereo periods from the guest go into a ring. A writer thread of this process (normal
// priority) takes one AAudio burst at a time from the ring and writes it with a blocking AAudioStream_write, so
// the DAC paces it. The guest's clock and the DAC's are not the same clock, and the guest's periods come in bursts
// when its vCPU was late:
//   - before the first chunk plays, and after AAudio ran dry (an underrun: the missing part is silence), silence
//     fills the level (the ring + what AAudio holds) to one AAudio burst plus a target (ONEIOS_AUDIO_TARGET_MS,
//     default 20 ms); each underrun raises the target by 5 ms, to at most 80 ms;
//   - clock drift: the level (the ring plus what AAudio holds) is averaged over about 1 s; its value 1 s after the
//     start is the reference, and while the average is more than 5 ms above or below it, each chunk of 240 frames
//     is played from 241 or 239 ring frames (linear interpolation: up to 4166 ppm), never by cutting audio;
//   - a ring that holds more than the target plus 60 ms drops its oldest audio down to the target (an overflow),
//     and a ring above the target plus 10 ms on average is played 0.4 % faster (1.25 % above 40 ms). Until the
//     server has taken the stream's first frames (a new deep-buffer track takes nothing for about 200 ms) the
//     limit is the whole ring (500 ms), then what the stall left plus 40 ms, shrinking as it plays: on the phone a cut there
//     lost the first 120 ms of iOS's first sound;
//   - the guest's STOP keeps the stream open for ONEIOS_AUDIO_LINGER_S (60 s): what the ring still holds plays,
//     then silence; iOS starts and stops its device around each sound, and a reopened track stalls again (the
//     open and the new track's first ~200 ms before the server takes frames: a UI sound after a pause came that
//     much later than the rest). Then it is closed. 60 s covers a typing or a browsing session's pauses; the
//     price is the phone's speaker path kept on with silence for that minute.
// Input: one thread for the life of the process reads the microphone in periods of 240 frames (blocking
// AAudioStream_read) and sends each one to xnuhost. The stream is opened once and kept: started at the guest's START,
// stopped (not closed) at its STOP. In a session an open takes about 10 s (phone, 2026-11-17: a recording's first
// 10 s were silence, at every recording), so the thread opens it ahead of the first START, ASOFT_AUDIO_MIC_AHEAD_S
// (default 15; 0: at the first START) after the helper's start; a stream that is open and not started records nothing.
// The start takes as long again (5.0 s each, phone 2026-11-17 09:20: with the open ahead a recording still began
// 5 s late), so the stream is started right after its open and runs for the whole session; its periods are dropped
// while the guest does not record (ASOFT_AUDIO_MIC_KEEP=0: started at each START, stopped at each STOP).
// The main thread never waits for it: the speaker's periods keep going into the ring during an open.
//
// The way back to One UI (docs/hardware.md section 6): no thread of this process may run realtime. AAudio gives
// a realtime (SCHED_FIFO) callback thread to an MMAP stream and to a FAST track with a callback, and it asks
// system_server's scheduling_policy service for it; in a session that service is gone. So: no data callback,
// AAudio's MMAP path off for this process (AAudio_setMMapPolicy NEVER), performance mode NONE (on the phone
// LOW_LATENCY without a callback and MMAP gave the same normal-mixer track). And a guard: every thread of the process is checked after each start and every 10 s, and one found SCHED_FIFO or
// SCHED_RR is set back to SCHED_OTHER (logged).
//
// The volume: iOS's own control (the Speaker's volume) comes from the guest as AU_VOLUME, with the samples at full
// scale. The helper carries it on One UI's media volume index for the built-in speaker, and scales the samples itself
// when it cannot ("The volume" below).
//
// One UI's audioserver and its AAudio service (media.aaudio) keep running in a session. A root process is a
// "service uid" for audioserver, so no app-op is asked for playback; recording needs the microphone's permission
// check to pass for uid 0 (docs/hardware.md section 6 says what the phone showed).
//
// Log lines: "oneios-audio: ..." on stderr (xnuhost's log): each stream's open (its mode), a report every 10 s
// while a stream runs, and one at its stop: frames, underruns, overflows, slips, the ring's fill, the latency, and the peak
// level of the frames that came in during the interval (dBFS, or "silent"; reset at each report).
#define _GNU_SOURCE
#include "audio_proto.h"
#include <aaudio/AAudio.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif
#include <time.h>
#include <unistd.h>

#define RATE 48000u
#define RING_FRAMES 24000u                       // 500 ms of stereo at 48 kHz (a new track's stall and a burst)
#define MAX_BURST 9600u                          // the largest AAudio burst taken as it is
#define IN_PERIOD 240u
#define FRAMES_MS(f) ((unsigned)((f) * 1000ull / RATE))
#define MS_FRAMES(ms) ((unsigned)((ms) * (RATE / 1000u)))

static int sock;
static unsigned target_ms = 20, target_max_ms = 80;
static unsigned buffer_bursts = 2;

// ---- the speaker ring (guarded by ring_lock) ----------------------------------------------------
static int16_t ring[RING_FRAMES * 2];
static unsigned ring_head, ring_count, target;   // frames
static bool priming = true, guest_on;            // guest_on: between the guest's START and STOP
static bool consuming;                           // the server has taken frames from this stream (after its start stall)
static unsigned allowance = RING_FRAMES;         // the most the ring may hold now: the stall's backlog, shrinking as it plays
static unsigned generation;                      // counts the guest's STARTs: the writer measures its level anew
static unsigned linger_s = 60;
static pthread_mutex_t ring_lock = PTHREAD_MUTEX_INITIALIZER;

// peak: the largest |sample| of the frames that came in since the last report (0..32768; 0 = all zero).
struct out_stats { uint64_t in, played, underruns, overflows, dropped, slips_up, slips_down; unsigned fill_min, fill_max, peak; };
static struct out_stats ostat;

typedef struct {
  AAudioStream *stream;
  pthread_t thread;
  bool thread_on;
  atomic_bool run;
  unsigned channels, burst;
  uint64_t frames;                               // written (output) or read (input) through AAudio
  struct timespec started, reported;
} dir_state;
static dir_state out_dir, in_dir;
static uint64_t in_sent, in_lost, in_short;

static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + t.tv_nsec / 1e9; }
static double since(const struct timespec *t) { return now_s() - ((double)t->tv_sec + t->tv_nsec / 1e9); }

static void report(bool output, int error)
{
  struct au_header header = { .kind = AU_STATE, .output = output, .value = (uint32_t)error };
  // Never block: xnuhost reads its end only while the microphone runs (backend.c), and a full socket would
  // stop this process's receive loop.
  (void)send(sock, &header, sizeof header, MSG_DONTWAIT | MSG_NOSIGNAL);
}

// ---- no realtime threads ------------------------------------------------------------------------
static unsigned demote_realtime(void)
{
  DIR *tasks = opendir("/proc/self/task");
  unsigned demoted = 0;
  if (!tasks) return 0;
  for (struct dirent *e; (e = readdir(tasks));) {
    pid_t tid = (pid_t)atoi(e->d_name);
    if (tid <= 0) continue;
    int policy = sched_getscheduler(tid);
    if (policy < 0) continue;
    policy &= ~SCHED_RESET_ON_FORK;
    if (policy != SCHED_FIFO && policy != SCHED_RR) continue;
    struct sched_param normal = { 0 };
    int rc = sched_setscheduler(tid, SCHED_OTHER, &normal);
    fprintf(stderr, "oneios-audio: thread %d was %s: %s\n", (int)tid, policy == SCHED_FIFO ? "SCHED_FIFO" : "SCHED_RR",
            rc ? strerror(errno) : "set back to SCHED_OTHER");
    demoted++;
  }
  closedir(tasks);
  return demoted;
}

// ---- AAudio ---------------------------------------------------------------------------------------
static void mmap_off(void)
{
  // AAudioTesting.h: exported by libaaudio (Android 17 on the phone: AAudio_setMMapPolicy, AAudioStream_isMMapUsed);
  // looked up at run time, the NDK's stub library does not list them.
  void *lib = dlopen("libaaudio.so", RTLD_NOW | RTLD_NOLOAD);
  aaudio_result_t (*set_policy)(int32_t) = lib ? (aaudio_result_t (*)(int32_t))dlsym(lib, "AAudio_setMMapPolicy") : NULL;
  if (!set_policy) { fprintf(stderr, "oneios-audio: AAudio_setMMapPolicy not found (MMAP is only refused by performance mode NONE)\n"); return; }
  aaudio_result_t rc = set_policy(1 /* AAUDIO_POLICY_NEVER */);
  if (rc != AAUDIO_OK) fprintf(stderr, "oneios-audio: AAudio_setMMapPolicy(NEVER): %s\n", AAudio_convertResultToText(rc));
}

static int mmap_used(AAudioStream *stream)
{
  static bool (*used)(AAudioStream *);
  static bool looked;
  if (!looked) { void *lib = dlopen("libaaudio.so", RTLD_NOW | RTLD_NOLOAD); used = lib ? (bool (*)(AAudioStream *))dlsym(lib, "AAudioStream_isMMapUsed") : NULL; looked = true; }
  return used ? used(stream) : -1;
}

// ---- the volume -----------------------------------------------------------------------------------
// The speaker stream is a media track, and audioserver scales it by the media stream's volume index for the output's
// device: One UI's last media volume. In a session nothing moves it (AudioService lives in system_server, the volume
// keys go to iOS): on the phone 3 of 15 was a gain of 0.0104 (-39.7 dB) and 4 of 15 0.0207 (-33.7 dB), under
// whatever iOS's own volume was.
// And a gain on the samples is not a volume control on this phone: its speaker path levels what it is given, before
// the index's gain (measured with the phone's own microphone, docs/hardware.md section 6: at one index a 1 kHz tone
// of -31 to -1 dBFS came out within 3 dB of one level; at one level the indexes 1 to 15 were 46 dB apart). iOS's
// volume as a gain on the samples was heard as "always full".
// So the guest sends its Speaker's volume here (AU_VOLUME: raw of steps, raw = steps is 0 dB) and leaves the samples
// at full scale, and the helper puts it on the index: raw / steps of the index's range, rounded, any raw above 0 at
// least index 1, raw 0 = index 0 (mute). iOS's curve for media is linear in dB, so its 16 key positions are One UI's
// 16 indexes and its slider's half is One UI's half: the loudness of each step is the one this speaker was tuned for.
// The index is set when a volume arrives and at each open of the stream, and looked at again with every 10 s report
// (an audioserver that restarted in a session has no range and no index at all: it gets 0..15, AOSP's, or
// ro.config.media_vol_steps). Until the guest has set a volume the index stays as One UI left it, and the helper puts
// that index back when xnuhost closes the socket (the session's end).
// When the index does not carry the volume, the helper scales the samples by it, as the guest's engine did: when
// AudioSystem's calls are not found or the set is refused, and with ASOFT_AUDIO_MEDIA_VOLUME=keep (One UI's level
// stays), =max or =INDEX (the index held there). The default is "follow". Other outputs (a headset, Bluetooth) keep
// One UI's level. AudioService writes its own indexes back when system_server starts again.
// AudioSystem is not in the NDK: its functions are looked up in libaudioclient.so (AOSP) or libaudiobase.so (One UI 8).
// The calls run on a thread of their own, never on the receive loop or the writer: an open waits for them 300 ms.
#define MEDIA_STREAM 3                           // AUDIO_STREAM_MUSIC
#define SPEAKER_DEVICE 0x2u                      // AUDIO_DEVICE_OUT_SPEAKER
#define MEDIA_TOP (-1)
#define MEDIA_KEEP (-2)
#define MEDIA_FOLLOW (-3)
#define UNITY 32768u                             // a gain of 1 in Q15
struct media_attributes { int32_t content_type, usage, source; uint32_t flags; char tags[256]; } __attribute__((packed));   // audio_attributes_t
static struct {
  int (*get)(int stream, int *index, unsigned device);
  int (*set)(int stream, int index, bool muted, unsigned device);      // Android 16 and later
  int (*set_old)(int stream, int index, unsigned device);
  int (*init)(int stream, int low, int high);
  int (*top)(const struct media_attributes *attributes, int *index);
} media;
static int media_want = MEDIA_FOLLOW, media_steps = 15;
static atomic_bool media_busy;
static atomic_uint guest_volume;                 // AU_VOLUME's value (raw, steps << 16); 0: the guest has set none
static atomic_uint out_gain = UNITY;             // what the writer scales the samples by (Q15); UNITY: the index carries the volume
static atomic_int media_index_now = -1;          // the index last seen or set (the report's)
static atomic_int media_found = -1;              // One UI's index before the first set: put back when xnuhost goes

static void *audio_system(const char *name)
{
  static const char *const libs[] = { "libaudioclient.so", "libaudiobase.so" };
  for (unsigned i = 0; i < 2; i++) {
    void *lib = dlopen(libs[i], RTLD_NOW);
    void *found = lib ? dlsym(lib, name) : NULL;
    if (found) return found;
  }
  return NULL;
}

static bool media_reachable(void) { return media_want != MEDIA_KEEP && media.get && (media.set || media.set_old); }

static void media_lookup(void)
{
  if (media_want == MEDIA_KEEP) { fprintf(stderr, "oneios-audio: volume: One UI's media volume kept (ASOFT_AUDIO_MEDIA_VOLUME=keep): the samples carry iOS's volume\n"); return; }
  media.get = (int (*)(int, int *, unsigned))audio_system("_ZN7android11AudioSystem20getStreamVolumeIndexE19audio_stream_type_tPi15audio_devices_t");
  media.set = (int (*)(int, int, bool, unsigned))audio_system("_ZN7android11AudioSystem20setStreamVolumeIndexE19audio_stream_type_tib15audio_devices_t");
  media.set_old = (int (*)(int, int, unsigned))audio_system("_ZN7android11AudioSystem20setStreamVolumeIndexE19audio_stream_type_ti15audio_devices_t");
  media.init = (int (*)(int, int, int))audio_system("_ZN7android11AudioSystem16initStreamVolumeE19audio_stream_type_tii");
  media.top = (int (*)(const struct media_attributes *, int *))audio_system("_ZN7android11AudioSystem30getMaxVolumeIndexForAttributesERK18audio_attributes_tRi");
  if (!media_reachable())
    fprintf(stderr, "oneios-audio: volume: AudioSystem's volume calls not found: One UI's media volume stays, the samples carry iOS's volume\n");
}

// The gain of raw (steps = 0 dB, 1 dB a step, 0 = silence) in Q15, in integers: 10^(-1/20) = 58409/65536 for each dB
// below full scale (the arithmetic of the guest's engine, staged/audio.rs).
static unsigned gain_q15(unsigned raw, unsigned steps)
{
  if (!steps || raw >= steps) return UNITY;
  if (!raw) return 0;
  uint64_t g = 1ull << 32;
  for (unsigned i = raw; i < steps; i++) g = (g * 58409 + 32768) >> 16;
  return (unsigned)((g + (1ull << 16)) >> 17);
}

// The media index for raw of steps: the same share of 0..top, rounded; only raw 0 is index 0 (mute).
static int media_index(unsigned raw, unsigned steps, int top)
{
  if (!steps || raw >= steps) return top;
  if (!raw) return 0;
  int index = (int)((2ull * raw * (unsigned)top + steps) / (2ull * steps));
  return index < 1 ? 1 : index;
}

// One look at the speaker's media index, and a set when it is not the wanted one: the guest's `volume` on the index
// ("follow"), or the index held. `say`: log it when nothing changed too.
static void media_hold(bool say, unsigned volume)
{
  static const struct media_attributes track = { .content_type = 2 /* MUSIC */, .usage = 1 /* MEDIA */ };
  const unsigned raw = volume & 0xffff, steps = volume >> 16;
  const bool follow = media_want == MEDIA_FOLLOW;
  if (follow && !steps) { if (say) fprintf(stderr, "oneios-audio: volume: the guest has set none yet: One UI's media volume stays\n"); return; }
  int top = media_steps, now = -1;
  if (media.top && media.top(&track, &top) == 0 && top <= 0) {
    int rc = media.init ? media.init(MEDIA_STREAM, 0, media_steps) : -1;
    fprintf(stderr, "oneios-audio: volume: audioserver has no range for the media stream (it restarted in the session): 0..%d given (%d)\n", media_steps, rc);
    top = media_steps;
  }
  if (top <= 0) top = media_steps;
  int want = follow ? media_index(raw, steps, top) : media_want == MEDIA_TOP || media_want > top ? top : media_want;
  if (media.get(MEDIA_STREAM, &now, SPEAKER_DEVICE) != 0) now = -1;
  char whose[48] = "";
  if (follow) snprintf(whose, sizeof whose, " for iOS's %u of %u", raw, steps);
  static int refused = -1;                         // the index whose refusal is in the log: said once, not at every look
  int rc = 0;
  if (now != want) {
    if (now >= 0 && atomic_load(&media_found) < 0) atomic_store(&media_found, now);
    rc = media.set ? media.set(MEDIA_STREAM, want, false, SPEAKER_DEVICE) : media.set_old(MEDIA_STREAM, want, SPEAKER_DEVICE);
    if (!rc || refused != want)
      fprintf(stderr, "oneios-audio: volume: the speaker's media index %d -> %d of %d%s%s (%d)\n", now, want, top, whose,
              rc ? ": refused, the samples carry it" : "", rc);
    refused = rc ? want : -1;
  } else if (say) fprintf(stderr, "oneios-audio: volume: the speaker's media index is %d of %d%s\n", now, top, whose);
  atomic_store(&media_index_now, rc ? now : want);
  if (follow) atomic_store(&out_gain, rc ? gain_q15(raw, steps) : UNITY);
}

// Looks until the guest's volume is the one it looked for (a volume that arrives during a look is not lost).
static void *media_thread(void *arg)
{
  bool say = arg != NULL;
  for (;;) {
    unsigned seen = atomic_load(&guest_volume);
    media_hold(say, seen);
    say = false;
    if (atomic_load(&guest_volume) != seen) continue;
    atomic_store(&media_busy, false);
    if (atomic_load(&guest_volume) == seen || atomic_exchange(&media_busy, true)) return NULL;
  }
}

// Starts a look on its own thread (one at a time: a call that never returns leaves `media_busy` set and no thread
// follows it). `wait_ms`: how long the caller waits for it.
static void media_hold_start(bool say, unsigned wait_ms)
{
  if (!media_reachable()) return;
  if (!atomic_exchange(&media_busy, true)) {
    pthread_t thread;
    pthread_attr_t detached;
    pthread_attr_init(&detached);
    pthread_attr_setdetachstate(&detached, PTHREAD_CREATE_DETACHED);
    int rc = pthread_create(&thread, &detached, media_thread, say ? &media : NULL);
    pthread_attr_destroy(&detached);
    if (rc) { atomic_store(&media_busy, false); return; }
  }
  for (unsigned waited = 0; waited < wait_ms && atomic_load(&media_busy); waited += 5) { struct timespec nap = { 0, 5000000 }; nanosleep(&nap, NULL); }
  if (wait_ms && atomic_load(&media_busy)) fprintf(stderr, "oneios-audio: volume: no answer from audioserver in %u ms\n", wait_ms);
}

// The session's end (xnuhost closed the socket): One UI's index back as it was found, on its own thread like every
// look, waited for a second (an audioserver that does not answer must not keep the helper).
static void *restore_thread(void *arg)
{
  (void)arg;
  const int found = atomic_load(&media_found);
  int now = -1;
  if (media.get(MEDIA_STREAM, &now, SPEAKER_DEVICE) == 0 && now != found) {
    int rc = media.set ? media.set(MEDIA_STREAM, found, false, SPEAKER_DEVICE) : media.set_old(MEDIA_STREAM, found, SPEAKER_DEVICE);
    fprintf(stderr, "oneios-audio: volume: the speaker's media index %d -> %d, as One UI left it (%d)\n", now, found, rc);
  }
  atomic_store(&media_busy, false);
  return NULL;
}

static void media_restore(void)
{
  const struct timespec nap = { 0, 5000000 };
  if (atomic_load(&media_found) < 0 || !media_reachable()) return;
  for (unsigned waited = 0; atomic_exchange(&media_busy, true); waited += 5) { if (waited >= 1000) return; nanosleep(&nap, NULL); }
  pthread_t thread;
  pthread_attr_t detached;
  pthread_attr_init(&detached);
  pthread_attr_setdetachstate(&detached, PTHREAD_CREATE_DETACHED);
  int rc = pthread_create(&thread, &detached, restore_thread, NULL);
  pthread_attr_destroy(&detached);
  if (rc) { atomic_store(&media_busy, false); return; }
  for (unsigned waited = 0; waited < 1000 && atomic_load(&media_busy); waited += 5) nanosleep(&nap, NULL);
}

// The guest set its Speaker's volume: onto the index (its own thread; the gain follows the answer), or onto the samples.
static void volume_changed(unsigned volume)
{
  atomic_store(&guest_volume, volume);
  if (media_want == MEDIA_FOLLOW && media_reachable()) media_hold_start(false, 0);
  else atomic_store(&out_gain, gain_q15(volume & 0xffff, volume >> 16));
}

// The samples' gain over one chunk, ramped from the last chunk's when it changed (a step inside a sound is a click).
static void scale(int16_t *frames, unsigned count, unsigned from, unsigned to)
{
  if (from == UNITY && to == UNITY) return;
  for (unsigned i = 0; i < count; i++) {
    const int32_t g = (int32_t)from + ((int32_t)to - (int32_t)from) * (int32_t)(i + 1) / (int32_t)count;
    frames[2 * i] = (int16_t)((frames[2 * i] * g) >> 15);
    frames[2 * i + 1] = (int16_t)((frames[2 * i + 1] * g) >> 15);
  }
}

static const char *perf_name(aaudio_performance_mode_t mode)
{
  return mode == AAUDIO_PERFORMANCE_MODE_LOW_LATENCY ? "low latency" : mode == AAUDIO_PERFORMANCE_MODE_POWER_SAVING ? "power saving" : "none";
}

// start: request the start too (the speaker); the microphone thread starts its stream itself, at each START.
static AAudioStream *open_stream(bool output, unsigned rate, unsigned channels, bool start)
{
  AAudioStreamBuilder *builder;
  AAudioStream *stream = NULL;
  if (AAudio_createStreamBuilder(&builder) != AAUDIO_OK) return NULL;
  AAudioStreamBuilder_setDirection(builder, output ? AAUDIO_DIRECTION_OUTPUT : AAUDIO_DIRECTION_INPUT);
  AAudioStreamBuilder_setSampleRate(builder, (int32_t)rate);
  AAudioStreamBuilder_setChannelCount(builder, (int32_t)channels);
  AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_I16);
  AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_NONE);
  AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
  if (output) { AAudioStreamBuilder_setUsage(builder, AAUDIO_USAGE_MEDIA); AAudioStreamBuilder_setContentType(builder, AAUDIO_CONTENT_TYPE_MUSIC); }
  else AAudioStreamBuilder_setInputPreset(builder, AAUDIO_INPUT_PRESET_VOICE_RECOGNITION);
  aaudio_result_t result = AAudioStreamBuilder_openStream(builder, &stream);
  AAudioStreamBuilder_delete(builder);
  if (result != AAUDIO_OK) { fprintf(stderr, "oneios-audio: open %s: %s\n", output ? "speaker" : "microphone", AAudio_convertResultToText(result)); return NULL; }
  int32_t burst = AAudioStream_getFramesPerBurst(stream);
  // AAudio's own buffer: ONEIOS_AUDIO_BURSTS bursts (2 by default), the least that plays without gaps.
  if (output && burst > 0) AAudioStream_setBufferSizeInFrames(stream, burst * (int32_t)buffer_bursts);
  fprintf(stderr, "oneios-audio: %s open: %d Hz, %d channel(s), %s, sharing %s, mmap %d, burst %d, buffer %d of %d frames, device %d, session %d\n",
          output ? "speaker" : "microphone", AAudioStream_getSampleRate(stream), AAudioStream_getChannelCount(stream),
          perf_name(AAudioStream_getPerformanceMode(stream)),
          AAudioStream_getSharingMode(stream) == AAUDIO_SHARING_MODE_EXCLUSIVE ? "exclusive" : "shared", mmap_used(stream), burst,
          AAudioStream_getBufferSizeInFrames(stream), AAudioStream_getBufferCapacityInFrames(stream), AAudioStream_getDeviceId(stream),
          AAudioStream_getSessionId(stream));
  result = start ? AAudioStream_requestStart(stream) : AAUDIO_OK;
  if (result != AAUDIO_OK) { fprintf(stderr, "oneios-audio: start %s: %s\n", output ? "speaker" : "microphone", AAudio_convertResultToText(result)); AAudioStream_close(stream); return NULL; }
  return stream;
}

// Frames written but not yet played by the DAC, from AAudio's timestamp (-1: no timestamp yet).
static int pipeline_frames(dir_state *d)
{
  int64_t position, when;
  if (AAudioStream_getTimestamp(d->stream, CLOCK_MONOTONIC, &position, &when) != AAUDIO_OK) return -1;
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  int64_t now = (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
  int64_t played = position + (now - when) * (int64_t)RATE / 1000000000;
  int64_t queued = (int64_t)d->frames - played;
  return queued < 0 ? 0 : (int)queued;
}

// A peak (1..32768) as tenths of a dB below full scale (-90.3 dB for 1, 0 for 32768), in integers: log2 by repeated squaring (12
// fractional bits, about 0.02 dB), times 20*log10(2). No libm: the Android build links only -laaudio.
static int peak_db_tenths(unsigned peak)
{
  if (peak > 32768) peak = 32768;
  int whole = 0;
  while ((2u << whole) <= peak) whole++;                    // 2^whole <= peak < 2^(whole+1)
  uint64_t m = ((uint64_t)peak << 30) >> whole;             // the mantissa in [1, 2) as Q30
  unsigned frac = 0;
  for (int bit = 11; bit >= 0; bit--) {
    m = (m * m) >> 30;
    if (m >= (2ull << 30)) { m >>= 1; frac |= 1u << bit; }
  }
  int64_t q12 = ((int64_t)(whole - 15) * 4096) +(int64_t)frac;      // log2(peak / 32768) in Q12
  int64_t scaled = q12 * 60206;                                       // x 6.0206 dB per octave x 10, x 1000 over Q12
  return (int)(scaled >= 0 ? (scaled + 2048000) / 4096000 : -((-scaled + 2048000) / 4096000));
}

static void peak_text(char *out, size_t size, unsigned peak)
{
  if (!peak) { snprintf(out, size, "silent"); return; }
  int tenths = peak_db_tenths(peak);
  unsigned magnitude = (unsigned)(tenths < 0 ? -tenths : tenths);
  snprintf(out, size, "%s%u.%u dBFS", tenths < 0 ? "-" : "", magnitude / 10, magnitude % 10);
}

static void out_report(const char *when)
{
  pthread_mutex_lock(&ring_lock);
  struct out_stats s = ostat;
  unsigned fill = ring_count, aim = target;
  ostat.fill_min = ostat.fill_max = ring_count;
  ostat.peak = 0;
  pthread_mutex_unlock(&ring_lock);
  char peak[24], volume[80];
  peak_text(peak, sizeof peak, s.peak);
  const unsigned v = atomic_load(&guest_volume), gain = atomic_load(&out_gain);
  if (!v) snprintf(volume, sizeof volume, "not set by the guest");
  else if (gain == UNITY && media_want == MEDIA_FOLLOW) snprintf(volume, sizeof volume, "%u of %u on media index %d", v & 0xffff, v >> 16, atomic_load(&media_index_now));
  else snprintf(volume, sizeof volume, "%u of %u on the samples (x%u/32768)", v & 0xffff, v >> 16, gain);
  int queued = out_dir.stream ? pipeline_frames(&out_dir) : -1;
  int xruns = out_dir.stream ? AAudioStream_getXRunCount(out_dir.stream) : 0;
  fprintf(stderr, "oneios-audio: speaker %s: %.1f s, %llu frames in, %llu played, %llu underruns, %llu overflows (%llu frames dropped), "
          "slips +%llu/-%llu, ring %u ms (%u..%u, target %u), AAudio %d ms queued, %d xruns; latency about %d ms; peak %s; volume %s\n",
          when, since(&out_dir.started), (unsigned long long)s.in, (unsigned long long)s.played, (unsigned long long)s.underruns,
          (unsigned long long)s.overflows, (unsigned long long)s.dropped, (unsigned long long)s.slips_up, (unsigned long long)s.slips_down,
          FRAMES_MS(fill), FRAMES_MS(s.fill_min), FRAMES_MS(s.fill_max), FRAMES_MS(aim), queued < 0 ? -1 : (int)FRAMES_MS(queued), xruns,
          queued < 0 ? -1 : (int)FRAMES_MS((unsigned)queued + fill), peak, volume);
}

// One burst of output from the ring: `want` frames played from `take` frames of the ring (take = want, or one
// more or fewer to steer the fill toward the target), linear interpolation between them.
static void resample(int16_t *out, unsigned want, const int16_t *in, unsigned take)
{
  // A slip (a few frames more or fewer) is interpolated; a short chunk (an underrun, a sound's tail) is padded.
  if (take == want || take < 2 || want < 2 || take + 4 < want || take > want + 4) { memcpy(out, in, (take < want ? take : want) * 4u); if (take < want) memset(out + 2 * take, 0, (want - take) * 4u); return; }
  for (unsigned i = 0; i < want; i++) {
    uint64_t pos = (uint64_t)i * (take - 1) * 65536u / (want - 1);
    unsigned a = (unsigned)(pos >> 16), b = a + 1 < take ? a + 1 : a, f = (unsigned)(pos & 0xffff);
    for (unsigned c = 0; c < 2; c++) out[2 * i + c] = (int16_t)((in[2 * a + c] * (int32_t)(65536 - f) + in[2 * b + c] * (int32_t)f) >> 16);
  }
}

// Frames written to AAudio and not yet read by its server (what the next mixer cycles take).
static int64_t queued_frames(dir_state *d) { int64_t q = AAudioStream_getFramesWritten(d->stream) - AAudioStream_getFramesRead(d->stream); return q < 0 ? 0 : q; }

// The writer moves CHUNK frames at a time from the ring to AAudio (a blocking write: the DAC paces it). It waits
// while the ring has less than a chunk and AAudio still holds more than half a burst; only when AAudio is about to
// run dry does it play what the ring has and silence for the rest (an underrun), and prime again. Priming (and
// while the guest is stopped): silence keeps AAudio's queue at one burst (what the server takes in one cycle) plus
// the target; the guest's audio starts on that level, so it never falls below the target after a cycle.
#define CHUNK 240u
static void *writer(void *arg)
{
  (void)arg;
  dir_state *d = &out_dir;
  static int16_t chunk[CHUNK * 2], from[(CHUNK + 4) * 2];
  const int64_t low = d->burst / 2;
  double level = -1, reference = -1;                     // ring + AAudio's queue, averaged over about 200 chunks (1 s)
  unsigned settled = 0, seen = 0, gain_was = atomic_load(&out_gain);
  double ring_average = 0;
  while (atomic_load(&d->run)) {
    int64_t queued = queued_frames(d);
    bool taken = AAudioStream_getFramesRead(d->stream) > 0;
    unsigned take = 0;
    bool play = false;
    pthread_mutex_lock(&ring_lock);
    if (taken && !consuming) allowance = ring_count;    // the stall is over: what it left is the allowance
    consuming = taken;
    if (consuming) {
      unsigned floor = target + MS_FRAMES(60), now = ring_count > floor ? ring_count : floor;
      if (now < allowance) allowance = now;
    }
    if (seen != generation) { seen = generation; level = reference = -1; settled = 0; ring_average = 0; }
    if (priming) {
      // Before the guest's first chunk (and while it is stopped) AAudio is kept at a whole burst (what the server
      // takes in one cycle) plus the target with silence: a track left empty is disabled by the mixer, and the
      // level the guest's audio starts on is that.
      if (ring_count >= CHUNK + 1 && (int64_t)ring_count + queued >= (int64_t)(d->burst + target)) priming = false;
      else if (queued < (int64_t)(d->burst + target)) play = true;                   // a chunk of silence
    }
    if (play || priming) {}
    else if (ring_count >= CHUNK + 4) {
      play = true;
      double now = (double)ring_count + (double)queued;
      level = level < 0 ? now : level + (now - level) / 200.0;
      if (reference < 0 && ++settled == 200) reference = level;
      ring_average += (ring_count - ring_average) / 200.0;
      take = CHUNK;
      // Drift: one frame more or fewer in this chunk while the level is off its reference; and fewer while the
      // ring holds more than it needs (after a stall or a burst of late periods: that is latency), three fewer
      // while it holds 40 ms more (1.25 %: a stall's backlog of 200 ms goes in about 16 s).
      if (ring_average > target + MS_FRAMES(40)) { take = CHUNK + 3; ostat.slips_down += 3; level -= 3; ring_average -= 3; }
      else if ((reference >= 0 && level > reference + MS_FRAMES(5)) || ring_average > target + MS_FRAMES(10)) {
        take = CHUNK + 1; ostat.slips_down++; level -= 1; ring_average -= 1;
      }
      else if (reference >= 0 && level + MS_FRAMES(5) < reference) { take = CHUNK - 1; ostat.slips_up++; level += 1; }
    } else if (!guest_on) {                              // the guest stopped: its tail, then silence
      play = true;
      take = ring_count;
      if (!take) priming = true;
    } else if (queued < low) {                           // AAudio is about to run dry
      play = true;
      {
        take = ring_count;
        priming = true;
        ostat.underruns++;
        unsigned raised = target + MS_FRAMES(5);
        target = raised > MS_FRAMES(target_max_ms) ? MS_FRAMES(target_max_ms) : raised;
        level = reference = -1;
        settled = 0;
      }
    }
    for (unsigned i = 0; i < take; i++) {
      from[2 * i] = ring[2 * ring_head];
      from[2 * i + 1] = ring[2 * ring_head + 1];
      ring_head = (ring_head + 1) % RING_FRAMES;
    }
    ring_count -= take;
    ostat.played += take;
    if (play && ring_count < ostat.fill_min) ostat.fill_min = ring_count;
    pthread_mutex_unlock(&ring_lock);
    if (!play) { struct timespec nap = { 0, 2000000 }; nanosleep(&nap, NULL); }
    else {
      resample(chunk, CHUNK, from, take);
      const unsigned gain = atomic_load(&out_gain);
      scale(chunk, CHUNK, gain_was, gain);
      gain_was = gain;
      aaudio_result_t n = AAudioStream_write(d->stream, chunk, (int32_t)CHUNK, 200000000);   // 200 ms
      if (n < 0) {
        fprintf(stderr, "oneios-audio: speaker write: %s\n", AAudio_convertResultToText(n));
        report(true, EIO);
        struct timespec nap = { 0, 50000000 };
        nanosleep(&nap, NULL);
      } else d->frames += (uint64_t)n;
    }
    if (since(&d->reported) >= 10) { clock_gettime(CLOCK_MONOTONIC, &d->reported); out_report("running"); media_hold_start(false, 0); demote_realtime(); }
  }
  return NULL;
}

// ---- the microphone -----------------------------------------------------------------------------
// want: between the guest's START and STOP; starts: counts the STARTs (a STOP and a START in a row make the thread stop
// and start the stream, not read on). asked_rate, asked_channels: the last START's (48 kHz mono before the first).
static struct {
  pthread_mutex_t lock;
  pthread_cond_t changed;
  bool on, quit, want;
  unsigned starts, asked_rate, asked_channels;
} mic = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, false, false, false, 0, RATE, 1 };
static unsigned mic_ahead_s = 15;
static atomic_uint mic_opens;                    // streams opened (the host test's)

// Sleeps until the microphone's state changes, at most `seconds` (0: until it changes). mic.lock held.
static void mic_wait(double seconds)
{
  if (seconds <= 0) { pthread_cond_wait(&mic.changed, &mic.lock); return; }
  struct timespec until;
  clock_gettime(CLOCK_REALTIME, &until);
  until.tv_sec += (time_t)seconds;
  until.tv_nsec += (long)((seconds - (double)(time_t)seconds) * 1e9);
  if (until.tv_nsec >= 1000000000l) { until.tv_sec++; until.tv_nsec -= 1000000000l; }
  pthread_cond_timedwait(&mic.changed, &mic.lock, &until);
}

static void mic_close(dir_state *d)
{
  if (!d->stream) return;
  AAudioStream_close(d->stream);
  d->stream = NULL;
}

static bool mic_keep = true;                     // the stream runs from its open on (ASOFT_AUDIO_MIC_KEEP=0: started at each START)

// Starts the stream (one more try with a new stream: one that was open for long may be gone, its device changed).
static bool mic_start(dir_state *d, unsigned rate, unsigned channels, const char *when)
{
  const double t0 = now_s();
  aaudio_result_t result = AAudioStream_requestStart(d->stream);
  if (result != AAUDIO_OK) {
    fprintf(stderr, "oneios-audio: start microphone: %s; opening it again\n", AAudio_convertResultToText(result));
    mic_close(d);
    d->stream = open_stream(false, rate, channels, false);
    if (d->stream) { atomic_fetch_add(&mic_opens, 1); d->channels = (unsigned)AAudioStream_getChannelCount(d->stream); result = AAudioStream_requestStart(d->stream); }
    if (!d->stream || result != AAUDIO_OK) {
      if (d->stream) fprintf(stderr, "oneios-audio: start microphone: %s\n", AAudio_convertResultToText(result));
      mic_close(d);
      return false;
    }
  }
  fprintf(stderr, "oneios-audio: microphone started in %.0f ms (%s)\n", (now_s() - t0) * 1e3, when);
  demote_realtime();
  return true;
}

static void *mic_thread(void *arg)
{
  (void)arg;
  dir_state *d = &in_dir;
  struct { struct au_header header; int16_t pcm[AU_MAX_FRAMES]; } packet;
  static int16_t frames[IN_PERIOD * 8];
  const double ahead_at = now_s() + mic_ahead_s;
  bool ahead = mic_ahead_s != 0;                 // still to be opened ahead of a START
  bool running = false, recording = false;       // the stream is started; its periods go to the guest
  unsigned opened_rate = 0, opened_channels = 0, failed_start = 0, rec_start = 0;
  for (;;) {
    pthread_mutex_lock(&mic.lock);
    // Nothing to do: until a START, or (no stream yet) until it is time to open one ahead. After a START that failed,
    // until the next one. A running stream is read on, wanted or not.
    while (!running && !mic.quit && !(mic.want && mic.starts != failed_start) && !(ahead && !d->stream && now_s() >= ahead_at))
      mic_wait(ahead && !d->stream ? ahead_at - now_s() + 0.01 : 0);
    const bool quit = mic.quit;
    const unsigned start = mic.starts, rate = mic.asked_rate, channels = mic.asked_channels;
    const bool want = mic.want && start != failed_start;
    pthread_mutex_unlock(&mic.lock);
    // The end of a recording: the guest's STOP, another START, the end of the process.
    if (recording && (quit || !want || start != rec_start)) {
      recording = false;
      fprintf(stderr, "oneios-audio: microphone stopped: %.1f s, %llu frames, %llu periods sent, %llu lost, %llu short\n", since(&d->started),
              (unsigned long long)d->frames, (unsigned long long)in_sent, (unsigned long long)in_lost, (unsigned long long)in_short);
      if (!mic_keep && d->stream) { AAudioStream_requestStop(d->stream); running = false; }
    }
    if (quit) break;
    if (d->stream && (rate != opened_rate || channels != opened_channels)) {
      if (running) AAudioStream_requestStop(d->stream);
      running = false;
      mic_close(d);
    }
    if (!d->stream) {
      const double t0 = now_s();
      d->stream = open_stream(false, rate, channels, false);
      ahead = false;                             // one try ahead; after it, opens are at a START
      fprintf(stderr, "oneios-audio: microphone %s in %.0f ms (%s)\n", d->stream ? "opened" : "not opened", (now_s() - t0) * 1e3,
              want ? "at the guest's start: its recording begins this much late" : "ahead of the guest's first start");
      if (!d->stream) { if (want) { report(false, EIO); failed_start = start; } continue; }
      atomic_fetch_add(&mic_opens, 1);
      opened_rate = rate; opened_channels = channels;
      d->channels = (unsigned)AAudioStream_getChannelCount(d->stream);
    }
    if (!running) {
      if (!want && !mic_keep) continue;
      running = mic_start(d, rate, channels, want ? "at the guest's start: its recording begins this much late" : "ahead: it runs from here on, its sound dropped until the guest records");
      if (!running) { if (want) report(false, EIO); failed_start = start; if (!want) mic_keep = false; continue; }
    }
    if (want && !recording) {
      recording = true;
      rec_start = start;
      in_sent = in_lost = in_short = 0;
      d->frames = 0;
      clock_gettime(CLOCK_MONOTONIC, &d->started);
      d->reported = d->started;
    }
    unsigned read_channels = d->channels ? d->channels : 1;
    if (read_channels > 8) read_channels = 8;
    aaudio_result_t n = AAudioStream_read(d->stream, frames, IN_PERIOD, 200000000);
    if (n < 0) {
      fprintf(stderr, "oneios-audio: microphone read: %s\n", AAudio_convertResultToText(n));
      if (recording) { report(false, EIO); recording = false; }
      running = false;
      mic_close(d);                              // a new stream at the next START
      failed_start = start;
      continue;
    }
    if (n == 0 || !recording) continue;          // not recording: the period is dropped
    if ((unsigned)n < IN_PERIOD) in_short++;
    d->frames += (uint64_t)n;
    packet.header = (struct au_header){ .kind = AU_PCM, .output = 0, .channels = 1, .value = (uint32_t)n };
    for (int i = 0; i < n; i++) packet.pcm[i] = frames[(unsigned)i * read_channels];    // the first channel
    if (send(sock, &packet, sizeof packet.header + (size_t)n * 2, MSG_DONTWAIT | MSG_NOSIGNAL) < 0) in_lost++;
    else in_sent++;
    if (since(&d->reported) >= 10) {
      clock_gettime(CLOCK_MONOTONIC, &d->reported);
      fprintf(stderr, "oneios-audio: microphone running: %.1f s, %llu frames, %llu periods sent, %llu lost (xnuhost behind), %llu short, %d xruns\n",
              since(&d->started), (unsigned long long)d->frames, (unsigned long long)in_sent, (unsigned long long)in_lost,
              (unsigned long long)in_short, AAudioStream_getXRunCount(d->stream));
      demote_realtime();
    }
  }
  if (d->stream && running) AAudioStream_requestStop(d->stream);
  mic_close(d);
  return NULL;
}

// The guest's START and STOP of the microphone, and the end of the process: for the thread, never waited for (but the end).
static void mic_set(bool want, unsigned rate, unsigned channels)
{
  pthread_mutex_lock(&mic.lock);
  if (want) { mic.starts++; mic.asked_rate = rate ? rate : RATE; mic.asked_channels = channels ? channels : 1; }
  mic.want = want;
  pthread_cond_broadcast(&mic.changed);
  pthread_mutex_unlock(&mic.lock);
}

static void mic_up(void)
{
  pthread_mutex_lock(&mic.lock);
  mic.quit = mic.want = false;
  pthread_mutex_unlock(&mic.lock);
  mic.on = pthread_create(&in_dir.thread, NULL, mic_thread, NULL) == 0;
  if (!mic.on) fprintf(stderr, "oneios-audio: no microphone: its thread: %s\n", strerror(errno));
}

static void mic_down(void)
{
  if (!mic.on) return;
  pthread_mutex_lock(&mic.lock);
  mic.quit = true;
  pthread_cond_broadcast(&mic.changed);
  pthread_mutex_unlock(&mic.lock);
  pthread_join(in_dir.thread, NULL);
  mic.on = false;
}

// The speaker's stream (the microphone's is its thread's: mic_set).
static void stop_dir(bool output)
{
  dir_state *d = &out_dir;
  if (!output || !d->stream) return;
  pthread_mutex_lock(&ring_lock); guest_on = false; pthread_mutex_unlock(&ring_lock);
  atomic_store(&d->run, false);
  if (d->thread_on) { pthread_join(d->thread, NULL); d->thread_on = false; }
  out_report("stopped");
  AAudioStream_requestStop(d->stream);
  AAudioStream_close(d->stream);
  d->stream = NULL;
}

// The guest's STOP of the speaker: the stream plays silence and stays open for linger_s.
static struct timespec idle_since;
static void pause_output(void)
{
  if (!out_dir.stream || !guest_on) return;
  out_report("stopped by the guest");
  pthread_mutex_lock(&ring_lock);
  guest_on = false;                                      // the writer plays what the ring holds, then silence
  pthread_mutex_unlock(&ring_lock);
  clock_gettime(CLOCK_MONOTONIC, &idle_since);
}

static int start_dir(bool output, unsigned rate, unsigned channels)
{
  dir_state *d = &out_dir;
  if (!output) { mic_set(true, rate, channels); return 0; }
  if (d->stream && rate == (unsigned)AAudioStream_getSampleRate(d->stream) && channels == d->channels) {
    pthread_mutex_lock(&ring_lock);                      // the lingering stream: on at once (a tail still in the ring plays first)
    guest_on = true;
    generation++;
    memset(&ostat, 0, sizeof ostat);
    pthread_mutex_unlock(&ring_lock);
    clock_gettime(CLOCK_MONOTONIC, &d->started);
    return 0;
  }
  stop_dir(output);
  pthread_mutex_lock(&ring_lock);
  consuming = false;
  allowance = RING_FRAMES;
  ring_head = ring_count = 0;
  priming = true;
  guest_on = true;
  generation++;
  target = MS_FRAMES(target_ms);
  memset(&ostat, 0, sizeof ostat);
  pthread_mutex_unlock(&ring_lock);
  media_hold_start(true, 300);                           // before the track starts: its first sound at the level
  d->stream = open_stream(output, rate, channels, true);
  if (!d->stream) return EIO;
  int32_t burst = AAudioStream_getFramesPerBurst(d->stream);
  d->burst = burst >= 16 && burst <= (int32_t)MAX_BURST ? (unsigned)burst : 240u;
  d->channels = (unsigned)AAudioStream_getChannelCount(d->stream);
  d->frames = 0;
  clock_gettime(CLOCK_MONOTONIC, &d->started);
  d->reported = d->started;
  atomic_store(&d->run, true);
  d->thread_on = pthread_create(&d->thread, NULL, writer, NULL) == 0;
  if (!d->thread_on) { stop_dir(output); return EAGAIN; }
  demote_realtime();
  return 0;
}

static void put_pcm(const int16_t *pcm, unsigned frames)
{
  pthread_mutex_lock(&ring_lock);
  ostat.in += frames;
  for (unsigned i = 0; i < 2 * frames; i++) {            // the report's peak: every frame that arrives, whether the ring takes it or not
    int s = pcm[i];
    unsigned magnitude = (unsigned)(s < 0 ? -s : s);
    if (magnitude > ostat.peak) ostat.peak = magnitude;
  }
  if (!guest_on) { pthread_mutex_unlock(&ring_lock); return; }
  // Before the server takes its first frames (a new track's stall, about 200 ms) the whole ring holds: the start of
  // a short sound is all there is of it.
  unsigned limit = !consuming ? RING_FRAMES : allowance + MS_FRAMES(40) > target + MS_FRAMES(60) ? allowance + MS_FRAMES(40) : target + MS_FRAMES(60);
  if (limit > RING_FRAMES) limit = RING_FRAMES;
  if (ring_count + frames > limit) {                   // far ahead of the DAC: drop the oldest audio down to the target
    unsigned keep = target < ring_count ? target : ring_count;
    if (keep + frames > RING_FRAMES) keep = RING_FRAMES - frames;
    ring_head = (ring_head + ring_count - keep) % RING_FRAMES;
    ostat.overflows++;
    generation++;                                      // the level after a stall is no reference for the drift
    ostat.dropped += ring_count - keep;
    ring_count = keep;
  }
  for (unsigned i = 0; i < frames; i++) {
    unsigned at = (ring_head + ring_count + i) % RING_FRAMES;
    ring[2 * at] = pcm[2 * i];
    ring[2 * at + 1] = pcm[2 * i + 1];
  }
  ring_count += frames;
  if (ring_count > ostat.fill_max) ostat.fill_max = ring_count;
  pthread_mutex_unlock(&ring_lock);
}

// Everything xnuhost had open that this process does not need. posix_spawn closes only the CLOEXEC descriptors, and xnuhost holds the
// guest's RAM, the trap memfd, the display's and the GPU's descriptors: a helper that kept them would keep 4 GB of guest RAM pinned
// after xnuhost died, for as long as the helper takes to notice its socket closed (its exit can wait on audioserver). Descriptors
// 0 to 2 and `keep` (the socket) stay. Returns how many it closed; `list` gets their numbers (cut to size) for the log.
static bool keep_descriptors;                 // the host test runs main in a thread of its own process: it keeps what it holds
static unsigned close_inherited(int keep, char *list, size_t size)
{
  int fds[1024];
  unsigned n = 0, closed = 0;
  DIR *d = opendir("/proc/self/fd");
  if (d) {
    const int own = dirfd(d);
    for (struct dirent *e; (e = readdir(d)) && n < sizeof fds / sizeof *fds;) {
      int fd = atoi(e->d_name);
      if (e->d_name[0] == '.' || fd <= 2 || fd == keep || fd == own) continue;
      fds[n++] = fd;
    }
    closedir(d);
  } else {
    for (int fd = 3; fd < 1024 && n < sizeof fds / sizeof *fds; fd++)       // no /proc: every number there could be
      if (fd != keep && fcntl(fd, F_GETFD) >= 0) fds[n++] = fd;
  }
  size_t at = 0;
  if (size) list[0] = 0;
  for (unsigned i = 0; i < n; i++) {
    if (close(fds[i]) == 0) closed++;
    int w = size > at ? snprintf(list + at, size - at, "%s%d", at ? " " : "", fds[i]) : 0;
    if (w > 0) at += (size_t)w < size - at ? (size_t)w : size - at - 1;
  }
  return closed;
}

static unsigned env_ms(const char *name, unsigned fallback, unsigned low, unsigned high)
{
  const char *v = getenv(name);
  if (!v || !*v) return fallback;
  unsigned n = (unsigned)strtoul(v, NULL, 10);
  return n < low ? low : n > high ? high : n;
}

int main(int argc, char **argv)
{
  if (argc != 2) { fprintf(stderr, "usage: oneios-audio SOCKET_FD (started by xnuhost)\n"); return 2; }
  sock = atoi(argv[1]);
  setvbuf(stderr, NULL, _IOLBF, 0);
  if (!keep_descriptors) {
    char handed[96];
    const unsigned closed = close_inherited(sock, handed, sizeof handed);
    fprintf(stderr, "oneios-audio: closed %u inherited descriptor%s%s%s (kept 0, 1, 2 and the socket %d)\n", closed, closed == 1 ? "" : "s",
            closed ? ": " : "", handed, sock);
  }
  target_ms = env_ms("ONEIOS_AUDIO_TARGET_MS", 20, 5, 150);
  if (target_max_ms < target_ms) target_max_ms = target_ms;
  buffer_bursts = env_ms("ONEIOS_AUDIO_BURSTS", 2, 1, 8);
  linger_s = env_ms("ONEIOS_AUDIO_LINGER_S", 60, 0, 600);
  mic_ahead_s = env_ms("ASOFT_AUDIO_MIC_AHEAD_S", 15, 0, 600);
  mic_keep = env_ms("ASOFT_AUDIO_MIC_KEEP", 1, 0, 1) != 0;
  const char *level = getenv("ASOFT_AUDIO_MEDIA_VOLUME");
  media_want = !level || !*level || !strcmp(level, "follow") ? MEDIA_FOLLOW : !strcmp(level, "max") ? MEDIA_TOP : !strcmp(level, "keep") ? MEDIA_KEEP :
               (int)env_ms("ASOFT_AUDIO_MEDIA_VOLUME", 15, 0, 1000);
#ifdef __ANDROID__
  char steps[PROP_VALUE_MAX];
  if (__system_property_get("ro.config.media_vol_steps", steps) > 0 && atoi(steps) > 0 && atoi(steps) <= 1000) media_steps = atoi(steps);
#endif
  media_lookup();
  mmap_off();
  fprintf(stderr, "oneios-audio: ready: performance mode none, MMAP off, AAudio buffer %u bursts, ring %u ms, target %u ms (at most %u), linger %u s\n",
          buffer_bursts, FRAMES_MS(RING_FRAMES), target_ms, target_max_ms, linger_s);
  mic_up();
  static struct { struct au_header header; int16_t pcm[AU_MAX_FRAMES * 2]; } packet;
  for (;;) {
    struct pollfd wait = { .fd = sock, .events = POLLIN };
    if (poll(&wait, 1, 1000) == 0) {                       // a quiet second: close a stream that lingered long enough
      if (out_dir.stream && !guest_on && since(&idle_since) >= linger_s) {
        stop_dir(true);
        fprintf(stderr, "oneios-audio: speaker closed after %u s of silence\n", linger_s);
      }
      continue;
    }
    ssize_t got = recv(sock, &packet, sizeof packet, MSG_DONTWAIT);
    if (got < 0 && errno == EAGAIN) continue;
    if (got == 0) break;                                   // xnuhost closed its end (or exited)
    if (got < 0) { if (errno == EINTR) continue; break; }
    if ((size_t)got < sizeof packet.header) continue;
    bool output = packet.header.output;
    switch (packet.header.kind) {
    case AU_START: {
      int rc = start_dir(output, packet.header.value, packet.header.channels);
      if (rc) report(output, rc);
      break;
    }
    case AU_STOP:
      if (!output) mic_set(false, 0, 0);
      else if (linger_s) pause_output();
      else stop_dir(true);
      break;
    case AU_PCM: {
      unsigned frames = (unsigned)(((size_t)got - sizeof packet.header) / 4);
      if (frames > packet.header.value) frames = packet.header.value;
      if (output && out_dir.stream && frames) put_pcm(packet.pcm, frames);
      break;
    }
    case AU_VOLUME: {                                      // raw of steps: only what a range can hold
      const unsigned raw = packet.header.value & 0xffff, steps = packet.header.value >> 16;
      if (output && steps && raw <= steps) volume_changed(packet.header.value);
      break;
    }
    }
  }
  stop_dir(true);
  mic_down();
  media_restore();
  fprintf(stderr, "oneios-audio: socket closed: exit\n");
  return 0;
}
