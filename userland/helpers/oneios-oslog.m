// SPDX-License-Identifier: MIT
// oneios-oslog: streams iOS os_log entries to the host via /dev/oneios-oslog (or a file / stdout),
// formatted identically to `oneios-tool ioslog show -f text` so `oneios-tool ioslog
// health|keyboard|haptics` can parse the captured stream directly.
//
// Default mode polls `OSLogEventStore.localStore` + `OSLogEventStream` every 5 seconds (ZERO
// `diagnosticd` involvement, ~1-2% CPU, full `composedMessage` via OSLogEventSource's uuidtext+dsc
// tables). Starts with `activateStreamFromLastBoot` (skipping prior boots' `.tracev3` chunks),
// filters to `kern.bootsessionuuid` via `OSLogEventProxy.bootUUID` before any watermark check,
// deduplicates intra-boot events via monotonic `machContinuousTimestamp` (immune to early-boot
// pre-`timed` wall-clock jumps backwards), guards the fallback `(sec, usec)` watermark against
// implausible future timestamps (> now + 60 s), and resumes via `activateStreamFromPosition:` on
// subsequent polls. The old always-on `OSLogEventLiveStream` (`diagnosticd`) pumped ~3,500 XPC
// messages/s across two processes (~250% CPU on xnuhost, thermal `trapping`) and returned
// `composedMessage == nil`; it remains available only via explicit `--live` or boot-arg
// `oneios-oslog=live`.
//
// Uses LoggingSupport.framework via dlopen + runtime protocols (zero private SDK headers, links only Foundation).
//
//   oneios-oslog [-o PATH | --stdout] [--all] [--poll-sec N] [--live] [--predicate PRED]
//
// Boot-args (kern.bootargs):
//   oneios-oslog=0     exit 0 cleanly (opt-out)
//   oneios-oslog=all   include Info + Debug messages (stream flags 0x3; default 0x0 = Default+Error+Fault)
//   oneios-oslog=live  opt-in to OSLogEventLiveStream (diagnosticd) instead of localStore polling
//
// Environment:
//   ONEIOS_OSLOG_ALL=1          same as --all
//   ONEIOS_OSLOG_LIVE=1         same as --live
//   ONEIOS_OSLOG_POLL_SEC=N     poll interval in seconds (default 5, range 1..60)
//   ONEIOS_OSLOG_PREDICATE=...  same as --predicate

#import <Foundation/Foundation.h>
#import <objc/runtime.h>

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define LOGGING_SUPPORT_PATH "/System/Library/PrivateFrameworks/LoggingSupport.framework/LoggingSupport"
#define DEFAULT_OUTPUT_PATH "/dev/oneios-oslog"

// Keep each write() call <= 3800 bytes for the /dev/oneios-oslog bridge char device.
#define WRITE_BATCH_MAX 3800
#define WRITE_FLUSH_THRESHOLD 2048
#define WRITE_FLUSH_DELAY_NS (200LL * NSEC_PER_MSEC)
#define PREPARE_RETRY_NS (5LL * NSEC_PER_SEC)
#define DEFAULT_POLL_SEC 5
#define INITIAL_LOOKBACK_SEC 30.0
#define FUTURE_CLOCK_SLACK_SEC 60

// OSLogEventType values from LoggingSupport.
#define OSLOG_EVENT_ACTIVITY_CREATE 0x201UL
#define OSLOG_EVENT_ACTIVITY_TRANSITION 0x202UL
#define OSLOG_EVENT_TRACE 0x300UL
#define OSLOG_EVENT_LOG 0x400UL
#define OSLOG_EVENT_STATE 0x500UL
#define OSLOG_EVENT_SIGNPOST 0x600UL
#define OSLOG_EVENT_LOSS 0x700UL

// OSLogType values (os/log.h).
#define OSLOG_LEVEL_DEFAULT 0x00UL
#define OSLOG_LEVEL_INFO 0x01UL
#define OSLOG_LEVEL_DEBUG 0x02UL
#define OSLOG_LEVEL_ERROR 0x10UL
#define OSLOG_LEVEL_FAULT 0x11UL

@protocol OneiOSLogEventProxy <NSObject>
@optional
@property (nonatomic, readonly) NSUInteger type;
@property (nonatomic, readonly) NSUInteger logType;
@property (nonatomic, readonly) pid_t processIdentifier;
@property (nonatomic, readonly, nullable) NSString *process;
@property (nonatomic, readonly, nullable) NSString *processImagePath;
@property (nonatomic, readonly, nullable) NSString *subsystem;
@property (nonatomic, readonly, nullable) NSString *category;
@property (nonatomic, readonly, nullable) NSString *composedMessage;
@property (nonatomic, readonly, nullable) NSString *formatString;
@property (nonatomic, readonly, nullable) NSDate *date;
@property (nonatomic, readonly, nullable) struct timeval *unixDate;
@property (nonatomic, readonly, nullable) NSUUID *bootUUID;
@property (nonatomic, readonly) uint64_t machContinuousTimestamp;
@end

@protocol OneiOSLogEventStore <NSObject>
@optional
+ (nullable instancetype)localStore;
+ (nullable instancetype)localStoreAndReturnError:(NSError * _Nullable * _Nullable)error;
- (void)prepareWithCompletionHandler:(void (^)(id _Nullable source, NSError * _Nullable error))handler;
@end

@protocol OneiOSLogEventSource <NSObject>
@optional
@property (nonatomic, readonly, nullable) NSUUID *uniqueIdentifier;
@property (nonatomic, readonly, nullable) NSDate *newestDate;
@end

@protocol OneiOSLogEventStream <NSObject>
@optional
- (nullable instancetype)initWithSource:(id)source;
@property (nonatomic, assign) NSUInteger flags;
@property (nonatomic, copy, nullable) NSPredicate *filterPredicate;
- (void)setEventHandler:(void (^)(id<OneiOSLogEventProxy> event))handler;
- (void)setInvalidationHandler:(void (^)(NSUInteger reason, id _Nullable position))handler;
- (void)activateStreamFromDate:(NSDate *)date;
- (void)activateStreamFromPosition:(id)position;
- (void)activateStreamFromLastBoot;
- (void)invalidate;
@end

@protocol OneiOSLogEventLiveStore <NSObject>
+ (nullable instancetype)liveLocalStore;
- (void)prepareWithCompletionHandler:(void (^)(id _Nullable source, NSError * _Nullable error))handler;
@end

