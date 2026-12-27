// SPDX-License-Identifier: MIT
// liboneios-display.so: the native half of OneiOSDisplay (java/OneiOSDisplay.java). It owns the
// socket, the mapped frame and the copy into the layer's buffers; the Java half owns the layers.
#define _GNU_SOURCE
#include "xhd.h"
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define FORMAT_BGRA_8888 5              // HAL_PIXEL_FORMAT_BGRA_8888: the guest's bytes as they are; not for surfaceflinger (xhd.h)
#define FORMAT_RGBX_8888 2
#define FORMAT_RGBA_8888 1

struct context { int fd; struct xhd_frame frame; int rotation; };

// SIGTERM, SIGINT and SIGHUP end the run loop through a pipe, so the Java half removes the layers.
static int signal_pipe[2] = { -1, -1 };
static volatile int stopping;
static void on_signal(int number)
{
  int saved = errno;
  char byte = (char)number;
  stopping = 1;
  if (signal_pipe[1] >= 0 && write(signal_pipe[1], &byte, 1) < 0) { }
  errno = saved;
}

JNIEXPORT jlong JNICALL Java_OneiOSDisplay_nOpen(JNIEnv *env, jclass type, jstring socket_path, jint wait_ms)
{
  (void)type;
  if (signal_pipe[0] < 0 && !pipe2(signal_pipe, O_CLOEXEC | O_NONBLOCK)) {
    struct sigaction action = { .sa_handler = on_signal, .sa_flags = SA_RESTART };
    sigemptyset(&action.sa_mask);
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGHUP, &action, NULL);
  }
  const char *path = (*env)->GetStringUTFChars(env, socket_path, NULL);
  if (!path) return 0;
  struct context *c = calloc(1, sizeof *c);
  int fd = c ? xhd_connect(path, wait_ms, &stopping) : -ENOMEM;
  if (fd < 0) fprintf(stderr, "oneios-display: %s: %s\n", path, stopping ? "stopped while waiting" : strerror(-fd));
  (*env)->ReleaseStringUTFChars(env, socket_path, path);
  if (fd < 0) { free(c); return 0; }
  c->fd = fd;
  c->frame.memfd = -1;
  return (jlong)(intptr_t)c;
}

// Reports the panel's mode, then takes xnuhost's hello. JNI_FALSE: no usable hello (nClose is still the caller's).
// monitor width 0: no monitor to report. panel width 0: the second display's socket (display2.sock), which takes no reports and sends no turn.
JNIEXPORT jboolean JNICALL Java_OneiOSDisplay_nHello(JNIEnv *env, jclass type, jlong handle, jint width, jint height, jint hz, jint monitor_width, jint monitor_height, jint monitor_hz)
{
  (void)env; (void)type;
  struct context *c = (struct context *)(intptr_t)handle;
  int error;
  if (width > 0) {
    error = xhd_send_panel(c->fd, (uint32_t)width, (uint32_t)height, (uint32_t)hz);
    if (error) fprintf(stderr, "oneios-display: the panel's mode could not be sent: %s\n", strerror(-error));
    if (monitor_width > 0 && (error = xhd_send_monitor(c->fd, (uint32_t)monitor_width, (uint32_t)monitor_height, (uint32_t)monitor_hz)))
      fprintf(stderr, "oneios-display: the monitor's mode could not be sent: %s\n", strerror(-error));
  }
  error = xhd_recv_hello(c->fd, &c->frame, 10000);
  if (error) fprintf(stderr, "oneios-display: no usable hello from xnuhost: %s\n", strerror(-error));
  if (!error && width > 0) c->rotation = xhd_take_turn(c->fd, 1000);
  return error ? JNI_FALSE : JNI_TRUE;
}

// On display2.sock: a monitor plugged in, in its mode ("XHDE"), or none any more (width 0: "XHDU"). xnuhost tells the guest.
JNIEXPORT jboolean JNICALL Java_OneiOSDisplay_nMonitor(JNIEnv *env, jclass type, jlong handle, jint width, jint height, jint hz)
{
  (void)env; (void)type;
  struct context *c = (struct context *)(intptr_t)handle;
  int error = width > 0 ? xhd_send_monitor(c->fd, (uint32_t)width, (uint32_t)height, (uint32_t)hz) : xhd_send_no_monitor(c->fd);
  if (error) fprintf(stderr, "asoft-display: the monitor's %s could not be sent: %s\n", width > 0 ? "arrival" : "removal", strerror(-error));
  return error ? JNI_FALSE : JNI_TRUE;
}

