// SPDX-License-Identifier: GPL-3.0-or-later
/* slop_vgpu.c - see slop_vgpu.h. */

#include "slop_vgpu.h"

#include <stdlib.h>
#include <time.h>
#include <string.h>

/* virtio-gpu command and response types */
enum {
    CMD_GET_DISPLAY_INFO      = 0x0100,
    CMD_RESOURCE_CREATE_2D    = 0x0101,
    CMD_RESOURCE_UNREF        = 0x0102,
    CMD_SET_SCANOUT           = 0x0103,
    CMD_RESOURCE_FLUSH        = 0x0104,
    CMD_TRANSFER_TO_HOST_2D   = 0x0105,
    CMD_RESOURCE_ATTACH_BACKING = 0x0106,
    CMD_RESOURCE_DETACH_BACKING = 0x0107,
    CMD_GET_CAPSET_INFO       = 0x0108,
    CMD_UPDATE_CURSOR         = 0x0300,
    CMD_MOVE_CURSOR           = 0x0301,

    RESP_OK_NODATA            = 0x1100,
    RESP_OK_DISPLAY_INFO      = 0x1101,
    RESP_ERR_UNSPEC           = 0x1200,
    RESP_ERR_INVALID_RESOURCE = 0x1202,
    RESP_ERR_INVALID_PARAM    = 0x1204,
};

/* virtio_gpu_ctrl_hdr.flags */
#define GPU_FLAG_FENCE  (1u << 0)

/* The formats a 2D guest actually asks for. The names are the guest's
   view: B8G8R8X8 means byte 0 blue ... so as a little-endian u32 it is
   0x00RRGGBB already, which is what the framebuffer is. */
enum {
    FMT_B8G8R8A8 = 1,
    FMT_B8G8R8X8 = 2,
    FMT_A8R8G8B8 = 3,
    FMT_X8R8G8B8 = 4,
    FMT_R8G8B8A8 = 67,
    FMT_X8B8G8R8 = 68,
    FMT_A8B8G8R8 = 121,
    FMT_R8G8B8X8 = 134,
};

#define MAX_RES     32
#define MAX_SCANOUT 1

struct ctrl_hdr {
    uint32_t type;
    uint32_t flags;
    uint64_t fence_id;
    uint32_t ctx_id;
    uint8_t  ring_idx;
    uint8_t  padding[3];
};

struct gpu_rect { uint32_t x, y, w, h; };

struct resource {
    uint32_t id;               /* 0 = free */
    uint32_t format;
    uint32_t w, h;
    uint32_t *pix;             /* host copy, w*h of 0x00RRGGBB */
    /* guest backing, as handed over by ATTACH_BACKING */
    struct { uint64_t gpa; uint32_t len; } *seg;
    unsigned nseg;
    uint64_t backing_len;
    /* Packed C8 (see do_packed): once a resource has carried one, its
       backing is frames rather than pixels, and `pk` is the screen
       rectangle the last one painted, still to be flushed. */
    int packed;
    int pk_dirty;
    struct gpu_rect pk;
};

struct slop_vgpu {
    slop_virtq_mem mem;
    int w, h;
    uint32_t *fb;
    slop_vgpu_damage_fn damage;
    void *user;
    struct resource res[MAX_RES];
    uint32_t scanout_res;      /* resource currently on the screen */
    unsigned push_failed;      /* completions the guest never got */
    unsigned refused;          /* commands answered with an error */
    struct gpu_rect scanout_rect;
    /* What TRANSFER_TO_HOST_2D actually costs. Every byte of this goes
       through the caller's accessors, and an uncached PCIe window can be
       a few MB/s -- orders of magnitude below a DMA engine. Whether that
       matters depends entirely on how big the guest's rectangles are,
       so count them rather than guess. */
    uint64_t xfer_bytes;
    uint64_t xfer_ns;
    unsigned xfer_n;
    uint32_t xfer_wmax, xfer_hmax;
};

/* ------------------------------------------------------------------ */

static struct resource *res_find(slop_vgpu_t *g, uint32_t id)
{
    if (!id)
        return NULL;
    for (int i = 0; i < MAX_RES; i++)
        if (g->res[i].id == id)
            return &g->res[i];
    return NULL;
}