@protocol OneiOSLogEventLiveStream <NSObject>
@optional
- (nullable instancetype)initWithLiveSource:(id)source;
- (nullable instancetype)initWithLiveEventSource:(id)source;
@property (nonatomic, assign) NSUInteger flags;
@property (nonatomic, copy, nullable) NSPredicate *filterPredicate;
- (void)setEventHandler:(void (^)(id<OneiOSLogEventProxy> event))handler;
- (void)setInvalidationHandler:(void (^)(NSUInteger reason, id _Nullable position))handler;
- (void)activate;
- (void)invalidate;
@end

static pthread_mutex_t g_io_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_out_fd = -1;
static bool g_use_stdout = false;
static const char *g_out_path = DEFAULT_OUTPUT_PATH;
static char g_buf[WRITE_BATCH_MAX];
static size_t g_buf_len = 0;
static bool g_flush_armed = false;
static bool g_reopen_scheduled = false;
static int g_reopen_backoff_sec = 1;
static unsigned g_open_failures = 0;

static dispatch_queue_t g_ctrl_queue = nil;
static Class g_store_cls = Nil;
static Class g_stream_cls = Nil;
static id g_active_stream = nil;
static NSUInteger g_stream_flags = 0x0;
static bool g_opt_all = false;
static bool g_opt_live = false;
static int g_poll_sec = DEFAULT_POLL_SEC;
static NSPredicate *g_predicate = nil;
static unsigned g_prepare_failures = 0;
static unsigned g_invalidation_count = 0;
static unsigned g_write_failures = 0;
static bool g_logged_first_event = false;
static bool g_logged_first_line = false;
static bool g_logged_first_sweep = false;
static bool g_emitted_banner = false;
static NSUUID *g_boot_uuid = nil;
static bool g_seen_current_boot = false;
static bool g_have_mct_watermark = false;
static uint64_t g_committed_mct = 0;
static bool g_have_watermark = false;
static time_t g_last_sec = 0;
static suseconds_t g_last_usec = 0;
static time_t g_sweep_now_sec = 0;
static unsigned g_sweep_future_checks = 0;
static bool g_sweep_saw_mct = false;
static uint64_t g_sweep_max_mct = 0;
static bool g_sweep_saw_time = false;
static time_t g_sweep_max_sec = 0;
static suseconds_t g_sweep_max_usec = 0;
static uint64_t g_sweep_seen = 0;
static uint64_t g_sweep_skipped_boot = 0;
static uint64_t g_sweep_skipped_dup = 0;
static uint64_t g_sweep_emitted = 0;
static id g_last_position = nil;
static NSUUID *g_last_source_uuid = nil;
static volatile sig_atomic_t g_stopping = 0;

// OSLogEventProxy overrides -respondsToSelector: to return NO unconditionally in iOS 27
// LoggingSupport.framework; probe the runtime class method table directly once instead.
typedef struct {
  bool probed;
  bool type;
  bool logType;
  bool unixDate;
  bool date;
  bool bootUUID;
  bool machContinuousTimestamp;
  bool composedMessage;
  bool formatString;
  bool process;
  bool processImagePath;
  bool processIdentifier;
  bool subsystem;
  bool category;
} ProxyCaps;

static ProxyCaps g_proxy_caps = {0};

static void probe_proxy_caps(id event) {
  if (g_proxy_caps.probed || !event) return;
  Class cls = object_getClass(event);
  if (!cls) return;
  g_proxy_caps.type = class_respondsToSelector(cls, @selector(type));
  g_proxy_caps.logType = class_respondsToSelector(cls, @selector(logType));
  g_proxy_caps.unixDate = class_respondsToSelector(cls, @selector(unixDate));
  g_proxy_caps.date = class_respondsToSelector(cls, @selector(date));
  g_proxy_caps.bootUUID = class_respondsToSelector(cls, @selector(bootUUID));
  g_proxy_caps.machContinuousTimestamp = class_respondsToSelector(cls, @selector(machContinuousTimestamp));
  g_proxy_caps.composedMessage = class_respondsToSelector(cls, @selector(composedMessage));
  g_proxy_caps.formatString = class_respondsToSelector(cls, @selector(formatString));
  g_proxy_caps.process = class_respondsToSelector(cls, @selector(process));
  g_proxy_caps.processImagePath = class_respondsToSelector(cls, @selector(processImagePath));
  g_proxy_caps.processIdentifier = class_respondsToSelector(cls, @selector(processIdentifier));
  g_proxy_caps.subsystem = class_respondsToSelector(cls, @selector(subsystem));
  g_proxy_caps.category = class_respondsToSelector(cls, @selector(category));
  g_proxy_caps.probed = true;
}

static NSUUID *read_boot_session_uuid(void) {
  char buf[64];
  size_t len = sizeof(buf) - 1;
  if (sysctlbyname("kern.bootsessionuuid", buf, &len, NULL, 0) != 0 || len == 0) {
    return nil;
  }
  buf[len] = '\0';
  size_t slen = strlen(buf);
  while (slen > 0 && (buf[slen - 1] == '\n' || buf[slen - 1] == '\r' || buf[slen - 1] == ' ')) {
    buf[--slen] = '\0';
  }
  if (slen == 0) return nil;
  NSString *s = [NSString stringWithUTF8String:buf];
  if (!s) return nil;
  return [[NSUUID alloc] initWithUUIDString:s];
}