// After the hello: xnuhost's turn of the picture (xhd.h "XHDO", Surface.ROTATION_*), 0 when it sent none.
JNIEXPORT jint JNICALL Java_OneiOSDisplay_nRotation(JNIEnv *env, jclass type, jlong handle)
{
  (void)env; (void)type;
  return ((struct context *)(intptr_t)handle)->rotation;
}

JNIEXPORT jintArray JNICALL Java_OneiOSDisplay_nInfo(JNIEnv *env, jclass type, jlong handle)
{
  (void)type;
  struct context *c = (struct context *)(intptr_t)handle;
  jint values[4] = { (jint)c->frame.width, (jint)c->frame.height, (jint)c->frame.stride, (jint)c->frame.format };
  jintArray array = (*env)->NewIntArray(env, 4);
  if (array) (*env)->SetIntArrayRegion(env, array, 0, 4, values);
  return array;
}

JNIEXPORT jintArray JNICALL Java_OneiOSDisplay_nFit(JNIEnv *env, jclass type, jint sw, jint sh, jint dw, jint dh)
{
  (void)type;
  struct xhd_fit fit;
  xhd_fit((uint32_t)sw, (uint32_t)sh, (uint32_t)dw, (uint32_t)dh, &fit);
  jint values[4] = { (jint)fit.x, (jint)fit.y, (jint)fit.w, (jint)fit.h };
  jintArray array = (*env)->NewIntArray(env, 4);
  if (array) (*env)->SetIntArrayRegion(env, array, 0, 4, values);
  return array;
}

// Posts frames until the socket closes (0), a signal asks to stop (1) or xnuhost says a newer helper took over (2);
// negative on an error.
// Pacing: the next buffer is only handed out when surfaceflinger has taken the last one, so
// ANativeWindow_lock blocks to the panel's vsync, and every flush that came meanwhile is one post.
JNIEXPORT jint JNICALL Java_OneiOSDisplay_nRun(JNIEnv *env, jclass type, jlong handle, jobject surface, jint format)
{
  (void)type;
  struct context *c = (struct context *)(intptr_t)handle;
  const struct xhd_frame *f = &c->frame;
  ANativeWindow *window = ANativeWindow_fromSurface(env, surface);
  if (!window) { fprintf(stderr, "oneios-display: no native window for the layer\n"); return -1; }
  ANativeWindow_setBuffersGeometry(window, (int32_t)f->width, (int32_t)f->height, format);
  struct xhd_rect pending = { 0, 0, f->width, f->height };
  unsigned long frames = 0;
  bool other_tried = false;
  int result;
  for (;;) {
    struct pollfd fds[2] = { { c->fd, POLLIN, 0 }, { signal_pipe[0], POLLIN, 0 } };
    int ready = poll(fds, 2, pending.w ? 0 : -1);
    if (ready < 0 && errno != EINTR) { result = -3; break; }
    if (stopping || (ready > 0 && fds[1].revents)) { result = 1; break; }
    int drained = xhd_drain(c->fd, f, &pending);
    if (drained == XHD_DRAIN_LEAVE) { result = 2; break; }
    if (drained < 0) { result = 0; break; }
    if (!pending.w) continue;
    // The first posts fill whole buffers; after that the window copies back what the last frame
    // had and hands out the rectangle that has to be drawn (it may be larger than what was asked).
    ARect dirty = { (int32_t)pending.x, (int32_t)pending.y, (int32_t)(pending.x + pending.w), (int32_t)(pending.y + pending.h) };
    if (frames < 4) dirty = (ARect){ 0, 0, (int32_t)f->width, (int32_t)f->height };
    ANativeWindow_Buffer buffer;
    int error = ANativeWindow_lock(window, &buffer, &dirty);
    if (error) {
      if (frames == 0 && !other_tried) {                       // no buffers in this format here: the other byte order
        other_tried = true;
        int other = format == FORMAT_BGRA_8888 ? FORMAT_RGBX_8888 : FORMAT_BGRA_8888;
        fprintf(stderr, "oneios-display: no buffer in format %d (%d), using %d\n", format, error, other);
        format = other;
        ANativeWindow_setBuffersGeometry(window, (int32_t)f->width, (int32_t)f->height, format);
        continue;
      }
      fprintf(stderr, "oneios-display: the layer's buffer could not be locked (%d)\n", error);
      result = -2;
      break;
    }
    struct xhd_rect r = { 0, 0, 0, 0 };
    if (dirty.left < 0) dirty.left = 0;
    if (dirty.top < 0) dirty.top = 0;
    if (dirty.right > dirty.left && dirty.bottom > dirty.top) {
      r = (struct xhd_rect){ (uint32_t)dirty.left, (uint32_t)dirty.top, (uint32_t)(dirty.right - dirty.left), (uint32_t)(dirty.bottom - dirty.top) };
      uint32_t width = (uint32_t)buffer.width < f->width ? (uint32_t)buffer.width : f->width;
      uint32_t height = (uint32_t)buffer.height < f->height ? (uint32_t)buffer.height : f->height;
      if (buffer.width > 0 && buffer.height > 0 && buffer.stride >= buffer.width && xhd_rect_clip(&r, width, height))
        xhd_copy(buffer.bits, (size_t)buffer.stride * 4, f->pixels, f->stride, r, buffer.format != FORMAT_BGRA_8888);
    }
    ANativeWindow_unlockAndPost(window);
    if (frames++ == 0)
      fprintf(stderr, "oneios-display: first frame posted (%dx%d buffer, stride %d, format %d)\n", buffer.width, buffer.height, buffer.stride, buffer.format);
    pending = (struct xhd_rect){ 0, 0, 0, 0 };
  }
  ANativeWindow_release(window);
  fprintf(stderr, "oneios-display: %s after %lu frames\n", result == 0 ? "the socket closed" : result == 1 ? "asked to stop" : result == 2 ? "a newer helper took over" : "error", frames);
  return result;
}