static void res_free(struct resource *r)
{
    free(r->pix);
    free(r->seg);
    memset(r, 0, sizeof(*r));
}

/*
 * Guest pixel -> 0x00RRGGBB. virtio-gpu formats name the bytes in
 * MEMORY order, and `v` is those four bytes read as a little-endian
 * word (byte 0 lowest), so each format is one fixed shuffle whatever
 * the guest's endianness. Getting this wrong is the classic "everything
 * is blue" screenshot -- or, for a big-endian guest, green and no blue
 * at all: Linux on m68k writes native 0x00RRGGBB words and so asks for
 * X8R8G8B8, bytes x,R,G,B, which reads wrongly if treated as B8G8R8X8.
 * An x86 guest uses B8G8R8X8, so it alone will not catch a mistake.
 */
static uint32_t to_rgb(uint32_t v, uint32_t fmt)
{
    /* The X/A byte is KEPT, moved to bits 31:24, not cleared. A consumer
       that only wants colour masks each channel and never sees it, and a
       guest may use the buffer for more than pixels: one that stores
       8-bit indices, a palette or a magic word in the X byte, for the
       host to interpret, would lose every fourth byte if it were
       cleared. */
    switch (fmt) {
    case FMT_B8G8R8A8:          /* bytes B,G,R,x: LE word xRGB */
    case FMT_B8G8R8X8:
        return v;
    case FMT_A8R8G8B8:          /* bytes x,R,G,B: LE word BGRx */
    case FMT_X8R8G8B8:
        return ((v >> 24) & 0xFF) | ((v >> 8) & 0xFF00) |
               ((v << 8) & 0xFF0000) | ((v & 0xFF) << 24);
    case FMT_R8G8B8A8:          /* bytes R,G,B,x: LE word xBGR */
    case FMT_R8G8B8X8:
        return ((v & 0x00FF0000) >> 16) | (v & 0xFF00FF00) |
               ((v & 0x000000FF) << 16);
    case FMT_A8B8G8R8:          /* bytes x,B,G,R: LE word RGBx */
    case FMT_X8B8G8R8:
        return (v >> 8) | ((v & 0xFF) << 24);
    default:
        return v;
    }
}

/* Read `len` bytes at `off` into the resource's backing, walking the
   segment list. The guest's pages are not contiguous. */
/* How many runs to gather before handing them over. A 640x480x4
   scanout is 300 pages; 256 keeps the common frame to two batches and
   the array off the stack's conscience at 6 KB. */
#define IOV_MAX 256

static int backing_read(slop_vgpu_t *g, struct resource *r,
                        uint64_t off, void *dst, size_t len)
{
    uint8_t *p = dst;
    slop_iov iov[IOV_MAX];
    unsigned n = 0;

    for (unsigned i = 0; i < r->nseg && len; i++) {
        uint32_t sl = r->seg[i].len;
        if (off >= sl) {
            off -= sl;
            continue;
        }
        size_t k = sl - off;
        if (k > len)
            k = len;

        if (g->mem.read_many) {
            iov[n].gpa = r->seg[i].gpa + off;
            iov[n].dst = p;
            iov[n].len = k;
            if (++n == IOV_MAX) {
                if (g->mem.read_many(g->mem.user, iov, n) < 0)
                    return -1;
                n = 0;
            }
        } else if (g->mem.read(g->mem.user, r->seg[i].gpa + off, p, k) < 0) {
            return -1;
        }

        p += k;
        len -= k;
        off = 0;
    }
    if (n && g->mem.read_many(g->mem.user, iov, n) < 0)
        return -1;
    return len ? -1 : 0;        /* ran out of backing */
}

/* ------------------------------------------------------------------ */

static uint32_t do_create_2d(slop_vgpu_t *g, const uint8_t *b, size_t n)
{
    if (n < sizeof(struct ctrl_hdr) + 16)
        return RESP_ERR_INVALID_PARAM;
    const uint32_t *p = (const uint32_t *)(b + sizeof(struct ctrl_hdr));
    uint32_t id = p[0], fmt = p[1], w = p[2], h = p[3];
    if (!id || !w || !h || w > 8192 || h > 8192)
        return RESP_ERR_INVALID_PARAM;
    if (res_find(g, id))
        return RESP_ERR_INVALID_PARAM;

    struct resource *r = NULL;
    for (int i = 0; i < MAX_RES; i++)
        if (!g->res[i].id) { r = &g->res[i]; break; }
    if (!r)
        return RESP_ERR_UNSPEC;

    r->pix = calloc((size_t)w * h, 4);
    if (!r->pix)
        return RESP_ERR_UNSPEC;
    r->id = id;
    r->format = fmt;
    r->w = w;
    r->h = h;
    return RESP_OK_NODATA;
}