static void say(bool to_console, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void say(bool to_console, const char *fmt, ...) {
  char line[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof(line), fmt, ap);
  va_end(ap);
  fprintf(stderr, "%s\n", line);
  fflush(stderr);
  if (to_console) {
    int cfd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
    if (cfd >= 0) {
      size_t n = strlen(line);
      if (n + 1 < sizeof(line)) {
        line[n] = '\n';
        (void)write(cfd, line, n + 1);
      }
      close(cfd);
    }
  }
}

static void check_bootargs(bool *disabled, bool *enable_all, bool *enable_live) {
  char buf[1024];
  size_t len = sizeof(buf) - 1;
  if (sysctlbyname("kern.bootargs", buf, &len, NULL, 0) != 0) return;
  buf[len] = '\0';
  char *save = NULL;
  for (char *tok = strtok_r(buf, " \t\r\n", &save); tok != NULL;
       tok = strtok_r(NULL, " \t\r\n", &save)) {
    if (strcmp(tok, "oneios-oslog=0") == 0) {
      *disabled = true;
    } else if (strcmp(tok, "oneios-oslog=all") == 0) {
      *enable_all = true;
    } else if (strcmp(tok, "oneios-oslog=live") == 0) {
      *enable_live = true;
    }
  }
}

static int open_target_fd(const char *path) {
  if (strncmp(path, "/dev/", 5) == 0) {
    return open(path, O_WRONLY | O_CLOEXEC);
  }
  return open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
}

static int write_all_chunks(int fd, const char *data, size_t len) {
  size_t off = 0;
  while (off < len) {
    size_t chunk = len - off;
    if (chunk > WRITE_BATCH_MAX) chunk = WRITE_BATCH_MAX;
    ssize_t n = write(fd, data + off, chunk);
    if (n > 0) {
      off += (size_t)n;
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    return -1;
  }
  return 0;
}

static void schedule_reopen_locked(void);

static void attempt_reopen_on_ctrl(void) {
  if (g_stopping) return;
  pthread_mutex_lock(&g_io_lock);
  g_reopen_scheduled = false;
  if (g_out_fd >= 0 || g_use_stdout) {
    pthread_mutex_unlock(&g_io_lock);
    return;
  }
  int fd = open_target_fd(g_out_path);
  if (fd >= 0) {
    g_out_fd = fd;
    g_reopen_backoff_sec = 1;
    g_open_failures = 0;
    pthread_mutex_unlock(&g_io_lock);
    say(false, "oneios-oslog: reopened %s", g_out_path);
    return;
  }
  int err = errno;
  g_open_failures++;
  if (g_open_failures == 1 || (g_open_failures % 10) == 0) {
    say(false, "oneios-oslog: cannot open %s (%s); retrying in %ds",
        g_out_path, strerror(err), g_reopen_backoff_sec);
  }
  schedule_reopen_locked();
  pthread_mutex_unlock(&g_io_lock);
}

static void schedule_reopen_locked(void) {
  if (g_reopen_scheduled || g_use_stdout || g_stopping) return;
  g_reopen_scheduled = true;
  int delay = g_reopen_backoff_sec;
  if (g_reopen_backoff_sec < 5) {
    g_reopen_backoff_sec *= 2;
    if (g_reopen_backoff_sec > 5) g_reopen_backoff_sec = 5;
  }
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)delay * NSEC_PER_SEC),
                 g_ctrl_queue, ^{
                   attempt_reopen_on_ctrl();
                 });
}

static void handle_write_failure_locked(void) {
  int err = errno;
  g_buf_len = 0;
  if (g_use_stdout) {
    if (err == EPIPE) {
      g_stopping = 1;
      _exit(0);
    }
    return;
  }
  if (g_out_fd >= 0) {
    close(g_out_fd);
    g_out_fd = -1;
  }
  if (!g_stopping) {
    g_write_failures++;
    say(g_write_failures == 1 || (g_write_failures % 10) == 0,
        "oneios-oslog: write to %s failed (%s); reopening", g_out_path, strerror(err));
    schedule_reopen_locked();
  }
}

static void flush_locked(void) {
  if (g_buf_len == 0 || g_out_fd < 0) return;
  if (write_all_chunks(g_out_fd, g_buf, g_buf_len) != 0) {
    handle_write_failure_locked();
  } else {
    g_buf_len = 0;
  }
}

static void flush_timer_fired(void) {
  pthread_mutex_lock(&g_io_lock);
  g_flush_armed = false;
  flush_locked();
  pthread_mutex_unlock(&g_io_lock);
}

static void append_line(const char *line, size_t len, bool urgent) {
  if (len == 0) return;
  pthread_mutex_lock(&g_io_lock);
  if (g_out_fd < 0) {
    pthread_mutex_unlock(&g_io_lock);
    return;
  }
  if (len > WRITE_BATCH_MAX) {
    flush_locked();
    if (g_out_fd >= 0 && write_all_chunks(g_out_fd, line, len) != 0) {
      handle_write_failure_locked();
    }
    pthread_mutex_unlock(&g_io_lock);
    return;
  }
  if (g_buf_len + len > WRITE_BATCH_MAX) {
    flush_locked();
  }
  if (g_out_fd >= 0) {
    memcpy(g_buf + g_buf_len, line, len);
    g_buf_len += len;
    if (urgent || g_use_stdout || g_buf_len >= WRITE_FLUSH_THRESHOLD) {
      flush_locked();
    } else if (!g_flush_armed) {
      g_flush_armed = true;
      dispatch_after(dispatch_time(DISPATCH_TIME_NOW, WRITE_FLUSH_DELAY_NS),
                     g_ctrl_queue, ^{
                       flush_timer_fired();
                     });
    }
  }
  pthread_mutex_unlock(&g_io_lock);
}

static const char *event_level_name(NSUInteger event_type, NSUInteger log_type, bool *urgent) {
  *urgent = false;
  if (event_type == OSLOG_EVENT_LOG) {
    switch (log_type) {
      case OSLOG_LEVEL_DEFAULT: return "Default";
      case OSLOG_LEVEL_INFO:    return "Info";
      case OSLOG_LEVEL_DEBUG:   return "Debug";
      case OSLOG_LEVEL_ERROR:   *urgent = true; return "Error";
      case OSLOG_LEVEL_FAULT:   *urgent = true; return "Fault";
      default:                  return "Default";
    }
  }
  switch (event_type) {
    case OSLOG_EVENT_SIGNPOST:            return "Signpost";
    case OSLOG_EVENT_STATE:               return "State";
    case OSLOG_EVENT_ACTIVITY_CREATE:
    case OSLOG_EVENT_ACTIVITY_TRANSITION: return "Activity";
    case OSLOG_EVENT_TRACE:               return "Trace";
    case OSLOG_EVENT_LOSS:                *urgent = true; return "Loss";
    default:                              return "Default";
  }
}

static const char *basename_cstr(const char *s) {
  if (!s || !*s) return "?";
  const char *slash = strrchr(s, '/');
  return (slash && slash[1] != '\0') ? (slash + 1) : s;
}

static size_t sanitize_scope(char *dst, size_t cap, const char *src) {
  size_t out = 0;
  if (!src || cap == 0) return 0;
  for (const unsigned char *p = (const unsigned char *)src; *p && out + 1 < cap; p++) {
    unsigned char c = *p;
    if (c == '\r' || c == '\n' || c == '[' || c == ']' || c == '<' || c == '>') {
      dst[out++] = '_';
    } else {
      dst[out++] = (char)c;
    }
  }
  dst[out] = '\0';
  return out;
}

static size_t sanitize_process(char *dst, size_t cap, const char *src) {
  size_t out = 0;
  if (!src || !*src || cap < 2) {
    if (cap >= 2) { dst[0] = '?'; dst[1] = '\0'; return 1; }
    return 0;
  }
  for (const unsigned char *p = (const unsigned char *)src; *p && out + 1 < cap; p++) {
    unsigned char c = *p;
    if (c == '\r' || c == '\n' || c == '[') {
      dst[out++] = '_';
    } else {
      dst[out++] = (char)c;
    }
  }
  if (out == 0) {
    dst[out++] = '?';
  }
  dst[out] = '\0';
  return out;
}

