// SPDX-License-Identifier: GPL-3.0-or-later
/* tb_virtq.c - drive slop_virtq from the guest side, in a fake memory.
 *
 * Builds real rings by hand, so the test agrees with the spec rather
 * than with the implementation. The malformed cases matter as much as
 * the good one: the descriptors come from a guest, and a guest that has
 * fallen over must not take the host with it.
 */
#include "slop_virtq.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MEMSZ  (1 << 20)
#define QNUM   8
#define DESC   0x1000
#define AVAIL  0x2000
#define USED   0x3000
#define BUF    0x4000

static uint8_t mem[MEMSZ];
static int fails;

#define CHECK(c, ...) do { if (!(c)) { \
    printf("FAIL %s:%d: ", __func__, __LINE__); printf(__VA_ARGS__); \
    printf("\n"); fails++; } } while (0)

static int m_read(void *u, uint64_t gpa, void *dst, size_t len)
{
    (void)u;
    if (gpa + len > MEMSZ) return -1;
    memcpy(dst, mem + gpa, len);
    return 0;
}

static int m_write(void *u, uint64_t gpa, const void *src, size_t len)
{
    (void)u;
    if (gpa + len > MEMSZ) return -1;
    memcpy(mem + gpa, src, len);
    return 0;
}

static void put_desc(unsigned i, uint64_t addr, uint32_t len,
                     uint16_t flags, uint16_t next)
{
    uint8_t *d = mem + DESC + i * 16;
    memcpy(d, &addr, 8);
    memcpy(d + 8, &len, 4);
    memcpy(d + 12, &flags, 2);
    memcpy(d + 14, &next, 2);
}

static void avail_publish(unsigned slot, uint16_t head, uint16_t idx)
{
    *(uint16_t *)(mem + AVAIL + 4 + slot * 2) = head;
    *(uint16_t *)(mem + AVAIL + 2) = idx;
}

static slop_virtq_mem MEM = { m_read, m_write, NULL, NULL };

int main(void)
{
    slop_virtq q;
    slop_virtq_chain c;

    /* bad queue sizes are refused rather than half-working */
    CHECK(slop_virtq_init(&q, &MEM, 7, DESC, AVAIL, USED) < 0,
          "num=7 accepted, it is not a power of two");
    CHECK(slop_virtq_init(&q, &MEM, 0, DESC, AVAIL, USED) < 0, "num=0 accepted");
    CHECK(slop_virtq_init(&q, &MEM, QNUM, DESC, AVAIL, USED) == 0, "init failed");

    CHECK(slop_virtq_pending(&q) == 0, "pending on an empty queue");
    CHECK(slop_virtq_pop(&q, &c) == 0, "pop returned work from an empty queue");

    /* --- a two-descriptor chain: 6 bytes in, 16 bytes of room out --- */
    memcpy(mem + BUF, "hello!", 6);
    put_desc(0, BUF, 6, SLOP_VRING_DESC_F_NEXT, 1);
    put_desc(1, BUF + 0x100, 16, SLOP_VRING_DESC_F_WRITE, 0);
    avail_publish(0, 0, 1);

    CHECK(slop_virtq_pending(&q) == 1, "pending missed a published chain");
    CHECK(slop_virtq_pop(&q, &c) == 1, "pop found nothing");
    CHECK(c.in_len == 6, "in_len %zu, wanted 6", c.in_len);
    CHECK(c.in && memcmp(c.in, "hello!", 6) == 0, "readable half wrong");
    CHECK(c.out_len == 16, "out_len %zu, wanted 16", c.out_len);
    CHECK(c.out_nseg == 1, "out_nseg %u", c.out_nseg);
    CHECK(c.head == 0, "head %u", c.head);

    CHECK(slop_virtq_push(&q, &c, "WORLD", 5) == 0, "push failed");
    CHECK(memcmp(mem + BUF + 0x100, "WORLD", 5) == 0, "reply not written");
    CHECK(*(uint16_t *)(mem + USED + 2) == 1, "used idx not advanced");
    CHECK(*(uint32_t *)(mem + USED + 4) == 0, "used entry id wrong");
    CHECK(*(uint32_t *)(mem + USED + 8) == 5, "used entry len wrong");
    slop_virtq_chain_free(&c);

    CHECK(slop_virtq_pending(&q) == 0, "queue still pending after pop");

    /* --- writing more than the guest offered is refused --- */
    put_desc(2, BUF + 0x200, 4, SLOP_VRING_DESC_F_WRITE, 0);
    avail_publish(1, 2, 2);
    CHECK(slop_virtq_pop(&q, &c) == 1, "second pop failed");
    CHECK(slop_virtq_push(&q, &c, "toolong", 7) < 0,
          "push accepted 7 bytes into a 4 byte buffer");
    slop_virtq_chain_free(&c);

    /* --- a descriptor loop must not hang --- */
    put_desc(3, BUF, 4, SLOP_VRING_DESC_F_NEXT, 4);
    put_desc(4, BUF, 4, SLOP_VRING_DESC_F_NEXT, 3);   /* back to 3 */
    avail_publish(2, 3, 3);
    CHECK(slop_virtq_pop(&q, &c) == -1, "a descriptor loop was accepted");
    slop_virtq_chain_free(&c);

    /* --- an out-of-range buffer is the guest's fault, not a crash --- */
    put_desc(5, MEMSZ + 0x1000, 8, 0, 0);
    avail_publish(3, 5, 4);
    CHECK(slop_virtq_pop(&q, &c) == -1, "an out-of-range descriptor was read");
    slop_virtq_chain_free(&c);

    /* --- next past the end of the table --- */
    put_desc(6, BUF, 4, SLOP_VRING_DESC_F_NEXT, QNUM + 3);
    avail_publish(4, 6, 5);
    CHECK(slop_virtq_pop(&q, &c) == -1, "next beyond the table was followed");
    slop_virtq_chain_free(&c);

    /* --- INDIRECT is refused rather than mis-parsed --- */
    put_desc(7, BUF, 16, SLOP_VRING_DESC_F_INDIRECT, 0);
    avail_publish(5, 7, 6);
    CHECK(slop_virtq_pop(&q, &c) == -1, "INDIRECT accepted without negotiation");
    slop_virtq_chain_free(&c);

    /* --- the index wraps at 16 bits, not at the queue size --- */
    q.last_avail = 0xFFFF;
    *(uint16_t *)(mem + AVAIL + 2) = 0;      /* idx wrapped past 0xFFFF */
    put_desc(0, BUF, 6, 0, 0);
    *(uint16_t *)(mem + AVAIL + 4 + (0xFFFF % QNUM) * 2) = 0;
    CHECK(slop_virtq_pending(&q) == 1, "wrap at 0xffff not seen as pending");
    CHECK(slop_virtq_pop(&q, &c) == 1, "pop failed across the 16-bit wrap");
    slop_virtq_chain_free(&c);

    if (fails) {
        printf("tb_virtq: %d failure(s)\n", fails);
        return 1;
    }
    printf("tb_virtq ok\n");
    return 0;
}