static uint32_t do_attach_backing(slop_vgpu_t *g, const uint8_t *b, size_t n)
{
    size_t hs = sizeof(struct ctrl_hdr);
    if (n < hs + 8)
        return RESP_ERR_INVALID_PARAM;
    uint32_t id, nent;
    memcpy(&id, b + hs, 4);
    memcpy(&nent, b + hs + 4, 4);
    struct resource *r = res_find(g, id);
    if (!r)
        return RESP_ERR_INVALID_RESOURCE;
    if (nent > 4096 || n < hs + 8 + (size_t)nent * 16)
        return RESP_ERR_INVALID_PARAM;

    free(r->seg);
    r->seg = calloc(nent ? nent : 1, sizeof(*r->seg));
    if (!r->seg)
        return RESP_ERR_UNSPEC;
    r->nseg = nent;
    r->backing_len = 0;
    for (uint32_t i = 0; i < nent; i++) {
        const uint8_t *e = b + hs + 8 + (size_t)i * 16;
        memcpy(&r->seg[i].gpa, e, 8);
        memcpy(&r->seg[i].len, e + 8, 4);
        r->backing_len += r->seg[i].len;
    }
    return RESP_OK_NODATA;
}

/*
 * PACKED C8: THE GUEST SENDS INDICES AND THE HOST EXPANDS THEM.
 *
 * A game with an 8-bit frame on a 32bpp scanout spends most of a slow
 * guest's time on the expansion -- a lookup and a four-byte store per
 * pixel, then four times the bytes to move. A guest that knows about
 * this format hands over the indices instead, at the start of the
 * framebuffer (a DRM dumb buffer, say):
 *
 *   0  'S' 'C' '8' 'P'
 *   4  u16 x, y, w, h      the rectangle, in source pixels, big-endian
 *  12  u8 scale            each source pixel is scale x scale here
 *  16  palette, 256 x r g b
 * 784  w * h indices
 *
 * and reports as damaged only the rows that occupies, so the transfer
 * that arrives covers (0,0). Everything is checked against the resource
 * and the backing: a guest that has never heard of this gets its pixels
 * converted as before unless its first four bytes happen to spell SC8P
 * and the rest of the header holds up, and a frame that does not fit is
 * refused rather than painted.
 *
 * Returns 1 if it was a packed frame (painted), 0 if not, -1 on a bad one.
 */
#define PK_HDR  16
#define PK_PAL  (PK_HDR + 256 * 3)

