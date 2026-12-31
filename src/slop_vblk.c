// SPDX-License-Identifier: GPL-3.0-or-later
/* slop_vblk.c - see slop_vblk.h. */

#define _GNU_SOURCE
#include "slop_vblk.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* From the virtio spec, 5.2. */
#define VIRTIO_BLK_F_SIZE_MAX  1
#define VIRTIO_BLK_F_SEG_MAX   2
#define VIRTIO_BLK_F_RO        5
#define VIRTIO_BLK_F_FLUSH     9

#define VIRTIO_BLK_T_IN        0
#define VIRTIO_BLK_T_OUT       1
#define VIRTIO_BLK_T_FLUSH     4
#define VIRTIO_BLK_T_GET_ID    8

#define VIRTIO_BLK_S_OK        0
#define VIRTIO_BLK_S_IOERR     1
#define VIRTIO_BLK_S_UNSUPP    2

#define SECTOR 512u
/* One request's ceiling: what SEG_MAX x SIZE_MAX promise the guest. */
#define SEG_MAX  32u
#define SIZE_MAX_ 65536u

struct slop_vblk {
    slop_virtq_mem mem;
    int      fd;
    uint64_t sectors;
    int      ro;
    uint64_t rd_bytes, wr_bytes, reqs, errs, ns;
};

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

slop_vblk_t *slop_vblk_new(const slop_virtq_mem *mem, int fd, uint64_t bytes,
                           int readonly)
{
    slop_vblk_t *b = calloc(1, sizeof(*b));
    if (!b)
        return NULL;
    b->mem = *mem;
    b->fd = fd;
    b->sectors = bytes / SECTOR;
    b->ro = readonly;
    return b;
}

void slop_vblk_free(slop_vblk_t *b)
{
    free(b);
}

void slop_vblk_present(slop_vblk_t *b, slop_vtransport *t)
{
    /* virtio_blk_config: capacity (le64, sectors), size_max (le32),
       seg_max (le32). The rest is behind features not offered. */
    uint8_t cfg[16];
    uint64_t cap = b->sectors;
    uint32_t size_max = SIZE_MAX_, seg_max = SEG_MAX;
    memcpy(cfg, &cap, 8);
    memcpy(cfg + 8, &size_max, 4);
    memcpy(cfg + 12, &seg_max, 4);
    slop_vtransport_config(t, 0, cfg, sizeof cfg);

    uint32_t feat = (1u << VIRTIO_BLK_F_SIZE_MAX) | (1u << VIRTIO_BLK_F_SEG_MAX) |
                    (1u << VIRTIO_BLK_F_FLUSH) | (b->ro ? 1u << VIRTIO_BLK_F_RO : 0);
    slop_vtransport_present(t, SLOP_VIRTIO_ID_BLOCK, 0x554d4551 /* "QEMU" */, feat, 128);
}

/* One request. Returns 1 if a reply was pushed, -1 if the push failed. */
static int serve(slop_vblk_t *b, slop_virtq *q, slop_virtq_chain *c)
{
    uint8_t status = VIRTIO_BLK_S_OK;
    size_t out = c->out_len;          /* writable bytes, status included */
    uint8_t *reply = NULL;
    size_t rlen = out;

    b->reqs++;
    if (out < 1 || c->in_len < 16) {
        /* No room for a status, or no header: nothing sane to say. Hand
           the chain back empty so the ring does not stall on it. */
        b->errs++;
        return slop_virtq_push(q, c, NULL, 0) < 0 ? -1 : 1;
    }

    uint32_t type;
    uint64_t sector;
    memcpy(&type, c->in, 4);
    memcpy(&sector, c->in + 8, 8);

    reply = calloc(1, rlen);
    if (!reply) {
        b->errs++;
        return slop_virtq_push(q, c, NULL, 0) < 0 ? -1 : 1;
    }

    switch (type) {
    case VIRTIO_BLK_T_IN: {
        size_t len = out - 1;
        if (len % SECTOR || sector > b->sectors ||
            len / SECTOR > b->sectors - sector) {
            status = VIRTIO_BLK_S_IOERR;
            break;
        }
        ssize_t got = pread(b->fd, reply, len, (off_t)(sector * SECTOR));
        if (got != (ssize_t)len) {
            status = VIRTIO_BLK_S_IOERR;
            break;
        }
        b->rd_bytes += len;
        break;
    }
    case VIRTIO_BLK_T_OUT: {
        size_t len = c->in_len - 16;
        if (b->ro) {
            status = VIRTIO_BLK_S_IOERR;
            break;
        }
        if (len % SECTOR || sector > b->sectors ||
            len / SECTOR > b->sectors - sector) {
            status = VIRTIO_BLK_S_IOERR;
            break;
        }
        ssize_t put = pwrite(b->fd, c->in + 16, len, (off_t)(sector * SECTOR));
        if (put != (ssize_t)len) {
            status = VIRTIO_BLK_S_IOERR;
            break;
        }
        b->wr_bytes += len;
        break;
    }
    case VIRTIO_BLK_T_FLUSH:
        if (fdatasync(b->fd) < 0)
            status = VIRTIO_BLK_S_IOERR;
        break;
    case VIRTIO_BLK_T_GET_ID:
        /* up to 20 bytes, NUL-padded */
        if (out - 1 >= 1) {
            static const char id[] = "fpgaslop-vblk";
            size_t n = out - 1 < sizeof id ? out - 1 : sizeof id;
            memcpy(reply, id, n);
        }
        break;
    default:
        status = VIRTIO_BLK_S_UNSUPP;
        break;
    }
    if (status != VIRTIO_BLK_S_OK)
        b->errs++;
    reply[rlen - 1] = status;

    uint64_t t0 = now_ns();
    int r = slop_virtq_push(q, c, reply, rlen);
    b->ns += now_ns() - t0;
    free(reply);
    return r < 0 ? -1 : 1;
}

int slop_vblk_poll(slop_vblk_t *b, slop_virtq *q)
{
    int done = 0;
    for (;;) {
        slop_virtq_chain c;
        uint64_t t0 = now_ns();
        int r = slop_virtq_pop(q, &c);
        b->ns += now_ns() - t0;
        if (r == 0)
            break;
        if (r < 0)
            return -1;
        if (serve(b, q, &c) < 0) {
            slop_virtq_chain_free(&c);
            return -1;
        }
        slop_virtq_chain_free(&c);
        done++;
    }
    return done;
}

void slop_vblk_stats(const slop_vblk_t *b, uint64_t *rd_bytes,
                     uint64_t *wr_bytes, uint64_t *reqs, uint64_t *errs,
                     uint64_t *ns)
{
    if (rd_bytes) *rd_bytes = b->rd_bytes;
    if (wr_bytes) *wr_bytes = b->wr_bytes;
    if (reqs)     *reqs = b->reqs;
    if (errs)     *errs = b->errs;
    if (ns)       *ns = b->ns;
}