static void emit_self_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void emit_self_line(const char *fmt, ...) {
  struct timeval tv = {0, 0};
  gettimeofday(&tv, NULL);
  struct tm tm_utc;
  if (gmtime_r(&tv.tv_sec, &tm_utc) == NULL) {
    memset(&tm_utc, 0, sizeof(tm_utc));
  }
  char msg[320];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof(msg), fmt, ap);
  va_end(ap);
  char line[512];
  int n = snprintf(line, sizeof(line),
                   "%04d-%02d-%02d %02d:%02d:%02d.%06ldZ oneios-oslog[%d] Default [com.oneios:oslog] %s\n",
                   tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
                   tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec, (long)tv.tv_usec,
                   (int)getpid(), msg);
  if (n > 0) {
    if ((size_t)n >= sizeof(line)) n = (int)(sizeof(line) - 1);
    append_line(line, (size_t)n, true);
  }
}

static void handle_event(id<OneiOSLogEventProxy> event) {
  @autoreleasepool {
    if (!event || g_stopping) return;

    probe_proxy_caps(event);
    g_sweep_seen++;

    // Filter out events from prior boots BEFORE inspecting or advancing any watermark,
    // so old .tracev3 chunks with future pre-timed timestamps cannot poison watermarks
    // or waste formatting CPU.
    if (!g_opt_live && g_boot_uuid != nil && g_proxy_caps.bootUUID) {
      id ev_boot = [event bootUUID];
      if (ev_boot != nil && [ev_boot isKindOfClass:[NSUUID class]]) {
        if (![ev_boot isEqual:g_boot_uuid]) {
          g_sweep_skipped_boot++;
          return;
        }
        g_seen_current_boot = true;
      }
    }

    // Deduplicate across localStore poll sweeps using monotonic machContinuousTimestamp
    // within the current boot (immune to wall-clock steps backwards when timed/NTP syncs
    // after early boot). Track per-sweep max and commit on sweep EOF so equal-tick events
    // inside one sweep are never dropped.
    bool have_mct = false;
    uint64_t ev_mct = 0;
    if (!g_opt_live && g_proxy_caps.machContinuousTimestamp) {
      ev_mct = [event machContinuousTimestamp];
      if (ev_mct != 0) {
        have_mct = true;
        if (g_have_mct_watermark && ev_mct <= g_committed_mct) {
          g_sweep_skipped_dup++;
          return;
        }
        if (!g_sweep_saw_mct || ev_mct > g_sweep_max_mct) {
          g_sweep_saw_mct = true;
          g_sweep_max_mct = ev_mct;
        }
      }
    }

    struct timeval tv = {0, 0};
    bool have_time = false;
    if (g_proxy_caps.unixDate) {
      struct timeval *u = [event unixDate];
      if (u != NULL) {
        tv = *u;
        have_time = true;
      }
    }
    if (!have_time && g_proxy_caps.date) {
      NSDate *d = [event date];
      if (d != nil) {
        double secs = [d timeIntervalSince1970];
        if (secs >= 0.0) {
          tv.tv_sec = (time_t)secs;
          tv.tv_usec = (suseconds_t)((secs - (double)tv.tv_sec) * 1000000.0);
          have_time = true;
        }
      }
    }
    if (!have_time) {
      gettimeofday(&tv, NULL);
    }
    if (tv.tv_usec < 0) tv.tv_usec = 0;
    if (tv.tv_usec > 999999) tv.tv_usec = 999999;

    // Track a guarded (sec, usec) wall-clock watermark (fallback dedup if machContinuousTimestamp
    // is unavailable, and used by the newestDate idle short-circuit). Reject implausible future
    // timestamps (> now + FUTURE_CLOCK_SLACK_SEC) so early-boot pre-NTP timestamps (~38h ahead)
    // can never poison g_last_sec and drop real live events.
    if (!g_opt_live && have_time) {
      bool plausible_time = (tv.tv_sec <= g_sweep_now_sec + FUTURE_CLOCK_SLACK_SEC);
      if (!plausible_time && (g_sweep_future_checks++ & 0x3ffU) == 0) {
        time_t cur_now = time(NULL);
        if (cur_now > g_sweep_now_sec) g_sweep_now_sec = cur_now;
        plausible_time = (tv.tv_sec <= g_sweep_now_sec + FUTURE_CLOCK_SLACK_SEC);
      }
      if (!have_mct && g_have_watermark && plausible_time &&
          (tv.tv_sec < g_last_sec || (tv.tv_sec == g_last_sec && tv.tv_usec <= g_last_usec))) {
        g_sweep_skipped_dup++;
        return;
      }
      if (plausible_time &&
          (!g_sweep_saw_time ||
           tv.tv_sec > g_sweep_max_sec ||
           (tv.tv_sec == g_sweep_max_sec && tv.tv_usec > g_sweep_max_usec))) {
        g_sweep_saw_time = true;
        g_sweep_max_sec = tv.tv_sec;
        g_sweep_max_usec = tv.tv_usec;
      }
    }

    NSUInteger ev_type = g_proxy_caps.type ? [event type] : OSLOG_EVENT_LOG;
    NSUInteger log_type = g_proxy_caps.logType ? [event logType] : OSLOG_LEVEL_DEFAULT;

    if (!g_opt_all && ev_type != OSLOG_EVENT_LOG && ev_type != OSLOG_EVENT_LOSS) {
      return;
    }

    if (!g_opt_all && ev_type == OSLOG_EVENT_LOG &&
        (log_type == OSLOG_LEVEL_INFO || log_type == OSLOG_LEVEL_DEBUG)) {
      return;
    }

    NSString *msg = g_proxy_caps.composedMessage ? [event composedMessage] : nil;
    if (!msg && g_proxy_caps.formatString) {
      msg = [event formatString];
    }

    if (!g_logged_first_event) {
      g_logged_first_event = true;
      say(true, "oneios-oslog: first event (type=0x%lx logType=0x%lx hasMsg=%d hasBoot=%d hasMct=%d mode=%s)",
          (unsigned long)ev_type, (unsigned long)log_type, msg != nil ? 1 : 0,
          g_proxy_caps.bootUUID ? 1 : 0, g_proxy_caps.machContinuousTimestamp ? 1 : 0,
          g_opt_live ? "live" : "store");
    }

    if (!msg) return;

    bool urgent = false;
    const char *level = event_level_name(ev_type, log_type, &urgent);

    struct tm tm_utc;
    if (gmtime_r(&tv.tv_sec, &tm_utc) == NULL) {
      memset(&tm_utc, 0, sizeof(tm_utc));
    }

    NSString *proc_ns = g_proxy_caps.process ? [event process] : nil;
    if (proc_ns.length == 0 && g_proxy_caps.processImagePath) {
      proc_ns = [event processImagePath];
    }
    char proc_buf[128];
    sanitize_process(proc_buf, sizeof(proc_buf), basename_cstr(proc_ns ? [proc_ns UTF8String] : NULL));

    pid_t pid = g_proxy_caps.processIdentifier ? [event processIdentifier] : 0;

    NSString *sub_ns = g_proxy_caps.subsystem ? [event subsystem] : nil;
    NSString *cat_ns = g_proxy_caps.category ? [event category] : nil;
    const char *sub_raw = (sub_ns && sub_ns.length > 0) ? [sub_ns UTF8String] : NULL;
    const char *cat_raw = (cat_ns && cat_ns.length > 0) ? [cat_ns UTF8String] : NULL;

    char head[512];
    int head_len = 0;
    if (sub_raw || cat_raw) {
      char sub_clean[160];
      char cat_clean[160];
      sanitize_scope(sub_clean, sizeof(sub_clean), sub_raw ? sub_raw : "");
      sanitize_scope(cat_clean, sizeof(cat_clean), cat_raw ? cat_raw : "");
      head_len = snprintf(head, sizeof(head),
                          "%04d-%02d-%02d %02d:%02d:%02d.%06ldZ %s[%d] %s [%s:%s] ",
                          tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
                          tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec, (long)tv.tv_usec,
                          proc_buf, (int)pid, level, sub_clean, cat_clean);
    } else {
      head_len = snprintf(head, sizeof(head),
                          "%04d-%02d-%02d %02d:%02d:%02d.%06ldZ %s[%d] %s ",
                          tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
                          tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec, (long)tv.tv_usec,
                          proc_buf, (int)pid, level);
    }
    if (head_len <= 0) return;
    if ((size_t)head_len >= sizeof(head)) head_len = (int)(sizeof(head) - 1);

    const char *msg_cstr = [msg UTF8String];
    if (!msg_cstr) msg_cstr = "";
    size_t msg_len = strlen(msg_cstr);
    // Cap absurdly huge single messages at 16 KiB so memory stays bounded.
    if (msg_len > 16384) msg_len = 16384;

    size_t total_cap = (size_t)head_len + msg_len + 1;
    char stack_line[4096];
    char *line = (total_cap <= sizeof(stack_line)) ? stack_line : (char *)malloc(total_cap);
    if (!line) return;

    memcpy(line, head, (size_t)head_len);
    size_t out_len = (size_t)head_len;
    for (size_t i = 0; i < msg_len; i++) {
      char c = msg_cstr[i];
      if (c == '\r') continue;
      if (c == '\n') c = ' ';
      line[out_len++] = c;
    }
    line[out_len++] = '\n';

    append_line(line, out_len, urgent || !g_logged_first_line);
    g_sweep_emitted++;
    if (!g_logged_first_line) {
      g_logged_first_line = true;
      say(true, "oneios-oslog: wrote first formatted os_log line (%zu bytes)", out_len);
    }
    if (line != stack_line) free(line);
  }
}