static int do_packed(slop_vgpu_t *g, struct resource *r)
{
    uint8_t h[PK_HDR];
    if (r->backing_len < PK_PAL || backing_read(g, r, 0, h, PK_HDR) < 0)
        return 0;
    if (memcmp(h, "SC8P", 4))
        return 0;
    uint32_t x = (uint32_t)h[4] << 8 | h[5], y = (uint32_t)h[6] << 8 | h[7];
    uint32_t w = (uint32_t)h[8] << 8 | h[9], hh = (uint32_t)h[10] << 8 | h[11];
    uint32_t sc = h[12];
    if (!sc || sc > 8 || !w || !hh ||
        (x + w) * sc > r->w || (y + hh) * sc > r->h ||
        PK_PAL + (uint64_t)w * hh > r->backing_len)
        return -1;

    size_t len = PK_PAL + (size_t)w * hh;
    uint8_t *buf = malloc(len);
    uint32_t *line = malloc((size_t)w * sc * 4);
    if (!buf || !line || backing_read(g, r, 0, buf, len) < 0) {
        free(buf);
        free(line);
        return -1;
    }

    uint32_t pal[256];
    for (int i = 0; i < 256; i++) {
        const uint8_t *c = buf + PK_HDR + i * 3;
        pal[i] = (uint32_t)c[0] << 16 | (uint32_t)c[1] << 8 | c[2];
    }
    const uint8_t *src = buf + PK_PAL;
    for (uint32_t row = 0; row < hh; row++, src += w) {
        uint32_t *l = line;
        for (uint32_t col = 0; col < w; col++)
            for (uint32_t k = 0; k < sc; k++)
                *l++ = pal[src[col]];
        for (uint32_t k = 0; k < sc; k++)
            memcpy(r->pix + (size_t)((y + row) * sc + k) * r->w + x * sc,
                   line, (size_t)w * sc * 4);
    }
    free(buf);
    free(line);

    struct gpu_rect d = { x * sc, y * sc, w * sc, hh * sc };
    if (r->pk_dirty) {
        uint32_t x1 = r->pk.x + r->pk.w, y1 = r->pk.y + r->pk.h;
        if (d.x + d.w > x1) x1 = d.x + d.w;
        if (d.y + d.h > y1) y1 = d.y + d.h;
        if (r->pk.x < d.x) d.x = r->pk.x;
        if (r->pk.y < d.y) d.y = r->pk.y;
        d.w = x1 - d.x;
        d.h = y1 - d.y;
    }
    r->pk = d;
    r->pk_dirty = 1;
    r->packed = 1;
    g->xfer_bytes += len;
    return 1;
}

static uint32_t do_transfer(slop_vgpu_t *g, const uint8_t *b, size_t n)
{
    size_t hs = sizeof(struct ctrl_hdr);
    if (n < hs + 16 + 8 + 8)
        return RESP_ERR_INVALID_PARAM;
    struct gpu_rect rc;
    uint64_t off;
    uint32_t id;
    memcpy(&rc, b + hs, 16);
    memcpy(&off, b + hs + 16, 8);
    memcpy(&id, b + hs + 24, 4);

    struct resource *r = res_find(g, id);
    if (!r)
        return RESP_ERR_INVALID_RESOURCE;
    if (!r->nseg)
        return RESP_ERR_UNSPEC;
    if (rc.x > r->w || rc.y > r->h ||
        rc.w > r->w - rc.x || rc.h > r->h - rc.y)
        return RESP_ERR_INVALID_PARAM;
    if (!rc.w || !rc.h)
        return RESP_OK_NODATA;

    /* A packed frame always starts at (0,0); once a resource has had
       one, a transfer that misses its header has nothing to say. One
       that has not is found by its first bytes as they go past below,
       so an ordinary transfer reads nothing extra. */
    if (r->packed) {
        if (rc.x || rc.y)
            return RESP_OK_NODATA;
        int pk = do_packed(g, r);
        g->xfer_n++;
        return pk < 0 ? RESP_ERR_INVALID_PARAM : RESP_OK_NODATA;
    }

    /* The guest's stride is the resource width, and `off` is where the
       rectangle's first row starts in the backing. */
    /* A FULL-WIDTH RECTANGLE IS ONE RUN, NOT rc.h OF THEM.
     *
     * The guest's stride is the resource width, so when the rectangle
     * spans whole rows its rows are adjacent in the backing and the
     * whole thing is contiguous. Fetching it per row asks the layer
     * below for rc.h separate transfers of a couple of kilobytes each;
     * fetching it whole lets that layer see every backing page at once
     * and move them in one batch.
     *
     * That is the difference between ~700 round trips for a 640x480
     * frame and two. Full-width is also the common case by far -- it is
     * what fbcon produces every time it scrolls. */
    int whole = (rc.x == 0 && rc.w == r->w);
    size_t rows = whole ? rc.h : 1;
    uint32_t *row = malloc((size_t)rc.w * 4 * rows);
    if (!row)
        return RESP_ERR_UNSPEC;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (uint32_t y = 0; y < rc.h; y += (uint32_t)rows) {
        uint64_t src = off + (uint64_t)y * r->w * 4;
        if (backing_read(g, r, src, row, (size_t)rc.w * 4 * rows) < 0) {
            free(row);
            return RESP_ERR_INVALID_PARAM;
        }
        if (y == 0 && rc.x == 0 && rc.y == 0 && !memcmp(row, "SC8P", 4)) {
            int pk = do_packed(g, r);
            if (pk) {
                free(row);
                g->xfer_n++;
                return pk < 0 ? RESP_ERR_INVALID_PARAM : RESP_OK_NODATA;
            }
        }
        for (size_t j = 0; j < rows; j++) {
            uint32_t *dst = r->pix + (size_t)(rc.y + y + j) * r->w + rc.x;
            for (uint32_t x = 0; x < rc.w; x++)
                dst[x] = to_rgb(row[j * rc.w + x], r->format);
        }
    }
    free(row);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    g->xfer_ns += (uint64_t)(t1.tv_sec - t0.tv_sec) * 1000000000u
                + (uint64_t)(t1.tv_nsec - t0.tv_nsec);
    g->xfer_bytes += (uint64_t)rc.w * rc.h * 4;
    g->xfer_n++;
    if (rc.w > g->xfer_wmax) g->xfer_wmax = rc.w;
    if (rc.h > g->xfer_hmax) g->xfer_hmax = rc.h;
    return RESP_OK_NODATA;
}

