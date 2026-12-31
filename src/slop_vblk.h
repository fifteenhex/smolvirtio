// SPDX-License-Identifier: GPL-3.0-or-later
/* slop_vblk.h - the host end of virtio-blk, over a file descriptor.
 *
 * The guest's disk is a file (or a block device) on the host; this walks
 * the request queue and does preads and pwrites against it. Like the
 * other devices it knows nothing about the transport or how guest memory
 * is reached -- the caller presents it on its transport and hands over
 * the queue.
 *
 * WHAT IS OFFERED
 *
 *   VIRTIO_BLK_F_FLUSH   so a guest's fsync means fdatasync here
 *   VIRTIO_BLK_F_RO      when opened read-only
 *   VIRTIO_BLK_F_SEG_MAX / SIZE_MAX, bounding one request's buffers --
 *                        every byte of a request is copied through the
 *                        caller's accessors, so over a slow window a 1 MiB
 *                        request is a 1 MiB staging buffer and seconds of
 *                        programmed I/O
 *
 * and nothing else: no discard, no write-zeroes, no multiqueue. One
 * request queue (queue 0).
 *
 * The status byte is the LAST byte of the request's writable half, by
 * the spec, whatever the request was -- so every reply is written as the
 * whole writable half, data (if any) then status, and a request that
 * fails still gets a status where the guest will look for it.
 */
#ifndef SMOLVIRTIO_VBLK_H
#define SMOLVIRTIO_VBLK_H

#include <stdint.h>
#include "slop_virtq.h"
#include "slop_vtransport.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SLOP_VIRTIO_ID_BLOCK 2

typedef struct slop_vblk slop_vblk_t;

/* `fd` is the backing store, `bytes` its size (rounded down to whole
   512-byte sectors). The fd stays the caller's to close. */
slop_vblk_t *slop_vblk_new(const slop_virtq_mem *mem, int fd, uint64_t bytes,
                           int readonly);
void slop_vblk_free(slop_vblk_t *b);

/* Features, config space and identity, on transport `t`. Before the guest
   probes, like every slop_vtransport_present. */
void slop_vblk_present(slop_vblk_t *b, slop_vtransport *t);

/* Serve the request queue. Returns requests completed, or -1 if the
   ring is malformed (stop using it). */
int slop_vblk_poll(slop_vblk_t *b, slop_virtq *q);

/* Cumulative: bytes the guest read and wrote, requests, requests that
   failed, and nanoseconds spent moving data through the caller's
   accessors. */
void slop_vblk_stats(const slop_vblk_t *b, uint64_t *rd_bytes,
                     uint64_t *wr_bytes, uint64_t *reqs, uint64_t *errs,
                     uint64_t *ns);

#ifdef __cplusplus
}
#endif
#endif /* SMOLVIRTIO_VBLK_H */
