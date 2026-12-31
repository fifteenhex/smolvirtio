// SPDX-License-Identifier: GPL-3.0-or-later
/* slop_virtq.h - the device end of a virtio split virtqueue, for a host
 * that reaches the guest's memory through a window rather than by being
 * the guest's memory.
 *
 * WHY THIS IS A LIBRARY AND NOT PART OF A DEVICE
 *
 * The rings are the same for every device; only what you do with the
 * buffers differs. This has no idea what a GPU or a NIC is, and does not
 * touch the transport's registers either -- the caller has already read
 * the queue addresses out of whatever register window its transport
 * uses, and passes them in.
 *
 * THE ONE THING THAT MAKES IT DIFFERENT FROM THE KERNEL'S VERSION
 *
 * The guest's addresses are guest-physical, and the host does not have
 * the guest's memory mapped as ordinary memory: it may be DRAM on the far
 * side of a PCIe BAR or a bus bridge, reached a few bytes at a time. So
 * every access goes through the caller's `mem` accessor rather than a
 * pointer dereference. That is also why the buffers are copied rather
 * than pointed at: an mmap of a BAR is uncached MMIO and reading it byte
 * by byte is slow enough to matter, so a chain is gathered once into a
 * contiguous buffer.
 *
 * ORDERING. Over a window such as PCIe, reads and writes complete in
 * order per direction, but the used ring index must not become visible
 * before the buffer contents. slop_virtq_push() writes the descriptor,
 * then the ring entry, then the index, and the caller's `flush` (if
 * given) runs between the entry and the index.
 */
#ifndef SMOLVIRTIO_VIRTQ_H
#define SMOLVIRTIO_VIRTQ_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Descriptor flags, from the virtio spec. */
#define SLOP_VRING_DESC_F_NEXT     1
#define SLOP_VRING_DESC_F_WRITE    2
#define SLOP_VRING_DESC_F_INDIRECT 4

/* One run of guest memory to fetch: from `gpa`, `len` bytes, into
   `dst`. An array of these is what makes batching possible. */
typedef struct {
    uint64_t gpa;
    void    *dst;
    size_t   len;
} slop_iov;

/* How the caller reaches guest memory. Offsets are guest-physical
   addresses; the caller maps them onto its window. */
typedef struct {
    /* Both return 0 on success, -1 if the address is out of range --
       which must be checked, because a wedged guest will hand over a
       descriptor pointing anywhere. */
    int (*read)(void *user, uint64_t gpa, void *dst, size_t len);
    int (*write)(void *user, uint64_t gpa, const void *src, size_t len);
    /* Optional: make previous writes visible before the next one. */
    void (*flush)(void *user);

    /* OPTIONAL, AND THE WHOLE POINT OF THE DMA PATH.
     *
     * `read` moves one run at a time, and the caller behind it may be a
     * DMA engine that costs a round trip to program. A GPU scanout is
     * hundreds of runs -- one per backing page -- so paying that round
     * trip per run gives most of the engine's advantage straight back.
     *
     * Where this is provided, the device hands over EVERY run it wants
     * at once and the caller may batch them however it likes: one
     * descriptor list, one doorbell, one completion. Where it is NULL
     * the device loops `read`, so nothing has to implement it.
     *
     * Returns 0 only if EVERY run was read. A partial result is a
     * failure: the caller cannot tell which half of a framebuffer is
     * real, and a half-updated frame is worse than a stale one. */
    int (*read_many)(void *user, const slop_iov *iov, unsigned n);

    void *user;
} slop_virtq_mem;

typedef struct {
    slop_virtq_mem mem;
    uint32_t num;              /* queue size, a power of two */
    uint64_t desc, avail, used;/* guest-physical, from the transport */
    uint16_t last_avail;       /* next avail index this device will take */
    int      ready;
    /* slop_virtq_snapshot(): pop serves chains up to here and no further,
       and does not re-read the guest's index. */
    uint16_t avail_snap;
    int      snap_valid;
} slop_virtq;

/* One gathered descriptor chain. The two halves are the virtio
   convention: readable descriptors first (device input), then writable
   ones (device output). */
typedef struct {
    uint16_t head;             /* pass to slop_virtq_push() */
    uint8_t *in;               /* what the guest wrote, copied here */
    size_t   in_len;
    size_t   out_len;          /* how much room the guest left for us */
    /* Where the writable descriptors live, so a reply can be scattered
       back without walking the chain again. */
    struct { uint64_t gpa; uint32_t len; } *out_seg;
    unsigned out_nseg;
} slop_virtq_chain;

/* Set up a queue. `num` must be a power of two; the three addresses come
   from the transport's queue registers. Returns 0, or -1 on a bad size. */
int slop_virtq_init(slop_virtq *q, const slop_virtq_mem *mem,
                    uint32_t num, uint64_t desc, uint64_t avail,
                    uint64_t used);

/* Is there work? Reads the avail ring's index. */
int slop_virtq_pending(slop_virtq *q);

/*
 * Read the avail index once and hold it: until the next snapshot (or
 * slop_virtq_unsnap), pop takes only the chains published by then.
 * Returns how many that is.
 *
 * FOR A HOST THAT READS BUFFERS BEHIND THE GUEST'S CACHES. Making guest
 * memory current costs something (for example, asking the guest side to
 * clean its data cache to DRAM and waiting for it), and it only covers
 * what the guest wrote BEFORE it. Snapshot
 * every queue, make memory current once, then serve: every chain popped
 * was published -- and so filled -- before the sync. A chain published
 * meanwhile waits for the next round instead of being read stale.
 */
int  slop_virtq_snapshot(slop_virtq *q);
void slop_virtq_unsnap(slop_virtq *q);

/*
 * Take the next chain, gathering the readable half into memory. Returns
 * 1 on success, 0 if the queue is empty, -1 on a malformed chain (a
 * loop, an out-of-range address, too many descriptors) -- which is the
 * guest's fault and must not be fatal to the host.
 *
 * Free with slop_virtq_chain_free().
 */
int slop_virtq_pop(slop_virtq *q, slop_virtq_chain *c);

void slop_virtq_chain_free(slop_virtq_chain *c);

/*
 * Hand a chain back, having written `len` bytes into its writable half.
 * `data`/`len` are scattered across the writable descriptors in order;
 * pass NULL/0 to return a chain with nothing written.
 */
int slop_virtq_push(slop_virtq *q, slop_virtq_chain *c,
                    const void *data, size_t len);

#ifdef __cplusplus
}
#endif
#endif /* SMOLVIRTIO_VIRTQ_H */