static uint32_t do_set_scanout(slop_vgpu_t *g, const uint8_t *b, size_t n)
{
    size_t hs = sizeof(struct ctrl_hdr);
    if (n < hs + 16 + 8)
        return RESP_ERR_INVALID_PARAM;
    struct gpu_rect rc;
    uint32_t sid, rid;
    memcpy(&rc, b + hs, 16);
    memcpy(&sid, b + hs + 16, 4);
    memcpy(&rid, b + hs + 20, 4);
    if (sid >= MAX_SCANOUT)
        return RESP_ERR_INVALID_PARAM;
    /* resource 0 means "blank this scanout", and is not an error */
    if (rid && !res_find(g, rid))
        return RESP_ERR_INVALID_RESOURCE;
    g->scanout_res = rid;
    g->scanout_rect = rc;
    return RESP_OK_NODATA;
}

static uint32_t do_flush(slop_vgpu_t *g, const uint8_t *b, size_t n)
{
    size_t hs = sizeof(struct ctrl_hdr);
    if (n < hs + 16 + 8)
        return RESP_ERR_INVALID_PARAM;
    struct gpu_rect rc;
    uint32_t id;
    memcpy(&rc, b + hs, 16);
    memcpy(&id, b + hs + 16, 4);

    struct resource *r = res_find(g, id);
    if (!r)
        return RESP_ERR_INVALID_RESOURCE;
    if (id != g->scanout_res)
        return RESP_OK_NODATA;      /* not on screen: nothing to show */

    /* Clip to both the resource and the screen; a guest is entitled to
       flush a rectangle that hangs off either. */
    uint32_t x0 = rc.x, y0 = rc.y;
    uint32_t x1 = rc.x + rc.w, y1 = rc.y + rc.h;
    /* The guest flushed the rows its packed frame took; what changed is
       wherever the frame said, too. */
    if (r->pk_dirty) {
        if (r->pk.x < x0) x0 = r->pk.x;
        if (r->pk.y < y0) y0 = r->pk.y;
        if (r->pk.x + r->pk.w > x1) x1 = r->pk.x + r->pk.w;
        if (r->pk.y + r->pk.h > y1) y1 = r->pk.y + r->pk.h;
        r->pk_dirty = 0;
    }
    if (x1 > r->w) x1 = r->w;
    if (y1 > r->h) y1 = r->h;
    if (x1 > (uint32_t)g->w) x1 = (uint32_t)g->w;
    if (y1 > (uint32_t)g->h) y1 = (uint32_t)g->h;
    if (x0 >= x1 || y0 >= y1)
        return RESP_OK_NODATA;

    for (uint32_t y = y0; y < y1; y++)
        memcpy(g->fb + (size_t)y * g->w + x0,
               r->pix + (size_t)y * r->w + x0,
               (size_t)(x1 - x0) * 4);

    if (g->damage)
        g->damage(g->user, (int)x0, (int)y0, (int)(x1 - x0), (int)(y1 - y0));
    return RESP_OK_NODATA;
}

