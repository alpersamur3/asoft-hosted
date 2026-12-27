// SPDX-License-Identifier: MIT
// The display helper's portable core: xnuhost's display.sock protocol (runtime/xnuhost/src/display.c,
// docs/booter.md 2.8), the letterbox fit, and the row copy. No Android here, so the host tests run it.
#ifndef ONEIOS_XHD_H
#define ONEIOS_XHD_H
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define XHD_FORMAT_BGRX 1u            // bytes B,G,R,X
#define XHD_MAX_SIDE 16384u

// One SOCK_SEQPACKET message, little-endian:
//   hello  { "XHD1", width, height, stride, format } + the frame memfd (SCM_RIGHTS)
//   flush  { "XHDF", x, y, w, h }
//   leave  { "XHDX", 0, 0, 0, 0 }     a newer helper connected: this socket is closed next, and this helper must not connect again
// and from the helper, straight after connecting (xnuhost waits for it before it sizes the frame in a session):
//   panel  { "XHDP", width, height, hz, 0 }
//   monitor { "XHDE", width, height, hz, 0 }  only with a monitor on the USB-C port, right behind the panel's: the second display
//          (a frame of its own, served on display2.sock in the same hello and flush messages) then has its mode and starts connected
// and on display2.sock, whenever a monitor is plugged in or pulled (the guest hears it as a hot plug):
//   monitor { "XHDE", width, height, hz, 0 }  one is connected, in that mode
//   none    { "XHDU", 0, 0, 0, 0 }            none is
// The helper's own buffers (xnuhost's display.c, "the helper's buffers"): after the hello the helper may send
//   buffer  { "XHDB", index, width, height, stride in bytes } + the buffer's dma-buf     (index < 4, the frame's size)
//           index | XHD_BUFFER_RGBX: the buffer is R,G,B,A in memory and xnuhost writes the frames in that order; an
//           xnuhost from before it refuses such an index (the ready is answered 0), and the helper copies from the memfd
//   ready   { "XHDG", count, 0, 0, 0 }
// and xnuhost answers { "XHDA", count (0: refused), 0, 0, 0 }; then it writes whole frames into them and says
//   show    { "XHDS", index, sequence, 0, 0 }
// and the helper gives each back once surfaceflinger no longer reads it:
//   release { "XHDR", index, sequence, 1 with a fence, 0 } + the release fence (SCM_RIGHTS)
// With asoft-pacing on xnuhost, after its answer, asks the helper for the panel's vsync times and the helper sends them:
//   want    { "XHDW", interval in ms (100), the panel's hz, 0, 0 }     (the helper may vote that rate for its layer)
//   vsync   { "XHDV", low, high of a panel present time in CLOCK_MONOTONIC ns, 0, 0 }     (Choreographer's expected present time)
// A helper that does not know XHDW ignores it; an xnuhost without pacing never sends it.
// With rotate= in xnuhost's settings, straight after the hello and before any flush:
//   turn    { "XHDO", rotation (Surface.ROTATION_*: 1, 2, 3), 0, 0, 0 }   the frame lies turned on the panel
struct xhd_message { char magic[4]; uint32_t a, b, c, d; };
// Android 16's first release (Skia's AHardwareBufferUtils of android16-release) gives a B,G,R,A buffer the colour type
// kBGRA_8888, which its GLES RenderEngine cannot wrap (GrGLCaps: RGBA8 has no BGRA colour type on GLES): surfaceflinger
// aborts whenever it composes such a layer on the GPU (asoft-ios-android #979). The helpers' buffers are R,G,B,A/X for that.
#define XHD_BUFFER_RGBX (1u << 16)            // = xnuhost.h's XH_BUFFER_RGBX

struct xhd_rect { uint32_t x, y, w, h; };            // w == 0: empty

struct xhd_frame {
  uint32_t width, height, stride, format;
  int memfd;
  const uint8_t *pixels;                              // read-only map of the memfd
  size_t bytes;
};

// The session's folder is writable by the guest, so nothing from the socket is trusted:
// 0 when the hello describes a frame that fits in memfd_size bytes, else -EPROTO/-EINVAL.
int xhd_check_hello(const struct xhd_message *m, size_t length, off_t memfd_size);
// Connect to the socket at path, waiting up to wait_ms for it to appear; *stop != 0 ends the wait.
// Refuses anything that is not a socket (a link included). Returns the fd or -errno.
int xhd_connect(const char *path, int wait_ms, const volatile int *stop);
// Tell xnuhost the panel's mode. 0 or -errno.
int xhd_send_panel(int fd, uint32_t width, uint32_t height, uint32_t hz);
// Tell xnuhost a monitor is on the USB-C port, in the mode it runs in (after the panel's). 0 or -errno.
int xhd_send_monitor(int fd, uint32_t width, uint32_t height, uint32_t hz);
// Tell xnuhost (on display2.sock) that no monitor is connected any more. 0 or -errno.
int xhd_send_no_monitor(int fd);
// Receive the hello and map the frame. 0 or -errno.
int xhd_recv_hello(int fd, struct xhd_frame *frame, int timeout_ms);
void xhd_frame_close(struct xhd_frame *frame);
// A message with a descriptor (fd < 0: none). 0 or -errno.
int xhd_send_fd(int sock, const struct xhd_message *m, int fd);
// Wait up to timeout_ms for a message of this kind, skipping others (flushes). 0, -ETIMEDOUT, or -errno.
int xhd_wait_kind(int sock, const char magic[4], struct xhd_message *m, int timeout_ms);
// Read every pending flush without blocking, adding each (clipped to the frame) to *damage.
// 0 the socket is open, XHD_DRAIN_CLOSED it closed, XHD_DRAIN_LEAVE xnuhost sent a leave (XHDX: a newer helper took over;
// the socket closes after it, and a leave in the same drain as the close wins).
#define XHD_DRAIN_CLOSED (-1)
#define XHD_DRAIN_LEAVE (-2)
int xhd_drain(int fd, const struct xhd_frame *frame, struct xhd_rect *damage);
// After the hello: wait up to timeout_ms for the next message; a turn is taken (its rotation, 1..3), anything else is
// left on the socket. 0 = no turn.
int xhd_take_turn(int sock, int timeout_ms);

int xhd_rect_clip(struct xhd_rect *r, uint32_t width, uint32_t height);   // 0 when nothing is left
void xhd_rect_union(struct xhd_rect *into, const struct xhd_rect *r);

// The largest rectangle with the source's aspect inside dw x dh, centred.
struct xhd_fit { uint32_t x, y, w, h; };
void xhd_fit(uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh, struct xhd_fit *fit);

// Copy rectangle r of a B,G,R,X frame into a buffer of the same size. swap: the buffer is R,G,B,X
// (alpha written as 0xff); else the bytes are copied as they are.
void xhd_copy(uint8_t *dst, size_t dst_stride, const uint8_t *src, size_t src_stride, struct xhd_rect r, int swap);

// The serving side (xnuhost's), for displayctl and the tests.
int xhd_listen(const char *path);                                        // fd or -errno
int xhd_send_hello(int fd, uint32_t width, uint32_t height, uint32_t stride, int memfd);
int xhd_send_flush(int fd, uint32_t x, uint32_t y, uint32_t w, uint32_t h);
int xhd_memfd(const char *name, size_t bytes);                           // fd or -errno
#endif