static void prepare_stream(void);

static void schedule_next_poll(int64_t delay_ns) {
  if (g_stopping) return;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delay_ns), g_ctrl_queue, ^{
    prepare_stream();
  });
}

// Default low-CPU mode: poll OSLogEventStore.localStore every g_poll_sec seconds (zero diagnosticd).
static void prepare_store_poll(void) {
  @autoreleasepool {
    @try {
      id<OneiOSLogEventStore> store = nil;
      if ([g_store_cls respondsToSelector:@selector(localStore)]) {
        store = [g_store_cls localStore];
      } else if ([g_store_cls respondsToSelector:@selector(localStoreAndReturnError:)]) {
        NSError *err = nil;
        store = [g_store_cls localStoreAndReturnError:&err];
      }
      if (!store) {
        g_prepare_failures++;
        if (g_prepare_failures == 1 || (g_prepare_failures % 10) == 0) {
          say(g_prepare_failures == 1,
              "oneios-oslog: OSLogEventStore.localStore returned nil; retrying in %ds", g_poll_sec);
        }
        schedule_next_poll((int64_t)g_poll_sec * NSEC_PER_SEC);
        return;
      }
      [store prepareWithCompletionHandler:^(id _Nullable source, NSError * _Nullable error) {
        dispatch_async(g_ctrl_queue, ^{
          if (g_stopping) return;
          @try {
            if (error || !source) {
              g_prepare_failures++;
              if (g_prepare_failures == 1 || (g_prepare_failures % 10) == 0) {
                const char *desc = error ? [[error localizedDescription] UTF8String] : "nil source";
                say(g_prepare_failures == 1,
                    "oneios-oslog: localStore prepare failed (%s); retrying in %ds",
                    desc ? desc : "unknown", g_poll_sec);
              }
              schedule_next_poll((int64_t)g_poll_sec * NSEC_PER_SEC);
              return;
            }
            g_prepare_failures = 0;
            g_sweep_now_sec = time(NULL);
            // If the system wall clock stepped backwards (e.g. timed/NTP sync after early boot),
            // clear any future-poisoned wall-clock watermark so newestDate cannot falsely
            // short-circuit live events.
            if (g_have_watermark && g_last_sec > g_sweep_now_sec + FUTURE_CLOCK_SLACK_SEC) {
              g_have_watermark = false;
              g_last_sec = 0;
              g_last_usec = 0;
            }
            id<OneiOSLogEventSource> ev_src = source;
            NSUUID *src_uuid = [ev_src respondsToSelector:@selector(uniqueIdentifier)]
                ? [ev_src uniqueIdentifier] : nil;
            // Skip stream creation/decompression when the local store has no events newer than
            // our last plausible wall-clock watermark (keeps idle CPU near 0%). When future-dated
            // chunks exist on disk (newestDate > now + slack), fall through to
            // activateStreamFromPosition: which seeks straight to EOF in O(1).
            if (g_have_watermark && g_seen_current_boot &&
                g_last_sec <= g_sweep_now_sec + FUTURE_CLOCK_SLACK_SEC &&
                [ev_src respondsToSelector:@selector(newestDate)]) {
              NSDate *newest = [ev_src newestDate];
              if (newest != nil) {
                double nsecs = [newest timeIntervalSince1970];
                double wsecs = (double)g_last_sec + (double)g_last_usec / 1000000.0;
                if (nsecs >= 0.0 &&
                    nsecs <= (double)(g_sweep_now_sec + FUTURE_CLOCK_SLACK_SEC) &&
                    nsecs <= wsecs) {
                  schedule_next_poll((int64_t)g_poll_sec * NSEC_PER_SEC);
                  return;
                }
              }
            }
            id<OneiOSLogEventStream> stream = nil;
            id alloc_stream = [g_stream_cls alloc];
            if ([alloc_stream respondsToSelector:@selector(initWithSource:)]) {
              stream = [alloc_stream initWithSource:source];
            } else {
              say(true, "oneios-oslog: OSLogEventStream lacks initWithSource:");
              schedule_next_poll(PREPARE_RETRY_NS);
              return;
            }
            if (!stream) {
              say(true, "oneios-oslog: initWithSource returned nil; retrying in %ds", g_poll_sec);
              schedule_next_poll((int64_t)g_poll_sec * NSEC_PER_SEC);
              return;
            }
            NSUInteger default_flags = [stream respondsToSelector:@selector(flags)] ? stream.flags : 0;
            if ([stream respondsToSelector:@selector(setFlags:)]) {
              if (g_opt_all) {
                stream.flags = default_flags | g_stream_flags;
              } else if (g_stream_flags != 0) {
                stream.flags = default_flags | g_stream_flags;
              }
            }
            if (g_predicate && [stream respondsToSelector:@selector(setFilterPredicate:)]) {
              stream.filterPredicate = g_predicate;
            }
            if (!g_emitted_banner) {
              g_emitted_banner = true;
              const char *boot_cstr = g_boot_uuid ? [[g_boot_uuid UUIDString] UTF8String] : "unknown";
              emit_self_line("store poller active (poll=%ds, default_flags=0x%lx, all=%d, boot=%s)",
                             g_poll_sec, (unsigned long)default_flags, g_opt_all ? 1 : 0,
                             boot_cstr ? boot_cstr : "unknown");
            }
            g_sweep_future_checks = 0;
            g_sweep_saw_mct = false;
            g_sweep_max_mct = 0;
            g_sweep_saw_time = false;
            g_sweep_max_sec = 0;
            g_sweep_max_usec = 0;
            g_sweep_seen = 0;
            g_sweep_skipped_boot = 0;
            g_sweep_skipped_dup = 0;
            g_sweep_emitted = 0;
            if ([stream respondsToSelector:@selector(setEventHandler:)]) {
              [stream setEventHandler:^(id<OneiOSLogEventProxy> event) {
                @try {
                  handle_event(event);
                } @catch (NSException *ex) {
                  const char *reason = [[ex reason] UTF8String];
                  say(false, "oneios-oslog: handle_event exception: %s", reason ? reason : "unknown");
                }
              }];
            }
            if ([stream respondsToSelector:@selector(setInvalidationHandler:)]) {
              [stream setInvalidationHandler:^(NSUInteger reason, id _Nullable position) {
                dispatch_async(g_ctrl_queue, ^{
                  if (g_sweep_saw_mct && (!g_have_mct_watermark || g_sweep_max_mct > g_committed_mct)) {
                    g_have_mct_watermark = true;
                    g_committed_mct = g_sweep_max_mct;
                  }
                  if (g_sweep_saw_time &&
                      (!g_have_watermark ||
                       g_sweep_max_sec > g_last_sec ||
                       (g_sweep_max_sec == g_last_sec && g_sweep_max_usec > g_last_usec))) {
                    g_have_watermark = true;
                    g_last_sec = g_sweep_max_sec;
                    g_last_usec = g_sweep_max_usec;
                  }
                  // Save exact EOF position (reason == 5) once we have matched the current boot
                  // (or confirmed bootUUID is absent). On idle sweeps (0 new events) that pass
                  // position == nil on reason == 5, preserve the existing g_last_position so
                  // subsequent 5s polls continue jumping straight to EOF in O(1).
                  bool boot_ready = (g_seen_current_boot || g_boot_uuid == nil ||
                                     (g_proxy_caps.probed && !g_proxy_caps.bootUUID));
                  if (reason == 5) {
                    if (position != nil && boot_ready) {
                      g_last_position = position;
                      g_last_source_uuid = src_uuid;
                    }
                  } else {
                    g_last_position = nil;
                    g_last_source_uuid = nil;
                  }
                  if (!g_logged_first_sweep) {
                    g_logged_first_sweep = true;
                    say(true, "oneios-oslog: first sweep done (reason=%lu hasPos=%d seen=%llu emit=%llu skipBoot=%llu skipDup=%llu mct=%d bootMatch=%d)",
                        (unsigned long)reason, g_last_position != nil ? 1 : 0,
                        (unsigned long long)g_sweep_seen, (unsigned long long)g_sweep_emitted,
                        (unsigned long long)g_sweep_skipped_boot, (unsigned long long)g_sweep_skipped_dup,
                        g_have_mct_watermark ? 1 : 0, g_seen_current_boot ? 1 : 0);
                  }
                  pthread_mutex_lock(&g_io_lock);
                  flush_locked();
                  pthread_mutex_unlock(&g_io_lock);
                  g_active_stream = nil;
                  if (!g_stopping) {
                    schedule_next_poll((int64_t)g_poll_sec * NSEC_PER_SEC);
                  }
                });
              }];
            }
            g_active_stream = stream;
            bool src_uuid_ok = (src_uuid == nil && g_last_source_uuid == nil) ||
                               (src_uuid != nil && g_last_source_uuid != nil &&
                                [src_uuid isEqual:g_last_source_uuid]);
            bool can_use_pos = (g_last_position != nil &&
                                src_uuid_ok &&
                                [stream respondsToSelector:@selector(activateStreamFromPosition:)]);
            if (can_use_pos) {
              [stream activateStreamFromPosition:g_last_position];
            } else if ([stream respondsToSelector:@selector(activateStreamFromLastBoot)]) {
              [stream activateStreamFromLastBoot];
            } else {
              NSDate *since = g_have_watermark
                  ? [NSDate dateWithTimeIntervalSince1970:(double)g_last_sec + (double)g_last_usec / 1000000.0]
                  : [NSDate dateWithTimeIntervalSinceNow:-INITIAL_LOOKBACK_SEC];
              if ([stream respondsToSelector:@selector(activateStreamFromDate:)]) {
                [stream activateStreamFromDate:since];
              } else {
                say(true, "oneios-oslog: OSLogEventStream lacks activateStreamFromLastBoot/activateStreamFromDate:");
                g_active_stream = nil;
                schedule_next_poll(PREPARE_RETRY_NS);
              }
            }
          } @catch (NSException *ex) {
            const char *name = [[ex name] UTF8String];
            const char *reason = [[ex reason] UTF8String];
            say(true, "oneios-oslog: store stream exception %s: %s; retrying in %ds",
                name ? name : "NSException", reason ? reason : "unknown", g_poll_sec);
            g_active_stream = nil;
            schedule_next_poll((int64_t)g_poll_sec * NSEC_PER_SEC);
          }
        });
      }];
    } @catch (NSException *ex) {
      const char *name = [[ex name] UTF8String];
      const char *reason = [[ex reason] UTF8String];
      say(true, "oneios-oslog: prepare_store_poll exception %s: %s; retrying in %ds",
          name ? name : "NSException", reason ? reason : "unknown", g_poll_sec);
      schedule_next_poll((int64_t)g_poll_sec * NSEC_PER_SEC);
    }
  }
}