// ---- the helper's own buffers ----------------------------------------------------------------------------------------
// Instead of copying the memfd's frame into the layer's buffer queue, the helper allocates RING_BUFFERS Android buffers,
// hands xnuhost their dma-bufs (xhd.h: buffer, ready), and shows whichever buffer xnuhost names (show) with
// ASurfaceTransaction_setBufferWithRelease; when surfaceflinger lets one go, it goes back to xnuhost with its release
// fence (release). xnuhost writes the guest's frame straight into the buffers, so the frame is copied once, not twice.
// Needs ASurfaceControl_fromJava (Android 14) and setBufferWithRelease (Android 16), looked up at run time.
#include <android/hardware_buffer.h>
#include <android/surface_control.h>
#include <dlfcn.h>
#include <pthread.h>
#include <sys/socket.h>
#include <time.h>

#define RING_BUFFERS 4
#define RING_UNSUPPORTED (-100)            // nRunRing: no ring here; the caller runs the copying loop

typedef struct { int version, numFds, numInts, data[]; } ring_native_handle;
typedef const ring_native_handle *(*ring_get_handle_fn)(const AHardwareBuffer *);
typedef ASurfaceControl *(*ring_from_java_fn)(JNIEnv *, jobject);
typedef void (*ring_set_release_fn)(ASurfaceTransaction *, ASurfaceControl *, AHardwareBuffer *, int, void *, void (*)(void *, int));

static pthread_mutex_t ring_lock = PTHREAD_MUTEX_INITIALIZER;
static int ring_fd = -1;                   // xnuhost's socket while the ring runs (release callbacks come on binder threads)
static unsigned long ring_released;

static void ring_release(void *context, int fence)
{
  uintptr_t v = (uintptr_t)context;
  struct xhd_message m = { { 'X', 'H', 'D', 'R' }, (uint32_t)(v & 0xff), (uint32_t)(v >> 8), fence >= 0, 0 };
  pthread_mutex_lock(&ring_lock);
  if (ring_fd >= 0) xhd_send_fd(ring_fd, &m, fence);
  ring_released++;
  pthread_mutex_unlock(&ring_lock);
  if (fence >= 0) close(fence);
}

