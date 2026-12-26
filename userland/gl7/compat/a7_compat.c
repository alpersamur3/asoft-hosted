/*
 * What Mesa and the toolchain expect and iOS 7.1.2 does not export. Each function here is one the link against the
 * iOS 7 stubs refused; all are hidden.
 */
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/time.h>
#include <time.h>

#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/port.h>

/* IOKit's kIOMasterPortDefault under its iOS 15 name. */
const mach_port_t kIOMainPortDefault = 0;

/* ---- clock_gettime (iOS 10) --------------------------------------------------------------------------------- */

int
clock_gettime(clockid_t clock, struct timespec *ts)
{
    if (clock == CLOCK_REALTIME) {
        struct timeval tv;
        if (gettimeofday(&tv, NULL))
            return -1;
        ts->tv_sec = tv.tv_sec;
        ts->tv_nsec = tv.tv_usec * 1000;
        return 0;
    }
    if (clock == CLOCK_THREAD_CPUTIME_ID) {
        struct thread_basic_info info;
        mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
        mach_port_t thread = mach_thread_self();
        kern_return_t kr = thread_info(thread, THREAD_BASIC_INFO, (thread_info_t)&info, &count);
        mach_port_deallocate(mach_task_self(), thread);
        if (kr != KERN_SUCCESS) {
            errno = EINVAL;
            return -1;
        }
        ts->tv_sec = info.user_time.seconds + info.system_time.seconds;
        ts->tv_nsec = (info.user_time.microseconds + info.system_time.microseconds) * 1000L;
        if (ts->tv_nsec >= 1000000000L) {
            ts->tv_sec++;
            ts->tv_nsec -= 1000000000L;
        }
        return 0;
    }
    /* monotonic kinds: mach_absolute_time (stops while the machine sleeps) */
    static mach_timebase_info_data_t base;
    if (!base.denom)
        mach_timebase_info(&base);
    uint64_t ns = (uint64_t)((__uint128_t)mach_absolute_time() * base.numer / base.denom);
    ts->tv_sec = ns / 1000000000u;
    ts->tv_nsec = ns % 1000000000u;
    return 0;
}

/* ---- libdispatch (iOS 10) ------------------------------------------------------------------------------------ */

/* Mesa calls it on new sources only, which iOS 7 creates suspended: resume is what activate does to them. */
void
dispatch_activate(dispatch_object_t object)
{
    dispatch_resume(object);
}

/* ---- os_log (iOS 8): Turnip's virtio-gpu transport logs through it ------------------------------------------- */

struct os_log_s {
    char unused;
} _os_log_default;

void
_os_log_internal(void *dso, void *log, uint8_t type, const char *message, ...)
{
    /* errors of the GPU transport: with their numbers, to the console (iOS 7's syslog waits for syslogd) */
    char text[300], line[340];
    va_list ap;
    va_start(ap, message);
    vsnprintf(text, sizeof(text), message, ap);
    va_end(ap);
    int n = snprintf(line, sizeof(line), "a7gl os_log: %s\n", text);
    int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
    write(fd >= 0 ? fd : 2, line, n < (int)sizeof(line) ? n : (int)sizeof(line) - 1);
    if (fd >= 0) close(fd);
}

/* ---- memory streams (iOS 11) over BSD funopen --------------------------------------------------------------- */

struct memstream {
    char **out;
    size_t *out_size;
    char *data;
    size_t size, room, at;
    int growable;
};

static int
memstream_read(void *cookie, char *buffer, int n)
{
    struct memstream *m = cookie;
    size_t left = m->at < m->size ? m->size - m->at : 0;
    if ((size_t)n > left)
        n = (int)left;
    memcpy(buffer, m->data + m->at, n);
    m->at += n;
    return n;
}

static int
memstream_write(void *cookie, const char *buffer, int n)
{
    struct memstream *m = cookie;
    size_t end = m->at + n;
    if (m->growable) {
        if (end + 1 > m->room) {
            size_t room = m->room * 2 > end + 1 ? m->room * 2 : end + 64;
            char *data = realloc(m->data, room);
            if (!data) {
                errno = ENOMEM;
                return -1;
            }
            memset(data + m->room, 0, room - m->room);
            m->data = data;
            m->room = room;
        }
    } else if (end > m->room) {
        if (m->at >= m->room) {
            errno = ENOSPC;
            return -1;
        }
        n = (int)(m->room - m->at);
        end = m->room;
    }
    memcpy(m->data + m->at, buffer, n);
    m->at = end;
    if (end > m->size)
        m->size = end;
    if (m->growable) {
        m->data[m->size] = 0;
        *m->out = m->data;
        *m->out_size = m->size;
    }
    return n;
}

