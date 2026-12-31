// SPDX-License-Identifier: GPL-3.0-or-later
/* slop_virtq.c - see slop_virtq.h. */

#include "slop_virtq.h"

#include <stdlib.h>
#include <string.h>

/* A chain longer than the queue must contain a loop. The spec allows
   exactly `num` descriptors, so this is the bound, not a guess. */
#define MAX_SEG 1024

struct vring_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
};

/* avail: __virtio16 flags, idx, ring[num] */
#define AVAIL_IDX_OFF        2
#define AVAIL_RING_OFF       4
/* used: __virtio16 flags, idx, then {u32 id, u32 len}[num] */
#define USED_IDX_OFF         2
#define USED_RING_OFF        4

static int rd16(slop_virtq *q, uint64_t gpa, uint16_t *v)
{
    return q->mem.read(q->mem.user, gpa, v, 2);
}

static int wr16(slop_virtq *q, uint64_t gpa, uint16_t v)
{
    return q->mem.write(q->mem.user, gpa, &v, 2);
}

int slop_virtq_init(slop_virtq *q, const slop_virtq_mem *mem,
                    uint32_t num, uint64_t desc, uint64_t avail,
                    uint64_t used)
{
    if (!q || !mem || !mem->read || !mem->write)
        return -1;
    if (num == 0 || num > 32768 || (num & (num - 1)))
        return -1;              /* must be a power of two */
    memset(q, 0, sizeof(*q));
    q->mem = *mem;
    q->num = num;
    q->desc = desc;
    q->avail = avail;
    q->used = used;
    /* Where this device left off, not 0. used.idx is the device's own
       count of completed chains, kept in guest memory, so a backend
       restarted under a running guest picks up exactly there -- from 0 it
       would replay every stale avail entry, re-running old requests on
       buffers the guest has long since reused. A fresh ring reads 0. */
    {
        uint16_t u = 0;
        if (rd16(q, used + USED_IDX_OFF, &u) < 0)
            u = 0;
        q->last_avail = u;
    }
    q->ready = 1;
    return 0;
}

int slop_virtq_pending(slop_virtq *q)
{
    uint16_t idx;
    if (!q->ready || rd16(q, q->avail + AVAIL_IDX_OFF, &idx) < 0)
        return 0;
    return (uint16_t)(idx - q->last_avail) != 0;
}

int slop_virtq_snapshot(slop_virtq *q)
{
    uint16_t idx;
    q->snap_valid = 0;
    if (!q->ready || rd16(q, q->avail + AVAIL_IDX_OFF, &idx) < 0)
        return 0;
    q->avail_snap = idx;
    q->snap_valid = 1;
    return (uint16_t)(idx - q->last_avail);
}

void slop_virtq_unsnap(slop_virtq *q)
{
    q->snap_valid = 0;
}

int slop_virtq_pop(slop_virtq *q, slop_virtq_chain *c)
{
    uint16_t avail_idx, head;

    memset(c, 0, sizeof(*c));
    if (!q->ready)
        return 0;
    if (q->snap_valid)
        avail_idx = q->avail_snap;
    else if (rd16(q, q->avail + AVAIL_IDX_OFF, &avail_idx) < 0)
        return -1;
    if ((uint16_t)(avail_idx - q->last_avail) == 0)
        return 0;

    if (rd16(q, q->avail + AVAIL_RING_OFF +
                (uint64_t)(q->last_avail % q->num) * 2, &head) < 0)
        return -1;
    if (head >= q->num)
        return -1;

    c->head = head;

    /* Two passes: measure, then gather. One pass would mean growing the
       buffer per descriptor, and the whole point of copying is to touch
       the window as few times as possible. */
    size_t in_len = 0;
    unsigned nseg_out = 0, nvisit = 0;
    uint16_t i = head;
    for (;;) {
        struct vring_desc d;
        if (nvisit++ > q->num || nvisit > MAX_SEG)
            return -1;                          /* loop */
        if (q->mem.read(q->mem.user, q->desc + (uint64_t)i * 16,
                        &d, sizeof(d)) < 0)
            return -1;
        if (d.flags & SLOP_VRING_DESC_F_INDIRECT)
            return -1;    /* not negotiated: refuse rather than mis-parse */
        if (d.flags & SLOP_VRING_DESC_F_WRITE)
            nseg_out++;
        else
            in_len += d.len;
        if (!(d.flags & SLOP_VRING_DESC_F_NEXT))
            break;
        i = d.next;
        if (i >= q->num)
            return -1;
    }

    if (in_len) {
        c->in = malloc(in_len);
        if (!c->in)
            return -1;
    }
    if (nseg_out) {
        c->out_seg = calloc(nseg_out, sizeof(*c->out_seg));
        if (!c->out_seg) {
            free(c->in);
            c->in = NULL;
            return -1;
        }
    }

    size_t off = 0;
    i = head;
    for (;;) {
        struct vring_desc d;
        if (q->mem.read(q->mem.user, q->desc + (uint64_t)i * 16,
                        &d, sizeof(d)) < 0)
            goto bad;
        if (d.flags & SLOP_VRING_DESC_F_WRITE) {
            c->out_seg[c->out_nseg].gpa = d.addr;
            c->out_seg[c->out_nseg].len = d.len;
            c->out_nseg++;
            c->out_len += d.len;
        } else if (d.len) {
            if (q->mem.read(q->mem.user, d.addr, c->in + off, d.len) < 0)
                goto bad;
            off += d.len;
        }
        if (!(d.flags & SLOP_VRING_DESC_F_NEXT))
            break;
        i = d.next;
    }
    c->in_len = off;
    q->last_avail++;
    return 1;

bad:
    slop_virtq_chain_free(c);
    return -1;
}

void slop_virtq_chain_free(slop_virtq_chain *c)
{
    if (!c)
        return;
    free(c->in);
    free(c->out_seg);
    c->in = NULL;
    c->out_seg = NULL;
    c->in_len = c->out_len = 0;
    c->out_nseg = 0;
}

int slop_virtq_push(slop_virtq *q, slop_virtq_chain *c,
                    const void *data, size_t len)
{
    const uint8_t *p = data;
    size_t left = len;

    if (!q->ready)
        return -1;
    if (len > c->out_len)
        return -1;              /* the guest did not leave room */

    for (unsigned s = 0; s < c->out_nseg && left; s++) {
        size_t n = left < c->out_seg[s].len ? left : c->out_seg[s].len;
        if (q->mem.write(q->mem.user, c->out_seg[s].gpa, p, n) < 0)
            return -1;
        p += n;
        left -= n;
    }

    /* The used ring entry, then -- only after it is visible -- the
       index. A guest that sees the index move and then reads a stale
       entry gets a garbage descriptor id, which is the classic way to
       corrupt a ring that "works" under light load. */
    uint16_t used_idx;
    if (rd16(q, q->used + USED_IDX_OFF, &used_idx) < 0)
        return -1;
    uint32_t ent[2] = { c->head, (uint32_t)len };
    if (q->mem.write(q->mem.user,
                     q->used + USED_RING_OFF +
                     (uint64_t)(used_idx % q->num) * 8,
                     ent, sizeof(ent)) < 0)
        return -1;
    if (q->mem.flush)
        q->mem.flush(q->mem.user);
    if (wr16(q, q->used + USED_IDX_OFF, (uint16_t)(used_idx + 1)) < 0)
        return -1;
    if (q->mem.flush)
        q->mem.flush(q->mem.user);
    return 0;
}