// Opt-in live mode (--live / oneios-oslog=live): connects to diagnosticd via OSLogEventLiveStream.
static void prepare_live_stream(void) {
  @autoreleasepool {
    @try {
      id<OneiOSLogEventLiveStore> store = [g_store_cls liveLocalStore];
      if (!store) {
        g_prepare_failures++;
        if (g_prepare_failures == 1 || (g_prepare_failures % 10) == 0) {
          say(g_prepare_failures == 1,
              "oneios-oslog: liveLocalStore returned nil; retrying in 5s");
        }
        schedule_next_poll(PREPARE_RETRY_NS);
        return;
      }
      [store prepareWithCompletionHandler:^(id _Nullable source, NSError * _Nullable error) {
        dispatch_async(g_ctrl_queue, ^{
          if (g_stopping) return;
          @try {
            if (error || !source) {
              g_prepare_failures++;
              if (g_prepare_failures == 1 || (g_prepare_failures % 10) == 0) {
                const char *desc = error ? [[error localizedDescription] UTF8String] : "nil source";
                say(g_prepare_failures == 1,
                    "oneios-oslog: live prepare failed (%s); retrying in 5s",
                    desc ? desc : "unknown");
              }
              schedule_next_poll(PREPARE_RETRY_NS);
              return;
            }
            g_prepare_failures = 0;
            id<OneiOSLogEventLiveStream> stream = nil;
            id alloc_stream = [g_stream_cls alloc];
            if ([alloc_stream respondsToSelector:@selector(initWithLiveSource:)]) {
              stream = [alloc_stream initWithLiveSource:source];
            } else if ([alloc_stream respondsToSelector:@selector(initWithLiveEventSource:)]) {
              stream = [alloc_stream initWithLiveEventSource:source];
            } else {
              say(true, "oneios-oslog: OSLogEventLiveStream lacks initWithLiveSource:");
              schedule_next_poll(PREPARE_RETRY_NS);
              return;
            }
            if (!stream) {
              say(true, "oneios-oslog: initWithLiveSource returned nil; retrying in 5s");
              schedule_next_poll(PREPARE_RETRY_NS);
              return;
            }
            NSUInteger default_flags = [stream respondsToSelector:@selector(flags)] ? stream.flags : 0;
            if ([stream respondsToSelector:@selector(setFlags:)] && g_stream_flags != 0) {
              stream.flags = default_flags | g_stream_flags;
            }
            if (g_predicate && [stream respondsToSelector:@selector(setFilterPredicate:)]) {
              stream.filterPredicate = g_predicate;
            }
            if (!g_emitted_banner) {
              g_emitted_banner = true;
              emit_self_line("live stream activated (default_flags=0x%lx, all=%d)",
                             (unsigned long)default_flags, g_opt_all ? 1 : 0);
            }
            if ([stream respondsToSelector:@selector(setEventHandler:)]) {
              [stream setEventHandler:^(id<OneiOSLogEventProxy> event) {
                @try {
                  handle_event(event);
                } @catch (NSException *ex) {
                  const char *reason = [[ex reason] UTF8String];
                  say(false, "oneios-oslog: handle_event exception: %s", reason ? reason : "unknown");
                }
              }];
            }
            if ([stream respondsToSelector:@selector(setInvalidationHandler:)]) {
              [stream setInvalidationHandler:^(NSUInteger reason, id _Nullable position) {
                (void)position;
                dispatch_async(g_ctrl_queue, ^{
                  pthread_mutex_lock(&g_io_lock);
                  flush_locked();
                  pthread_mutex_unlock(&g_io_lock);
                  g_active_stream = nil;
                  if (!g_stopping) {
                    g_invalidation_count++;
                    say(g_invalidation_count == 1 || (g_invalidation_count % 10) == 0,
                        "oneios-oslog: live stream invalidated (reason=%lu, count=%u); re-preparing in 5s",
                        (unsigned long)reason, g_invalidation_count);
                    schedule_next_poll(PREPARE_RETRY_NS);
                  }
                });
              }];
            }
            g_active_stream = stream;
            [stream activate];
          } @catch (NSException *ex) {
            const char *name = [[ex name] UTF8String];
            const char *reason = [[ex reason] UTF8String];
            say(true, "oneios-oslog: live stream exception %s: %s; retrying in 5s",
                name ? name : "NSException", reason ? reason : "unknown");
            schedule_next_poll(PREPARE_RETRY_NS);
          }
        });
      }];
    } @catch (NSException *ex) {
      const char *name = [[ex name] UTF8String];
      const char *reason = [[ex reason] UTF8String];
      say(true, "oneios-oslog: prepare_live_stream exception %s: %s; retrying in 5s",
          name ? name : "NSException", reason ? reason : "unknown");
      schedule_next_poll(PREPARE_RETRY_NS);
    }
  }
}