/* DISPLAY_INFO: 16 pmodes of {rect, enabled, flags}, only the first on. */
static size_t build_display_info(slop_vgpu_t *g, uint8_t *out, size_t cap)
{
    size_t need = sizeof(struct ctrl_hdr) + 16 * 24;
    if (cap < need)
        return 0;
    memset(out, 0, need);
    struct ctrl_hdr h;
    memset(&h, 0, sizeof(h));
    h.type = RESP_OK_DISPLAY_INFO;
    memcpy(out, &h, sizeof(h));
    uint8_t *p = out + sizeof(h);
    uint32_t v[6] = { 0, 0, (uint32_t)g->w, (uint32_t)g->h, 1, 0 };
    memcpy(p, v, sizeof(v));    /* pmode 0: 0,0,w,h enabled */
    return need;
}

/* ------------------------------------------------------------------ */

slop_vgpu_t *slop_vgpu_new(const slop_virtq_mem *mem, int w, int h,
                           slop_vgpu_damage_fn damage, void *user)
{
    if (!mem || w <= 0 || h <= 0 || w > 8192 || h > 8192)
        return NULL;
    slop_vgpu_t *g = calloc(1, sizeof(*g));
    if (!g)
        return NULL;
    g->mem = *mem;
    g->w = w;
    g->h = h;
    g->damage = damage;
    g->user = user;
    g->fb = calloc((size_t)w * h, 4);
    if (!g->fb) {
        free(g);
        return NULL;
    }
    return g;
}

const uint32_t *slop_vgpu_framebuffer(const slop_vgpu_t *g) { return g->fb; }
int slop_vgpu_width(const slop_vgpu_t *g)  { return g->w; }
int slop_vgpu_height(const slop_vgpu_t *g) { return g->h; }

int slop_vgpu_poll(slop_vgpu_t *g, slop_virtq *q)
{
    return slop_vgpu_poll_n(g, q, 0);
}

