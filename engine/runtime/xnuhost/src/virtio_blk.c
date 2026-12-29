// SPDX-License-Identifier: MIT
// virtio-blk device (VirtIO 1.2, 5.2) over blk.c. A read-only disk offers VIRTIO_BLK_F_RO, which
// NativeVirtioBlock requires of the verified images. The writable disk offers VIRTIO_BLK_F_DISCARD: a guest driver
// that takes it sends the ranges the file system freed, and blk.c gives their blocks back to the host.
#include "xnuhost.h"
#include <stdlib.h>
#include <string.h>

#define F_RO (1ull << 5)
#define F_BLK_SIZE (1ull << 6)
#define F_FLUSH (1ull << 9)
#define F_DISCARD (1ull << 13)
#define DISCARD_MAX_SECTORS (1u << 21)        // 1 GiB a range; a longer one is the guest's to cut
#define DISCARD_MAX_SEG 64u                   // ranges in one request
#define DISCARD_ALIGN_SECTORS 8u              // 4096 bytes: what a hole is made of
enum { T_IN = 0, T_OUT = 1, T_FLUSH = 4, T_GET_ID = 8, T_DISCARD = 11 };
enum { S_OK = 0, S_IOERR = 1, S_UNSUPP = 2 };

static int64_t blk_handle(xh_virtio *dev, unsigned queue, uint16_t head, xh_viov *iov, unsigned n)
{
  (void)queue; (void)head;
  xh_blk *disk = xh_virtio_opaque(dev);
  struct { uint32_t type, reserved; uint64_t sector; } req;
  // header (readable, 16 bytes), data parts, status (writable, 1 byte, last)
  if (n < 2 || iov[0].writable || iov[0].length != sizeof req || !iov[n - 1].writable || iov[n - 1].length < 1) return 0;
  memcpy(&req, iov[0].data, sizeof req);
  uint8_t status = S_OK;
  uint64_t offset = req.sector * 512, written = 0;
  unsigned ranges = 0;
  if (req.sector > UINT64_MAX / 512) status = S_IOERR;
  for (unsigned i = 1; i + 1 < n && status == S_OK; i++) {
    switch (req.type) {
    case T_IN:
      if (!iov[i].writable || xh_blk_read(disk, offset, iov[i].data, iov[i].length)) status = S_IOERR;
      else written += iov[i].length;
      break;
    case T_OUT:
      if (iov[i].writable || xh_blk_write(disk, offset, iov[i].data, iov[i].length)) status = S_IOERR;
      break;
    case T_GET_ID:
      if (iov[i].writable && iov[i].length >= 20) { memset(iov[i].data, 0, 20); memcpy(iov[i].data, "oneios-xnuhost", 14); written += 20; }
      break;
    case T_DISCARD: {
      // The data is ranges of 16 bytes: sector, sectors, flags (5.2.6). Only a writable disk offered the feature;
      // a flag (unmap is write-zeroes' own) is "unsupported", a range outside the disk or over the limits an error.
      struct { uint64_t sector; uint32_t sectors, flags; } range;
      if (!xh_blk_writable(disk)) { status = S_UNSUPP; break; }
      if (iov[i].writable || !iov[i].length || iov[i].length % sizeof range) { status = S_IOERR; break; }
      for (uint32_t at = 0; at < iov[i].length && status == S_OK; at += sizeof range) {
        memcpy(&range, iov[i].data + at, sizeof range);
        if (range.flags) status = S_UNSUPP;
        else if (++ranges > DISCARD_MAX_SEG || range.sectors > DISCARD_MAX_SECTORS || range.sector > UINT64_MAX / 512
                 || xh_blk_discard(disk, range.sector * 512, (uint64_t)range.sectors * 512)) status = S_IOERR;
      }
      break;
    }
    default: status = S_UNSUPP;
    }
    offset += iov[i].length;
  }
  if (req.type == T_FLUSH) status = xh_blk_flush(disk) ? S_IOERR : S_OK;
  else if (req.type == T_DISCARD) { if (status == S_OK && !ranges) status = xh_blk_writable(disk) ? S_IOERR : S_UNSUPP; }
  else if (req.type != T_IN && req.type != T_OUT && req.type != T_GET_ID) status = S_UNSUPP;
  // Debugging: XNUHOST_BLKLOG=1 logs every request (which disk, what, where, how it ended).
  static int trace = -1;
  if (trace < 0) trace = getenv("XNUHOST_BLKLOG") != NULL;
  if (trace) LOGI("blk %p: type %u sector %llu, %u parts, %llu bytes, status %u", (void *)disk, req.type, (unsigned long long)req.sector, n - 2, (unsigned long long)(offset - req.sector * 512), status);
  iov[n - 1].data[0] = status;
  return (int64_t)written + 1;
}

static uint32_t blk_config(xh_virtio *dev, uint32_t offset, unsigned size)
{
  // 5.2.4: capacity 0, size_max 8, seg_max 12, geometry 16, blk_size 20, topology 24, writeback 32, num_queues 34,
  // max_discard_sectors 36, max_discard_seg 40, discard_sector_alignment 44, then write-zeroes (not offered).
  struct { uint64_t capacity; uint32_t size_max, seg_max; uint8_t geometry[4]; uint32_t blk_size; uint8_t topology[8];
           uint8_t writeback, unused0; uint16_t num_queues; uint32_t max_discard_sectors, max_discard_seg, discard_sector_alignment;
           uint8_t rest[16]; } c;
  _Static_assert(sizeof c == 64 && __builtin_offsetof(__typeof__(c), max_discard_sectors) == 36, "virtio-blk config layout");
  memset(&c, 0, sizeof c);
  c.capacity = xh_blk_bytes(xh_virtio_opaque(dev)) / 512;
  c.seg_max = 62;
  c.blk_size = 512;
  if (xh_blk_writable(xh_virtio_opaque(dev))) {
    c.max_discard_sectors = DISCARD_MAX_SECTORS;
    c.max_discard_seg = DISCARD_MAX_SEG;
    c.discard_sector_alignment = DISCARD_ALIGN_SECTORS;
  }
  uint32_t v = 0;
  if (offset < sizeof c && size <= sizeof c - offset) memcpy(&v, (uint8_t *)&c + offset, size < 4 ? size : 4);
  return v;
}

static const xh_virtio_ops blk_ro = { .device_id = 2, .features = F_RO | F_BLK_SIZE | F_FLUSH, .nqueues = 1, .handle = blk_handle, .config_read = blk_config };
static const xh_virtio_ops blk_rw = { .device_id = 2, .features = F_BLK_SIZE | F_FLUSH | F_DISCARD, .nqueues = 1, .handle = blk_handle, .config_read = blk_config };

xh_virtio *xh_virtio_blk_create(uint64_t base, unsigned spi, xh_blk *disk)
{
  return xh_virtio_create(base, spi, xh_blk_writable(disk) ? &blk_rw : &blk_ro, disk, "virtio-blk");
}