static void prepare_stream(void) {
  if (g_stopping) return;
  if (g_opt_live) {
    prepare_live_stream();
  } else {
    prepare_store_poll();
  }
}

static void start_when_output_ready(void) {
  if (g_stopping) return;
  if (g_use_stdout) {
    pthread_mutex_lock(&g_io_lock);
    g_out_fd = STDOUT_FILENO;
    pthread_mutex_unlock(&g_io_lock);
    prepare_stream();
    return;
  }
  int fd = open_target_fd(g_out_path);
  if (fd >= 0) {
    pthread_mutex_lock(&g_io_lock);
    g_out_fd = fd;
    g_reopen_backoff_sec = 1;
    g_open_failures = 0;
    pthread_mutex_unlock(&g_io_lock);
    prepare_stream();
    return;
  }
  int err = errno;
  g_open_failures++;
  int delay = g_reopen_backoff_sec;
  if (g_reopen_backoff_sec < 5) {
    g_reopen_backoff_sec *= 2;
    if (g_reopen_backoff_sec > 5) g_reopen_backoff_sec = 5;
  }
  if (g_open_failures == 1 || (g_open_failures % 10) == 0) {
    say(false, "oneios-oslog: waiting for %s (%s); retrying in %ds",
        g_out_path, strerror(err), delay);
  }
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)delay * NSEC_PER_SEC),
                 g_ctrl_queue, ^{
                   start_when_output_ready();
                 });
}