int slop_vgpu_poll_n(slop_vgpu_t *g, slop_virtq *q, int max)
{
    slop_virtq_chain c;
    int done = 0;

    for (;;) {
        if (max > 0 && done >= max)
            break;
        int r = slop_virtq_pop(q, &c);
        if (r == 0)
            break;
        if (r < 0)
            return -1;          /* the ring itself is broken */

        uint8_t rbuf[sizeof(struct ctrl_hdr) + 16 * 24];
        size_t rlen;
        uint32_t resp = RESP_ERR_UNSPEC;
        /* Hoisted out of the parse below: the fence has to be echoed
           from the COMMON tail, which is past that block's scope. */
        struct ctrl_hdr hdr;

        memset(&hdr, 0, sizeof(hdr));
        if (c.in_len < sizeof(struct ctrl_hdr)) {
            resp = RESP_ERR_INVALID_PARAM;
        } else {
            memcpy(&hdr, c.in, sizeof(hdr));
            switch (hdr.type) {
            case CMD_GET_DISPLAY_INFO:
                rlen = build_display_info(g, rbuf, sizeof(rbuf));
                if (rlen) {
                    /* Same fence rule as the common path below. */
                    if (hdr.flags & GPU_FLAG_FENCE) {
                        struct ctrl_hdr *rh = (struct ctrl_hdr *)rbuf;

                        rh->flags = GPU_FLAG_FENCE;
                        rh->fence_id = hdr.fence_id;
                    }
                    /* A push that fails is a completion the guest will
                       NEVER receive -- it waits on that descriptor for
                       ever. Losing one silently is indistinguishable
                       from a guest that stopped asking, which is a very
                       expensive thing to have to diagnose from the
                       outside. Say so. */
                    if (slop_virtq_push(q, &c, rbuf, rlen) < 0)
                        g->push_failed++;
                    slop_virtq_chain_free(&c);
                    done++;
                    continue;
                }
                resp = RESP_ERR_UNSPEC;
                break;
            case CMD_RESOURCE_CREATE_2D:
                resp = do_create_2d(g, c.in, c.in_len); break;
            case CMD_RESOURCE_ATTACH_BACKING:
                resp = do_attach_backing(g, c.in, c.in_len); break;
            case CMD_TRANSFER_TO_HOST_2D:
                resp = do_transfer(g, c.in, c.in_len); break;
            case CMD_SET_SCANOUT:
                resp = do_set_scanout(g, c.in, c.in_len); break;
            case CMD_RESOURCE_FLUSH:
                resp = do_flush(g, c.in, c.in_len); break;
            case CMD_RESOURCE_UNREF: {
                uint32_t id;
                if (c.in_len < sizeof(struct ctrl_hdr) + 4) {
                    resp = RESP_ERR_INVALID_PARAM;
                    break;
                }
                memcpy(&id, c.in + sizeof(struct ctrl_hdr), 4);
                struct resource *rr = res_find(g, id);
                if (!rr) { resp = RESP_ERR_INVALID_RESOURCE; break; }
                if (g->scanout_res == id)
                    g->scanout_res = 0;
                res_free(rr);
                resp = RESP_OK_NODATA;
                break;
            }
            case CMD_RESOURCE_DETACH_BACKING: {
                uint32_t id;
                if (c.in_len < sizeof(struct ctrl_hdr) + 4) {
                    resp = RESP_ERR_INVALID_PARAM;
                    break;
                }
                memcpy(&id, c.in + sizeof(struct ctrl_hdr), 4);
                struct resource *rr = res_find(g, id);
                if (!rr) { resp = RESP_ERR_INVALID_RESOURCE; break; }
                free(rr->seg);
                rr->seg = NULL;
                rr->nseg = 0;
                resp = RESP_OK_NODATA;
                break;
            }
            /* Cursor commands arrive on their own queue and are answered
               so the guest does not stall waiting; there is no cursor
               plane, which a small, slow guest does not miss. */
            case CMD_UPDATE_CURSOR:
            case CMD_MOVE_CURSOR:
                resp = RESP_OK_NODATA;
                break;
            default:
                resp = RESP_ERR_UNSPEC;
                break;
            }
        }

        struct ctrl_hdr rh;
        memset(&rh, 0, sizeof(rh));
        rh.type = resp;
        /*
         * ECHO THE FENCE. If the request carried VIRTIO_GPU_FLAG_FENCE
         * the response MUST carry it back with the same fence_id --
         * virtio_gpu_dequeue_ctrl_func only calls
         * virtio_gpu_fence_event_process() when it sees that flag.
         *
         * Zeroing it means the guest's dma_fence for that command NEVER
         * SIGNALS. The first modeset still goes through, because the
         * wait happens on the NEXT atomic commit -- which then blocks
         * for ever on a fence nobody will complete. From outside: one
         * burst of commands and then permanent silence, no matter how
         * much the guest draws -- the DRM driver simply stops flipping.
         */
        if (hdr.flags & GPU_FLAG_FENCE) {
            rh.flags = GPU_FLAG_FENCE;
            rh.fence_id = hdr.fence_id;
        }
        /* COUNT REFUSALS. A backend answering every command with an
           error looks, from every other number, exactly like a healthy
           busy one: the ring moves, commands are counted, interrupts go
           out. The only difference is that nothing happens. A backend
           restarted under a running guest does exactly this: it meets
           resources it never created, refuses every command, and the
           screen stays black. */
        if (resp < RESP_OK_NODATA || resp >= RESP_ERR_UNSPEC)
            g->refused++;
        if (slop_virtq_push(q, &c, &rh, sizeof(rh)) < 0)
            g->push_failed++;           /* see the note above */
        slop_virtq_chain_free(&c);
        done++;
    }
    return done;
}

unsigned slop_vgpu_push_failures(const slop_vgpu_t *g)
{
    return g ? g->push_failed : 0;
}

void slop_vgpu_transfer_stats(const slop_vgpu_t *g, uint64_t *bytes,
                              uint64_t *ns, unsigned *n,
                              uint32_t *wmax, uint32_t *hmax)
{
    if (bytes) *bytes = g ? g->xfer_bytes : 0;
    if (ns)    *ns    = g ? g->xfer_ns : 0;
    if (n)     *n     = g ? g->xfer_n : 0;
    if (wmax)  *wmax  = g ? g->xfer_wmax : 0;
    if (hmax)  *hmax  = g ? g->xfer_hmax : 0;
}

unsigned slop_vgpu_refusals(const slop_vgpu_t *g)
{
    return g ? g->refused : 0;
}

void slop_vgpu_free(slop_vgpu_t *g)
{
    if (!g)
        return;
    for (int i = 0; i < MAX_RES; i++)
        if (g->res[i].id)
            res_free(&g->res[i]);
    free(g->fb);
    free(g);
}