static fpos_t
memstream_seek(void *cookie, fpos_t offset, int whence)
{
    struct memstream *m = cookie;
    fpos_t at = whence == SEEK_SET ? offset : whence == SEEK_CUR ? (fpos_t)m->at + offset : (fpos_t)m->size + offset;
    if (at < 0 || (size_t)at > (m->growable ? (size_t)INT32_MAX : m->room)) {
        errno = EINVAL;
        return -1;
    }
    if (m->growable && (size_t)at + 1 > m->room) {
        char *data = realloc(m->data, at + 1);
        if (!data)
            return -1;
        memset(data + m->room, 0, at + 1 - m->room);
        m->data = data;
        m->room = at + 1;
        *m->out = data;
    }
    m->at = at;
    return at;
}

static int
memstream_close(void *cookie)
{
    free(cookie); /* a growable stream's buffer is the caller's */
    return 0;
}

FILE *
open_memstream(char **out, size_t *out_size)
{
    struct memstream *m = calloc(1, sizeof(*m));
    if (!m)
        return NULL;
    m->growable = 1;
    m->room = 64;
    m->data = calloc(1, m->room);
    m->out = out;
    m->out_size = out_size;
    *out = m->data;
    *out_size = 0;
    FILE *f = m->data ? funopen(m, NULL, memstream_write, memstream_seek, memstream_close) : NULL;
    if (!f) {
        free(m->data);
        free(m);
    }
    return f;
}

FILE *
fmemopen(void *buffer, size_t size, const char *mode)
{
    if (!buffer) {
        errno = EINVAL;
        return NULL;
    }
    struct memstream *m = calloc(1, sizeof(*m));
    if (!m)
        return NULL;
    m->data = buffer;
    m->room = size;
    m->size = mode[0] == 'w' ? 0 : size;
    int writable = mode[0] != 'r' || strchr(mode, '+');
    FILE *f = funopen(m, memstream_read, writable ? memstream_write : NULL, memstream_seek, memstream_close);
    if (!f)
        free(m);
    return f;
}

/* ---- emulated TLS (-femulated-tls): iOS 7 has no thread-local variables ------------------------------------- */

struct emutls_control {
    size_t size;
    size_t align;
    union {
        uintptr_t index;
        void *address;
    } object;
    void *value; /* initial image, or NULL for zeroes */
};

struct emutls_array {
    uintptr_t count;
    void *slot[];
};

static pthread_key_t emutls_key;
static pthread_once_t emutls_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t emutls_lock = PTHREAD_MUTEX_INITIALIZER;
static uintptr_t emutls_used;

static void
emutls_free(void *p)
{
    struct emutls_array *a = p;
    for (uintptr_t i = 0; i < a->count; i++)
        if (a->slot[i])
            free(((void **)a->slot[i])[-1]);
    free(a);
}

static void
emutls_setup(void)
{
    if (pthread_key_create(&emutls_key, emutls_free))
        abort();
}

__attribute__((visibility("hidden"))) void *
__emutls_get_address(struct emutls_control *c)
{
    uintptr_t index = __atomic_load_n(&c->object.index, __ATOMIC_ACQUIRE);
    if (!index) {
        pthread_once(&emutls_once, emutls_setup);
        pthread_mutex_lock(&emutls_lock);
        index = c->object.index;
        if (!index) {
            index = ++emutls_used;
            __atomic_store_n(&c->object.index, index, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&emutls_lock);
    }
    struct emutls_array *a = pthread_getspecific(emutls_key);
    uintptr_t have = a ? a->count : 0;
    if (index > have) {
        uintptr_t count = (index + 15) & ~(uintptr_t)15;
        a = realloc(a, sizeof(*a) + count * sizeof(void *));
        if (!a)
            abort();
        memset(a->slot + have, 0, (count - have) * sizeof(void *));
        a->count = count;
        pthread_setspecific(emutls_key, a);
    }
    void *object = a->slot[index - 1];
    if (!object) {
        size_t align = c->align < sizeof(void *) ? sizeof(void *) : c->align;
        char *raw = malloc(c->size + align - 1 + sizeof(void *));
        if (!raw)
            abort();
        object = (void *)(((uintptr_t)raw + sizeof(void *) + align - 1) & ~(uintptr_t)(align - 1));
        ((void **)object)[-1] = raw;
        if (c->value)
            memcpy(object, c->value, c->size);
        else
            memset(object, 0, c->size);
        a->slot[index - 1] = object;
    }
    return object;
}
