// SPDX-License-Identifier: GPL-3.0-or-later
/* tb_vgpu.c - drive slop_vgpu through a real virtqueue, as a guest would.
 *
 * Goes through slop_virtq rather than calling the command handlers
 * directly, because the two have to agree about where a command's bytes
 * are and that is exactly the kind of thing a direct-call test hides.
 *
 * The backing is deliberately SPLIT ACROSS TWO SEGMENTS that do not
 * divide evenly into rows: a guest's framebuffer is a scatter list of
 * pages, and a transfer that only works when the backing is contiguous
 * works in every test and fails on hardware.
 */
#include "slop_vgpu.h"
#include "slop_virtq.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MEMSZ   (4 << 20)
#define QNUM    16
#define DESC    0x1000
#define AVAIL   0x2000
#define USED    0x3000
#define CMDBUF  0x4000
#define RESPBUF 0x6000
#define BACK0   0x10000          /* first backing segment */
#define BACK1   0x30000          /* second, deliberately far away */

#define SCR_W 64
#define SCR_H 32
#define RES_ID 7

static uint8_t mem[MEMSZ];
static int fails, dmg_calls, dmg_x, dmg_y, dmg_w, dmg_h;

#define CHECK(c, ...) do { if (!(c)) { \
    printf("FAIL %s:%d: ", __func__, __LINE__); printf(__VA_ARGS__); \
    printf("\n"); fails++; } } while (0)

static int m_read(void *u, uint64_t gpa, void *dst, size_t len)
{ (void)u; if (gpa + len > MEMSZ) return -1; memcpy(dst, mem + gpa, len); return 0; }
static int m_write(void *u, uint64_t gpa, const void *src, size_t len)
{ (void)u; if (gpa + len > MEMSZ) return -1; memcpy(mem + gpa, src, len); return 0; }
static slop_virtq_mem MEM = { .read = m_read, .write = m_write };

/* ------------------------------------------------------------------
 * THE VECTORED PATH: mem.read_many.
 *
 * With read_many NULL, slop_vgpu loops mem.read one run at a time. A
 * host with a DMA engine provides read_many instead: the device hands
 * over every run at once and the host can turn them into one descriptor
 * list for the engine. That is a different code path in the device, so
 * it needs its own coverage -- testing only the scalar path would leave
 * the one a DMA-capable host runs untested.
 *
 * This model records the runs and then serves them, so a test can ask
 * three things a scalar model cannot:
 *
 *   1. do the runs COVER the request exactly -- no gap, no overlap, no
 *      byte fetched twice? A gap is a band of stale pixels;
 *   2. is the data identical to what the scalar path produced? The two
 *      must agree or the batching is a silent corruption;
 *   3. what ALIGNMENT do the runs have? A DMA engine may only take
 *      aligned runs, leaving the rest to a slower path (a BAR window,
 *      say), so the alignment decides how fast a transfer really is.
 */
#define MAXRUN 1024
static struct { uint64_t gpa; size_t len; } runs[MAXRUN];
static unsigned nrun, nbatch;
static int      rec_on;

static int m_read_many(void *u, const slop_iov *iov, unsigned n)
{
    (void)u;
    if (rec_on) {
        nbatch++;
        for (unsigned i = 0; i < n && nrun < MAXRUN; i++) {
            runs[nrun].gpa = iov[i].gpa;
            runs[nrun].len = iov[i].len;
            nrun++;
        }
    }
    for (unsigned i = 0; i < n; i++)
        if (m_read(NULL, iov[i].gpa, iov[i].dst, iov[i].len) < 0)
            return -1;
    return 0;
}
/* DESIGNATED, because slop_virtq_mem has five members and read_many
 * is the FOURTH, not the third -- the third is `flush`. The positional
 * form compiled without complaint for the scalar case (two functions
 * then two NULLs) and silently put read_many in flush's slot here. */
static slop_virtq_mem MEM_V = { .read = m_read, .write = m_write,
                                .read_many = m_read_many };