static long long ring_now_ms(void)
{
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

JNIEXPORT jint JNICALL Java_OneiOSDisplay_nRunRing(JNIEnv *env, jclass type, jlong handle, jobject layer)
{
  (void)type;
  struct context *c = (struct context *)(intptr_t)handle;
  const struct xhd_frame *f = &c->frame;
  void *nw = dlopen("libnativewindow.so", RTLD_NOW);
  ring_get_handle_fn get_handle = nw ? (ring_get_handle_fn)dlsym(nw, "AHardwareBuffer_getNativeHandle") : NULL;
  ring_from_java_fn from_java = (ring_from_java_fn)dlsym(RTLD_DEFAULT, "ASurfaceControl_fromJava");
  ring_set_release_fn set_release = (ring_set_release_fn)dlsym(RTLD_DEFAULT, "ASurfaceTransaction_setBufferWithRelease");
  if (!get_handle || !from_java || !set_release) {
    fprintf(stderr, "oneios-display: own buffers: not on this Android (getNativeHandle %p, fromJava %p, setBufferWithRelease %p)\n",
            (void *)get_handle, (void *)from_java, (void *)set_release);
    return RING_UNSUPPORTED;
  }
  // The buffers: R,G,B,A, written by xnuhost's CPU in that order (XHD_BUFFER_RGBX), shown by the composer or composed by
  // surfaceflinger's RenderEngine; not B,G,R,A, which Android 16's first release cannot compose on a GLES RenderEngine (xhd.h).
  AHardwareBuffer *buffers[RING_BUFFERS] = { 0 };
  int result = RING_UNSUPPORTED;
  unsigned made = 0;
  const char *cpu = getenv("ASOFT_DISPLAY_CPU");    // experiments: "often" (cached), "rarely" (default)
  const uint64_t cpu_usage = cpu && !strcmp(cpu, "often") ? AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN : AHARDWAREBUFFER_USAGE_CPU_WRITE_RARELY;
  for (; made < RING_BUFFERS; made++) {
    AHardwareBuffer_Desc d = { .width = f->width, .height = f->height, .layers = 1, .format = FORMAT_RGBA_8888,
                               .usage = cpu_usage | AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE };
    int error = AHardwareBuffer_allocate(&d, &buffers[made]);
    if (error) { fprintf(stderr, "oneios-display: own buffers: allocation %u refused (%d)\n", made, error); break; }
    AHardwareBuffer_describe(buffers[made], &d);
    const ring_native_handle *h = get_handle(buffers[made]);
    off_t size = h && h->numFds > 0 ? lseek(h->data[0], 0, SEEK_END) : -1;
    if (!h || size < (off_t)((size_t)d.stride * 4 * d.height)) {
      fprintf(stderr, "oneios-display: own buffers: buffer %u has no dma-buf of its size (%d fds, %lld bytes)\n", made, h ? h->numFds : -1, (long long)size);
      AHardwareBuffer_release(buffers[made]);
      buffers[made] = NULL;
      break;
    }
    struct xhd_message b = { { 'X', 'H', 'D', 'B' }, made | XHD_BUFFER_RGBX, d.width, d.height, d.stride * 4 };
    if (xhd_send_fd(c->fd, &b, h->data[0])) { AHardwareBuffer_release(buffers[made]); buffers[made] = NULL; break; }
    if (made == 0) fprintf(stderr, "oneios-display: own buffers: %ux%u, stride %u, %lld bytes each, CPU writes %s\n", d.width, d.height, d.stride,
                           (long long)size, cpu_usage == AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN ? "often (cached)" : "rarely");
  }
  if (made >= 2) {
    struct xhd_message go = { { 'X', 'H', 'D', 'G' }, made, 0, 0, 0 }, answer;
    if (!xhd_send_fd(c->fd, &go, -1) && !xhd_wait_kind(c->fd, "XHDA", &answer, 3000) && answer.a == made) result = 0;
    else fprintf(stderr, "oneios-display: own buffers: xnuhost did not take them (an older xnuhost, or one without R,G,B,A buffers): copying from the memfd\n");
  }
  if (result == RING_UNSUPPORTED) {
    for (unsigned i = 0; i < made; i++) AHardwareBuffer_release(buffers[i]);
    return result;
  }
  ASurfaceControl *sc = from_java(env, layer);
  pthread_mutex_lock(&ring_lock);
  ring_fd = c->fd;
  ring_released = 0;
  pthread_mutex_unlock(&ring_lock);
  fprintf(stderr, "oneios-display: own buffers: %u, xnuhost writes the frames into them\n", made);
  unsigned long shown = 0, noted = 0;
  long long since = ring_now_ms();
  for (;;) {
    struct pollfd fds[2] = { { c->fd, POLLIN, 0 }, { signal_pipe[0], POLLIN, 0 } };
    int ready = poll(fds, 2, -1);
    if (ready < 0 && errno != EINTR) { result = -3; break; }
    if (stopping || (ready > 0 && fds[1].revents)) { result = 1; break; }
    struct xhd_message m;
    ssize_t n = recv(c->fd, &m, sizeof m, MSG_DONTWAIT);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
    if (n <= 0) { fprintf(stderr, "oneios-display: xnuhost closed the socket\n"); result = 0; break; }
    if (n == (ssize_t)sizeof m && !memcmp(m.magic, "XHDX", 4)) { result = 2; break; }       // a newer helper took over
    if (n != (ssize_t)sizeof m || memcmp(m.magic, "XHDS", 4) || m.a >= made) continue;          // flushes: the memfd's, not shown now
    ASurfaceTransaction *t = ASurfaceTransaction_create();
    set_release(t, sc, buffers[m.a], -1, (void *)(uintptr_t)(m.a | (uintptr_t)m.b << 8), ring_release);
    ASurfaceTransaction_apply(t);
    ASurfaceTransaction_delete(t);
    if (shown++ == 0) fprintf(stderr, "oneios-display: first frame shown from its own buffer %u\n", m.a);
    long long now = ring_now_ms();
    if (now - since >= 10000) {
      pthread_mutex_lock(&ring_lock);
      unsigned long back = ring_released;
      pthread_mutex_unlock(&ring_lock);
      fprintf(stderr, "oneios-display: %lld s: shown %lu, back %lu\n", (now - since) / 1000, shown - noted, back);
      noted = shown;
      since = now;
    }
  }
  pthread_mutex_lock(&ring_lock);
  ring_fd = -1;                                 // late release callbacks (the layer's removal) send nothing
  pthread_mutex_unlock(&ring_lock);
  ASurfaceControl_release(sc);
  for (unsigned i = 0; i < made; i++) AHardwareBuffer_release(buffers[i]);     // the transactions hold their own references
  fprintf(stderr, "oneios-display: %s after %lu frames in its own buffers\n", result == 0 ? "the socket closed" : result == 1 ? "asked to stop" : result == 2 ? "a newer helper took over" : "error", shown);
  return result;
}

// The screen keyboard's socket (<session>/osk.sock, opened with nOpen): one message into `into` and its length; 0 when xnuhost
// closed it, -1 on a stop or an error. One thread reads it.
JNIEXPORT jint JNICALL Java_OneiOSDisplay_nText(JNIEnv *env, jclass type, jlong handle, jbyteArray into)
{
  (void)type;
  struct context *c = (struct context *)(intptr_t)handle;
  static char message[65536];
  for (;;) {
    struct pollfd fds[2] = { { c->fd, POLLIN, 0 }, { signal_pipe[0], POLLIN, 0 } };
    if (poll(fds, 2, -1) < 0) { if (errno == EINTR) continue; return -1; }
    if (stopping || fds[1].revents) return -1;
    ssize_t n = recv(c->fd, message, sizeof message, MSG_DONTWAIT);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
    if (n <= 0) return n == 0 ? 0 : -1;
    if (n > (*env)->GetArrayLength(env, into)) continue;
    (*env)->SetByteArrayRegion(env, into, 0, (jsize)n, (const jbyte *)message);
    return (jint)n;
  }
}

JNIEXPORT void JNICALL Java_OneiOSDisplay_nShutdown(JNIEnv *env, jclass type, jlong handle)
{
  (void)env; (void)type;
  shutdown(((struct context *)(intptr_t)handle)->fd, SHUT_RDWR);
}

JNIEXPORT void JNICALL Java_OneiOSDisplay_nClose(JNIEnv *env, jclass type, jlong handle)
{
  (void)env; (void)type;
  struct context *c = (struct context *)(intptr_t)handle;
  if (!c) return;
  close(c->fd);
  xhd_frame_close(&c->frame);
  free(c);
}