static void usage(FILE *f) {
  fprintf(f, "usage: oneios-oslog [-o PATH | --stdout] [--all] [--poll-sec N] [--live] [--predicate PRED]\n");
}

int main(int argc, char **argv) {
  @autoreleasepool {
    bool opt_disabled = false;
    bool opt_all = false;
    bool opt_live = false;
    int poll_sec = DEFAULT_POLL_SEC;
    const char *pred_cstr = getenv("ONEIOS_OSLOG_PREDICATE");
    const char *env_all = getenv("ONEIOS_OSLOG_ALL");
    const char *env_live = getenv("ONEIOS_OSLOG_LIVE");
    const char *env_poll = getenv("ONEIOS_OSLOG_POLL_SEC");
    if (env_all && strcmp(env_all, "1") == 0) opt_all = true;
    if (env_live && strcmp(env_live, "1") == 0) opt_live = true;
    if (env_poll && *env_poll) {
      int v = atoi(env_poll);
      if (v >= 1 && v <= 60) poll_sec = v;
    }
    check_bootargs(&opt_disabled, &opt_all, &opt_live);

    for (int i = 1; i < argc; i++) {
      const char *arg = argv[i];
      if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
        usage(stdout);
        return 0;
      } else if (strcmp(arg, "--stdout") == 0) {
        g_use_stdout = true;
      } else if (strcmp(arg, "--all") == 0) {
        opt_all = true;
      } else if (strcmp(arg, "--live") == 0) {
        opt_live = true;
      } else if (strcmp(arg, "--poll-sec") == 0) {
        if (i + 1 >= argc) {
          usage(stderr);
          return 2;
        }
        int v = atoi(argv[++i]);
        if (v < 1 || v > 60) {
          fprintf(stderr, "oneios-oslog: --poll-sec must be 1..60\n");
          return 2;
        }
        poll_sec = v;
      } else if (strcmp(arg, "-o") == 0) {
        if (i + 1 >= argc) {
          usage(stderr);
          return 2;
        }
        g_out_path = argv[++i];
        g_use_stdout = false;
      } else if (strcmp(arg, "--predicate") == 0) {
        if (i + 1 >= argc) {
          usage(stderr);
          return 2;
        }
        pred_cstr = argv[++i];
      } else {
        fprintf(stderr, "oneios-oslog: unknown argument: %s\n", arg);
        usage(stderr);
        return 2;
      }
    }

    if (opt_disabled) {
      say(true, "oneios-oslog: disabled by boot-arg oneios-oslog=0");
      return 0;
    }

    g_opt_all = opt_all;
    g_opt_live = opt_live;
    g_poll_sec = poll_sec;
    g_stream_flags = opt_all ? 0x3UL : 0x0UL;
    g_boot_uuid = read_boot_session_uuid();

    if (pred_cstr && *pred_cstr) {
      NSString *pred_str = [NSString stringWithUTF8String:pred_cstr];
      if (pred_str) {
        @try {
          g_predicate = [NSPredicate predicateWithFormat:pred_str argumentArray:nil];
        } @catch (NSException *ex) {
          const char *reason = [[ex reason] UTF8String];
          say(true, "oneios-oslog: invalid predicate '%s': %s",
              pred_cstr, reason ? reason : "error");
          return 2;
        }
      }
    }

    void *handle = dlopen(LOGGING_SUPPORT_PATH, RTLD_NOW);
    if (!handle) {
      const char *dlerr = dlerror();
      say(true, "oneios-oslog: dlopen %s failed: %s", LOGGING_SUPPORT_PATH, dlerr ? dlerr : "unknown");
      return 1;
    }
    if (g_opt_live) {
      g_store_cls = NSClassFromString(@"OSLogEventLiveStore");
      g_stream_cls = NSClassFromString(@"OSLogEventLiveStream");
    } else {
      g_store_cls = NSClassFromString(@"OSLogEventStore");
      g_stream_cls = NSClassFromString(@"OSLogEventStream");
    }
    if (!g_store_cls || !g_stream_cls) {
      say(true, "oneios-oslog: LoggingSupport classes missing (mode=%s store=%p stream=%p)",
          g_opt_live ? "live" : "store",
          (__bridge void *)g_store_cls, (__bridge void *)g_stream_cls);
      return 1;
    }

    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, SIG_IGN);
    signal(SIGINT, SIG_IGN);

    g_ctrl_queue = dispatch_queue_create("com.oneios.oslog.ctrl", DISPATCH_QUEUE_SERIAL);

    void (^on_term)(void) = ^{
      if (g_stopping) return;
      g_stopping = 1;
      if (g_active_stream && [g_active_stream respondsToSelector:@selector(invalidate)]) {
        [g_active_stream invalidate];
      }
      g_active_stream = nil;
      pthread_mutex_lock(&g_io_lock);
      flush_locked();
      if (!g_use_stdout && g_out_fd >= 0) {
        close(g_out_fd);
        g_out_fd = -1;
      }
      pthread_mutex_unlock(&g_io_lock);
      exit(0);
    };

    static dispatch_source_t sig_term = nil;
    static dispatch_source_t sig_int = nil;
    sig_term = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, g_ctrl_queue);
    dispatch_source_set_event_handler(sig_term, on_term);
    dispatch_resume(sig_term);

    sig_int = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGINT, 0, g_ctrl_queue);
    dispatch_source_set_event_handler(sig_int, on_term);
    dispatch_resume(sig_int);

    if (g_opt_live) {
      say(true, "oneios-oslog: live diagnosticd stream -> %s (flags=0x%lx%s%s)",
          g_use_stdout ? "stdout" : g_out_path,
          (unsigned long)g_stream_flags,
          (pred_cstr && *pred_cstr) ? ", predicate=" : "",
          (pred_cstr && *pred_cstr) ? pred_cstr : "");
    } else {
      const char *boot_cstr = g_boot_uuid ? [[g_boot_uuid UUIDString] UTF8String] : "unknown";
      say(true, "oneios-oslog: polling local OSLogEventStore every %ds -> %s (flags=0x%lx, boot=%s%s%s)",
          g_poll_sec,
          g_use_stdout ? "stdout" : g_out_path,
          (unsigned long)g_stream_flags,
          boot_cstr ? boot_cstr : "unknown",
          (pred_cstr && *pred_cstr) ? ", predicate=" : "",
          (pred_cstr && *pred_cstr) ? pred_cstr : "");
    }

    dispatch_async(g_ctrl_queue, ^{
      start_when_output_ready();
    });
  }

  dispatch_main();
  return 0;
}