static void on_damage(void *u, int x, int y, int w, int h)
{ (void)u; dmg_calls++; dmg_x = x; dmg_y = y; dmg_w = w; dmg_h = h; }

static void put_desc(unsigned i, uint64_t addr, uint32_t len,
                     uint16_t flags, uint16_t next)
{
    uint8_t *d = mem + DESC + i * 16;
    memcpy(d, &addr, 8); memcpy(d + 8, &len, 4);
    memcpy(d + 12, &flags, 2); memcpy(d + 14, &next, 2);
}

static uint16_t avail_idx;

/* Publish a command and let the device answer it. Returns the response
   type the device wrote into the writable descriptor. */
static uint32_t submit(slop_vgpu_t *g, slop_virtq *q,
                       const void *cmd, size_t len, size_t resp_room)
{
    memcpy(mem + CMDBUF, cmd, len);
    memset(mem + RESPBUF, 0xEE, resp_room);
    put_desc(0, CMDBUF, (uint32_t)len, SLOP_VRING_DESC_F_NEXT, 1);
    put_desc(1, RESPBUF, (uint32_t)resp_room, SLOP_VRING_DESC_F_WRITE, 0);
    *(uint16_t *)(mem + AVAIL + 4 + (avail_idx % QNUM) * 2) = 0;
    avail_idx++;
    *(uint16_t *)(mem + AVAIL + 2) = avail_idx;

    int n = slop_vgpu_poll(g, q);
    if (n < 1) {
        printf("FAIL: poll handled %d commands\n", n);
        fails++;
        return 0;
    }
    uint32_t t;
    memcpy(&t, mem + RESPBUF, 4);
    return t;
}

/* a virtio_gpu_ctrl_hdr is 24 bytes */
static size_t hdr(uint8_t *b, uint32_t type)
{
    memset(b, 0, 24);
    memcpy(b, &type, 4);
    return 24;
}

int main(void)
{
    uint8_t cmd[512];
    slop_virtq q;
    slop_vgpu_t *g;

    CHECK(slop_virtq_init(&q, &MEM, QNUM, DESC, AVAIL, USED) == 0, "virtq init");
    g = slop_vgpu_new(&MEM, SCR_W, SCR_H, on_damage, NULL);
    CHECK(g != NULL, "vgpu_new");
    if (!g) return 1;

    /* --- DISPLAY_INFO: the guest sizes itself from this --- */
    size_t n = hdr(cmd, 0x0100);
    uint32_t t = submit(g, &q, cmd, n, 24 + 16 * 24);
    CHECK(t == 0x1101, "display info resp %08x", t);
    uint32_t pm[6];
    memcpy(pm, mem + RESPBUF + 24, sizeof(pm));
    CHECK(pm[2] == SCR_W && pm[3] == SCR_H,
          "display info says %ux%u, wanted %dx%d", pm[2], pm[3], SCR_W, SCR_H);
    CHECK(pm[4] == 1, "pmode 0 not enabled");

    /* --- CREATE_2D, B8G8R8X8 --- */
    n = hdr(cmd, 0x0101);
    uint32_t c2d[4] = { RES_ID, 2 /* B8G8R8X8 */, SCR_W, SCR_H };
    memcpy(cmd + n, c2d, sizeof(c2d)); n += sizeof(c2d);
    t = submit(g, &q, cmd, n, 24);
    CHECK(t == 0x1100, "create_2d resp %08x", t);

    /* a second create with the same id must be refused */
    t = submit(g, &q, cmd, n, 24);
    CHECK(t == 0x1204, "duplicate create_2d resp %08x, wanted INVALID_PARAM", t);

    /* --- ATTACH_BACKING, two segments, split mid-row --- */
    size_t total = (size_t)SCR_W * SCR_H * 4;
    size_t seg0 = 700;                    /* not a multiple of the row size */
    size_t seg1 = total - seg0;
    n = hdr(cmd, 0x0106);
    uint32_t ab[2] = { RES_ID, 2 };
    memcpy(cmd + n, ab, sizeof(ab)); n += sizeof(ab);
    struct { uint64_t a; uint32_t l; uint32_t pad; } e0 = { BACK0, (uint32_t)seg0, 0 };
    struct { uint64_t a; uint32_t l; uint32_t pad; } e1 = { BACK1, (uint32_t)seg1, 0 };
    memcpy(cmd + n, &e0, 16); n += 16;
    memcpy(cmd + n, &e1, 16); n += 16;
    t = submit(g, &q, cmd, n, 24);
    CHECK(t == 0x1100, "attach_backing resp %08x", t);

    /* --- the guest paints: red top-left pixel, green at (3,2) --- */
    {
        uint32_t *img = malloc(total);
        for (size_t i = 0; i < total / 4; i++)
            img[i] = 0x00000040;
        img[0] = 0x00FF0000;                       /* red   */
        img[2 * SCR_W + 3] = 0x0000FF00;           /* green */
        memcpy(mem + BACK0, img, seg0);
        memcpy(mem + BACK1, (uint8_t *)img + seg0, seg1);
        free(img);
    }

    /* --- TRANSFER_TO_HOST_2D of the whole thing --- */
    n = hdr(cmd, 0x0105);
    uint32_t rect[4] = { 0, 0, SCR_W, SCR_H };
    uint64_t off = 0;
    uint32_t rid = RES_ID, pad = 0;
    memcpy(cmd + n, rect, 16); n += 16;
    memcpy(cmd + n, &off, 8);  n += 8;
    memcpy(cmd + n, &rid, 4);  n += 4;
    memcpy(cmd + n, &pad, 4);  n += 4;
    t = submit(g, &q, cmd, n, 24);
    CHECK(t == 0x1100, "transfer resp %08x", t);

    /* nothing should be on the screen yet: no scanout, no flush */
    const uint32_t *fb = slop_vgpu_framebuffer(g);
    CHECK(fb[0] == 0, "framebuffer changed before SET_SCANOUT/FLUSH");
    CHECK(dmg_calls == 0, "damage fired before a flush");

    /* --- SET_SCANOUT --- */
    n = hdr(cmd, 0x0103);
    uint32_t sid = 0;
    memcpy(cmd + n, rect, 16); n += 16;
    memcpy(cmd + n, &sid, 4);  n += 4;
    memcpy(cmd + n, &rid, 4);  n += 4;
    t = submit(g, &q, cmd, n, 24);
    CHECK(t == 0x1100, "set_scanout resp %08x", t);

    /* --- FLUSH a sub-rectangle: only that part should appear --- */
    n = hdr(cmd, 0x0104);
    uint32_t sub[4] = { 0, 0, 8, 4 };
    memcpy(cmd + n, sub, 16); n += 16;
    memcpy(cmd + n, &rid, 4); n += 4;
    memcpy(cmd + n, &pad, 4); n += 4;
    t = submit(g, &q, cmd, n, 24);
    CHECK(t == 0x1100, "flush resp %08x", t);
    CHECK(dmg_calls == 1, "damage called %d times", dmg_calls);
    CHECK(dmg_x == 0 && dmg_y == 0 && dmg_w == 8 && dmg_h == 4,
          "damage %d,%d %dx%d, wanted 0,0 8x4", dmg_x, dmg_y, dmg_w, dmg_h);
    CHECK(fb[0] == 0x00FF0000, "top-left is %06x, wanted ff0000", fb[0]);
    CHECK(fb[2 * SCR_W + 3] == 0x0000FF00,
          "(3,2) is %06x, wanted 00ff00 -- the split backing lost a row",
          fb[2 * SCR_W + 3]);
    /* outside the flushed rectangle nothing moved */
    CHECK(fb[10 * SCR_W + 10] == 0,
          "pixel outside the flushed rect changed: %06x", fb[10 * SCR_W + 10]);

    /* --- a flush of the rest brings the background over --- */
    n = hdr(cmd, 0x0104);
    memcpy(cmd + n, rect, 16); n += 16;
    memcpy(cmd + n, &rid, 4);  n += 4;
    memcpy(cmd + n, &pad, 4);  n += 4;
    t = submit(g, &q, cmd, n, 24);
    CHECK(t == 0x1100, "full flush resp %08x", t);
    CHECK(fb[10 * SCR_W + 10] == 0x40, "background is %06x, wanted 40",
          fb[10 * SCR_W + 10]);

    /* --- PACKED C8: indices plus a palette, expanded and scaled here ---
     *
     * Written across the split backing like the pixels above (the
     * palette alone is longer than the first segment). A 4x3 block at
     * (2,1), scale 2, lands at (4,2) 8x6; the guest only flushes the rows
     * the packed data took, so the damage has to grow to cover the frame.
     */
    {
        size_t len = 784 + 12;
        uint8_t *pk = calloc(1, len);
        memcpy(pk, "SC8P", 4);
        pk[5] = 2; pk[7] = 1; pk[9] = 4; pk[11] = 3; pk[12] = 2;
        pk[16 + 5 * 3] = 0x12; pk[16 + 5 * 3 + 1] = 0x34; pk[16 + 5 * 3 + 2] = 0x56;
        pk[16 + 9 * 3] = 0xAB; pk[16 + 9 * 3 + 1] = 0xCD; pk[16 + 9 * 3 + 2] = 0xEF;
        for (int i = 0; i < 12; i++)
            pk[784 + i] = 5;
        pk[784 + 4 * 2 + 3] = 9;            /* bottom-right source pixel */
        memcpy(mem + BACK0, pk, seg0);
        memcpy(mem + BACK1, pk + seg0, len - seg0);

        uint32_t r1[4] = { 0, 0, SCR_W, 1 };
        n = hdr(cmd, 0x0105);
        memcpy(cmd + n, r1, 16);   n += 16;
        memcpy(cmd + n, &off, 8);  n += 8;
        memcpy(cmd + n, &rid, 4);  n += 4;
        memcpy(cmd + n, &pad, 4);  n += 4;
        t = submit(g, &q, cmd, n, 24);
        CHECK(t == 0x1100, "packed transfer resp %08x", t);

        dmg_calls = 0;
        n = hdr(cmd, 0x0104);
        memcpy(cmd + n, r1, 16);   n += 16;
        memcpy(cmd + n, &rid, 4);  n += 4;
        memcpy(cmd + n, &pad, 4);  n += 4;
        t = submit(g, &q, cmd, n, 24);
        CHECK(t == 0x1100, "packed flush resp %08x", t);
        CHECK(dmg_calls == 1 && dmg_x == 0 && dmg_y == 0 &&
              dmg_w == SCR_W && dmg_h == 8,
              "packed damage %d,%d %dx%d, wanted 0,0 %dx8",
              dmg_x, dmg_y, dmg_w, dmg_h, SCR_W);
        CHECK(fb[2 * SCR_W + 4] == 0x123456 && fb[7 * SCR_W + 11] == 0xABCDEF &&
              fb[6 * SCR_W + 10] == 0xABCDEF && fb[5 * SCR_W + 9] == 0x123456,
              "packed pixels %06x %06x %06x %06x", fb[2 * SCR_W + 4],
              fb[7 * SCR_W + 11], fb[6 * SCR_W + 10], fb[5 * SCR_W + 9]);
        CHECK(fb[1 * SCR_W + 4] == 0x40 && fb[2 * SCR_W + 12] == 0x40 &&
              fb[8 * SCR_W + 4] == 0x40,
              "packed frame spilled: %06x %06x %06x", fb[1 * SCR_W + 4],
              fb[2 * SCR_W + 12], fb[8 * SCR_W + 4]);
        /* the header's own bytes were not painted as pixels */
        CHECK(fb[0] == 0x00FF0000, "row 0 painted from the packed bytes: %06x",
              fb[0]);

        /* the rest of the backing is frames now, not pixels: a transfer
           that misses the header changes nothing */
        uint32_t r2[4] = { 0, 10, SCR_W, 4 };
        uint64_t off2 = (uint64_t)10 * SCR_W * 4;
        n = hdr(cmd, 0x0105);
        memcpy(cmd + n, r2, 16);   n += 16;
        memcpy(cmd + n, &off2, 8); n += 8;
        memcpy(cmd + n, &rid, 4);  n += 4;
        memcpy(cmd + n, &pad, 4);  n += 4;
        t = submit(g, &q, cmd, n, 24);
        CHECK(t == 0x1100, "transfer below a packed frame resp %08x", t);
        n = hdr(cmd, 0x0104);
        memcpy(cmd + n, r2, 16);   n += 16;
        memcpy(cmd + n, &rid, 4);  n += 4;
        memcpy(cmd + n, &pad, 4);  n += 4;
        submit(g, &q, cmd, n, 24);
        CHECK(fb[10 * SCR_W + 10] == 0x40,
              "a packed resource's backing was painted as pixels: %06x",
              fb[10 * SCR_W + 10]);

        /* a frame that does not fit the resource is refused */
        pk[12] = 9;
        memcpy(mem + BACK0, pk, seg0);
        n = hdr(cmd, 0x0105);
        memcpy(cmd + n, r1, 16);   n += 16;
        memcpy(cmd + n, &off, 8);  n += 8;
        memcpy(cmd + n, &rid, 4);  n += 4;
        memcpy(cmd + n, &pad, 4);  n += 4;
        t = submit(g, &q, cmd, n, 24);
        CHECK(t == 0x1204, "oversized packed frame resp %08x", t);
        memset(mem + BACK0, 0, seg0);       /* leave no header behind */
        free(pk);
        printf("  ok   packed C8 expands, scales and damages what it said\n");
    }

    /* --- a bad resource id is an error, not a crash --- */
    n = hdr(cmd, 0x0104);
    uint32_t bad = 999;
    memcpy(cmd + n, rect, 16); n += 16;
    memcpy(cmd + n, &bad, 4);  n += 4;
    memcpy(cmd + n, &pad, 4);  n += 4;
    t = submit(g, &q, cmd, n, 24);
    CHECK(t == 0x1202, "flush of a bogus resource resp %08x", t);

    /* --- a transfer rectangle outside the resource is refused --- */
    n = hdr(cmd, 0x0105);
    uint32_t huge[4] = { 0, 0, SCR_W * 4, SCR_H * 4 };
    memcpy(cmd + n, huge, 16); n += 16;
    memcpy(cmd + n, &off, 8);  n += 8;
    memcpy(cmd + n, &rid, 4);  n += 4;
    memcpy(cmd + n, &pad, 4);  n += 4;
    t = submit(g, &q, cmd, n, 24);
    CHECK(t == 0x1204, "oversized transfer resp %08x", t);

    /* --- an unknown command gets ERR_UNSPEC, and the queue keeps going --- */
    n = hdr(cmd, 0x0999);
    t = submit(g, &q, cmd, n, 24);
    CHECK(t == 0x1200, "unknown command resp %08x", t);

    /* --- UNREF clears the scanout so nothing points at freed pixels --- */
    n = hdr(cmd, 0x0102);
    memcpy(cmd + n, &rid, 4); n += 4;
    memcpy(cmd + n, &pad, 4); n += 4;
    t = submit(g, &q, cmd, n, 24);
    CHECK(t == 0x1100, "unref resp %08x", t);
    n = hdr(cmd, 0x0104);
    memcpy(cmd + n, rect, 16); n += 16;
    memcpy(cmd + n, &rid, 4);  n += 4;
    memcpy(cmd + n, &pad, 4);  n += 4;
    t = submit(g, &q, cmd, n, 24);
    CHECK(t == 0x1202, "flush after unref resp %08x", t);

    /* --- a chain with no room for the response ------------------
     *
     * The guest waits on that descriptor FOR EVER, and from outside it
     * is indistinguishable from a guest that stopped sending commands.
     * Ignoring the failure would leave silence as the only evidence, so
     * it is counted.
     */
    if (slop_vgpu_push_failures(g) != 0) {
        printf("FAIL: push failures before we caused any\n");
        fails++;
    }
    {
        uint8_t b[64];
        size_t n = hdr(b, 0x0100);           /* GET_DISPLAY_INFO, 408 B */
        submit(g, &q, b, n, 8);              /* ...into 8 bytes */
        if (slop_vgpu_push_failures(g) != 1) {
            printf("FAIL: a response that did not fit was not counted "
                   "(%u)\n", slop_vgpu_push_failures(g));
            fails++;
        } else {
            printf("  ok   a response with nowhere to go is counted, "
                   "not dropped in silence\n");
        }
    }

    /* --- A FENCED COMMAND COMES BACK FENCED ------------------------
     *
     * If the request sets VIRTIO_GPU_FLAG_FENCE the response must set
     * it too and echo fence_id. The guest signals its dma_fence only on
     * seeing that flag, and an unsignalled fence blocks the NEXT atomic
     * commit for ever -- so the screen paints once and then freezes,
     * with every counter still looking healthy: from the host, the
     * guest's DRM driver has simply stopped flipping.
     */
    {
        uint8_t b[64];
        uint32_t fl;
        uint64_t fid;
        size_t n = hdr(b, 0x0104);          /* RESOURCE_FLUSH */
        uint32_t one = 1;                   /* VIRTIO_GPU_FLAG_FENCE */
        uint64_t want = 0x0123456789abcdefULL;

        memcpy(b + 4, &one, 4);             /* hdr.flags */
        memcpy(b + 8, &want, 8);            /* hdr.fence_id */
        memset(b + 24, 0, 24);
        n = 24 + 24;
        submit(g, &q, b, n, 24);
        memcpy(&fl, mem + RESPBUF + 4, 4);
        memcpy(&fid, mem + RESPBUF + 8, 8);
        if (!(fl & 1) || fid != want) {
            printf("FAIL: fenced request answered with flags=%08x "
                   "fence=%016llx, wanted the fence echoed\n",
                   fl, (unsigned long long)fid);
            fails++;
        } else {
            printf("  ok   a fenced command is answered with its fence, so "
                   "the guest can signal and commit again\n");
        }
    }

    /* --- a refusal is counted, so "busy" and "useless" differ ------ */
    {
        uint8_t b[64];
        unsigned before = slop_vgpu_refusals(g);
        size_t n = hdr(b, 0x0105);           /* TRANSFER_TO_HOST_2D... */
        memset(b + 24, 0, 32);               /* ...for a resource that */
        n = 24 + 32;                         /*    does not exist      */
        submit(g, &q, b, n, 24);
        if (slop_vgpu_refusals(g) != before + 1) {
            printf("FAIL: a refused command was not counted\n");
            fails++;
        } else {
            printf("  ok   a refused command is counted, so a backend that "
                   "answers everything with an error cannot pass for a busy "
                   "one\n");
        }
    }

    /* ================================================================
     * THE VECTORED PATH AGAINST THE SCALAR ONE
     *
     * TWO FRESH DEVICES, IDENTICAL COMMAND SEQUENCES, one on scalar
     * memory ops and one on vectored. Comparing against `g` above does
     * not work: the scanout framebuffer is only written by FLUSH, `g` has
     * had a whole test run against it, and any difference would be the
     * test's, not the device's.
     * ================================================================ */
    printf("== read_many: the vectored path a DMA-capable host takes\n");
    {
        size_t px = (size_t)SCR_W * SCR_H * 4;
        uint32_t *want = malloc(px);
        CHECK(want != NULL, "malloc");

        /* seg0 is a parameter because the two things being asked are
           different. A backing split at 700 bytes is pathological on
           purpose and proves the device copes; a backing split on PAGE
           boundaries is what a guest actually hands over, and is the
           only one whose alignment says anything about hardware. */
        for (int pass = 0; pass < 2 && want; pass++) {
            size_t split = pass ? 4096 : 700;
            const char *what = pass ? "page-aligned segments"
                                    : "segments split mid-row";

            for (int vec = 0; vec < 2; vec++) {
                slop_virtq qq;
                slop_virtq_mem *M = vec ? &MEM_V : &MEM;
                /* a fresh ring, as a driver hands one over: zeroed BEFORE
                   the device takes it (init resumes from used.idx) */
                memset(mem + USED, 0, 4096);
                memset(mem + AVAIL, 0, 4096);
                CHECK(slop_virtq_init(&qq, M, QNUM, DESC, AVAIL, USED) == 0,
                      "virtq init");
                slop_vgpu_t *d = slop_vgpu_new(M, SCR_W, SCR_H, on_damage,
                                               NULL);
                CHECK(d != NULL, "vgpu_new");
                if (!d) continue;

                avail_idx = 0;
                memset(mem + USED, 0, 4096);
                memset(mem + AVAIL, 0, 4096);
                nrun = nbatch = 0; rec_on = vec;

                size_t m = hdr(cmd, 0x0101);
                uint32_t c[4] = { RES_ID, 2, SCR_W, SCR_H };
                memcpy(cmd + m, c, sizeof(c)); m += sizeof(c);
                CHECK(submit(d, &qq, cmd, m, 24) == 0x1100, "create_2d");

                m = hdr(cmd, 0x0106);
                uint32_t ab2[2] = { RES_ID, 2 };
                memcpy(cmd + m, ab2, sizeof(ab2)); m += sizeof(ab2);
                struct { uint64_t a; uint32_t l; uint32_t pad; } s0 =
                    { BACK0, (uint32_t)split, 0 };
                struct { uint64_t a; uint32_t l; uint32_t pad; } s1 =
                    { BACK1, (uint32_t)(total - split), 0 };
                memcpy(cmd + m, &s0, 16); m += 16;
                memcpy(cmd + m, &s1, 16); m += 16;
                CHECK(submit(d, &qq, cmd, m, 24) == 0x1100, "attach_backing");

                m = hdr(cmd, 0x0105);            /* TRANSFER, full width */
                uint32_t tr[8] = { 0, 0, SCR_W, SCR_H, 0, 0, RES_ID, 0 };
                memcpy(cmd + m, tr, sizeof(tr)); m += sizeof(tr);
                CHECK(submit(d, &qq, cmd, m, 24) == 0x1100, "transfer");
                rec_on = 0;

                m = hdr(cmd, 0x0103);            /* SET_SCANOUT */
                uint32_t sc[6] = { 0, 0, SCR_W, SCR_H, 0, RES_ID };
                memcpy(cmd + m, sc, sizeof(sc)); m += sizeof(sc);
                CHECK(submit(d, &qq, cmd, m, 24) == 0x1100, "set_scanout");

                m = hdr(cmd, 0x0104);            /* FLUSH */
                /* rect + resource_id + PADDING = 24 bytes. At 20 the
                   device refuses with INVALID_PARAM, both framebuffers
                   stay blank, and the image comparison below passes by
                   comparing two screens of zeros. */
                uint32_t fl[6] = { 0, 0, SCR_W, SCR_H, RES_ID, 0 };
                memcpy(cmd + m, fl, sizeof(fl)); m += sizeof(fl);
                CHECK(submit(d, &qq, cmd, m, 24) == 0x1100, "flush");

                const uint32_t *fb = slop_vgpu_framebuffer(d);
                CHECK(fb != NULL, "framebuffer");
                if (fb) {
                    if (!vec) {
                        memcpy(want, fb, px);
                    } else {
                        CHECK(memcmp(fb, want, px) == 0,
                              "%s: the VECTORED path produced a different "
                              "image from the scalar one", what);
                    }
                }

                if (vec) {
                    CHECK(nrun > 0,
                          "read_many was never called -- the vectored path "
                          "is still not being taken");
                    size_t covered = 0;
                    unsigned a8 = 0;
                    for (unsigned k = 0; k < nrun; k++) {
                        covered += runs[k].len;
                        if ((runs[k].gpa % 8) == 0 && (runs[k].len % 8) == 0)
                            a8++;
                    }
                    CHECK(covered == total,
                          "%s: the runs cover %zu bytes of a %zu-byte "
                          "transfer -- a gap is a band of stale pixels",
                          what, covered, total);
                    printf("       %-24s %u run(s), %u batch(es), "
                           "%u/%u 8-aligned\n", what, nrun, nbatch, a8, nrun);
                    /* ONLY the realistic layout gets an assertion. A
                       DMA engine that wants 8-byte alignment refuses an
                       unaligned run and the host falls back to a slower
                       path, so on page-shaped segments -- what a guest
                       hands over -- every run must qualify or the
                       scanout is slow for a reason nobody will look
                       for. */
                    if (pass)
                        CHECK(a8 == nrun,
                              "page-aligned segments still produced runs "
                              "the DMA engine will refuse");
                }
                slop_vgpu_free(d);
            }
        }

        /* A PARTIAL-WIDTH rectangle at an odd column: a cursor blink or
           one character. Reported, not asserted -- unaligned runs are
           inherent to the geometry, and how much of a real session looks
           like this is for a host to measure. */
        {
            slop_virtq qq;
            memset(mem + USED, 0, 4096);
            memset(mem + AVAIL, 0, 4096);
            CHECK(slop_virtq_init(&qq, &MEM_V, QNUM, DESC, AVAIL, USED) == 0,
                  "virtq init");
            slop_vgpu_t *d = slop_vgpu_new(&MEM_V, SCR_W, SCR_H, NULL, NULL);
            if (d) {
                avail_idx = 0;
                memset(mem + USED, 0, 4096);
                memset(mem + AVAIL, 0, 4096);
                size_t m = hdr(cmd, 0x0101);
                uint32_t c[4] = { RES_ID, 2, SCR_W, SCR_H };
                memcpy(cmd + m, c, sizeof(c)); m += sizeof(c);
                submit(d, &qq, cmd, m, 24);
                m = hdr(cmd, 0x0106);
                uint32_t ab2[2] = { RES_ID, 1 };
                memcpy(cmd + m, ab2, sizeof(ab2)); m += sizeof(ab2);
                struct { uint64_t a; uint32_t l; uint32_t pad; } s0 =
                    { BACK0, (uint32_t)total, 0 };
                memcpy(cmd + m, &s0, 16); m += 16;
                submit(d, &qq, cmd, m, 24);

                nrun = nbatch = 0; rec_on = 1;
                m = hdr(cmd, 0x0105);
                uint32_t tr2[8] = { 1, 1, 3, 2, 0, 0, RES_ID, 0 };
                tr2[4] = (1u * SCR_W + 1u) * 4u;   /* y*stride + x*4 */
                memcpy(cmd + m, tr2, sizeof(tr2)); m += sizeof(tr2);
                submit(d, &qq, cmd, m, 24);
                rec_on = 0;
                unsigned a8 = 0;
                for (unsigned k = 0; k < nrun; k++)
                    if ((runs[k].gpa % 8) == 0 && (runs[k].len % 8) == 0)
                        a8++;
                printf("       %-24s %u run(s), %u/%u 8-aligned%s\n",
                       "3x2 rect at (1,1)", nrun, a8, nrun,
                       a8 == nrun ? "" : "  <- unaligned: no DMA for these");
                slop_vgpu_free(d);
            }
        }
        free(want);
    }

    slop_vgpu_free(g);
    if (fails) {
        printf("tb_vgpu: %d failure(s)\n", fails);
        return 1;
    }
    printf("tb_vgpu ok\n");
    return 0;
}
