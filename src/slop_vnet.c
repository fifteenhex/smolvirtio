// SPDX-License-Identifier: GPL-3.0-or-later
/* slop_vnet.c - see slop_vnet.h. */

#include "slop_vnet.h"

#include <stdlib.h>
#include <string.h>

#define VIRTIO_NET_F_MAC 5
#define HDR_LEN 12              /* virtio_net_hdr_v1 */
#define BACKLOG 64              /* frames held for want of rx buffers */

struct slop_vnet {
    slop_virtq_mem mem;
    uint8_t        mac[6];
    slop_vnet_port port;
    /* Frames the port produced while the guest had no buffer posted.
       Held rather than dropped at once, because a guest that is slow to
       refill -- a slow soft CPU, say -- would otherwise lose the second
       frame of every burst. */
    uint8_t        (*held)[HDR_LEN + SLOP_VNET_FRAME_MAX];
    size_t         held_len[BACKLOG];
    unsigned       held_h, held_n;
    slop_vnet_stats_t st;
};

slop_vnet_t *slop_vnet_new(const slop_virtq_mem *mem, const uint8_t mac[6],
                           const slop_vnet_port *port)
{
    slop_vnet_t *n = calloc(1, sizeof(*n));
    if (!n)
        return NULL;
    n->held = calloc(BACKLOG, sizeof(*n->held));
    if (!n->held) {
        free(n);
        return NULL;
    }
    n->mem = *mem;
    memcpy(n->mac, mac, 6);
    n->port = *port;
    return n;
}

void slop_vnet_free(slop_vnet_t *n)
{
    if (!n)
        return;
    free(n->held);
    free(n);
}

void slop_vnet_present(slop_vnet_t *n, slop_vtransport *t)
{
    /* virtio_net_config: mac[6], then status/max pairs behind features
       not offered. */
    slop_vtransport_config(t, 0, n->mac, 6);
    slop_vtransport_present(t, SLOP_VIRTIO_ID_NET, 0x554d4551,
                       1u << VIRTIO_NET_F_MAC, 256);
}

static int do_tx(slop_vnet_t *n, slop_virtq *tx)
{
    int moved = 0;
    for (;;) {
        slop_virtq_chain c;
        int r = slop_virtq_pop(tx, &c);
        if (r == 0)
            break;
        if (r < 0)
            return -1;
        if (c.in_len > HDR_LEN) {
            size_t len = c.in_len - HDR_LEN;
            if (n->port.send(n->port.user, c.in + HDR_LEN, len) < 0) {
                n->st.tx_dropped++;
            } else {
                n->st.tx_frames++;
                n->st.tx_bytes += len;
            }
        }
        r = slop_virtq_push(tx, &c, NULL, 0);
        slop_virtq_chain_free(&c);
        if (r < 0)
            return -1;
        moved++;
    }
    return moved;
}

static int do_rx(slop_vnet_t *n, slop_virtq *rx)
{
    int moved = 0;

    /* Pull whatever the port has into the backlog first; what does not
       fit is dropped and counted. */
    for (;;) {
        uint8_t *slot;
        if (n->held_n == BACKLOG) {
            uint8_t junk[SLOP_VNET_FRAME_MAX];
            if (n->port.recv(n->port.user, junk, sizeof junk) > 0) {
                n->st.rx_dropped++;
                continue;
            }
            break;
        }
        slot = n->held[(n->held_h + n->held_n) % BACKLOG];
        memset(slot, 0, HDR_LEN);
        ssize_t got = n->port.recv(n->port.user, slot + HDR_LEN,
                                   SLOP_VNET_FRAME_MAX);
        if (got <= 0)
            break;
        n->held_len[(n->held_h + n->held_n) % BACKLOG] = HDR_LEN + (size_t)got;
        n->held_n++;
    }

    while (rx && n->held_n) {
        slop_virtq_chain c;
        int r = slop_virtq_pop(rx, &c);
        if (r == 0)
            break;                  /* no buffer posted: keep holding */
        if (r < 0)
            return -1;
        uint8_t *f = n->held[n->held_h];
        size_t len = n->held_len[n->held_h];
        if (len > c.out_len) {
            /* The guest posted a buffer too small for a frame, which
               without mergeable buffers it should not. Return it empty
               and drop the frame. */
            r = slop_virtq_push(rx, &c, NULL, 0);
            n->st.rx_dropped++;
        } else {
            r = slop_virtq_push(rx, &c, f, len);
            n->st.rx_frames++;
            n->st.rx_bytes += len - HDR_LEN;
        }
        slop_virtq_chain_free(&c);
        if (r < 0)
            return -1;
        n->held_h = (n->held_h + 1) % BACKLOG;
        n->held_n--;
        moved++;
    }
    return moved;
}

int slop_vnet_poll(slop_vnet_t *n, slop_virtq *rx, slop_virtq *tx)
{
    int a = 0, b;
    if (tx) {
        a = do_tx(n, tx);
        if (a < 0)
            return -1;
    }
    b = do_rx(n, rx);
    if (b < 0)
        return -1;
    return a + b;
}

void slop_vnet_stats(const slop_vnet_t *n, slop_vnet_stats_t *s)
{
    *s = n->st;
}

/* ------------------------------------------------------------------ */
/* The pretend host.                                                   */
/* ------------------------------------------------------------------ */
#define STUB_Q 32

struct stub {
    slop_vnet_port port;          /* first: the handle is this */
    uint8_t  ip[4], mac[6];
    uint8_t  q[STUB_Q][SLOP_VNET_FRAME_MAX];
    size_t   qlen[STUB_Q];
    unsigned qh, qn;
    uint64_t disc_bytes, disc_dgrams;
};

static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }

/* The Internet checksum over `len` bytes, folded, not inverted. */
static uint32_t csum_add(uint32_t s, const uint8_t *p, size_t len)
{
    while (len > 1) { s += be16(p); p += 2; len -= 2; }
    if (len) s += (uint32_t)p[0] << 8;
    return s;
}
static uint16_t csum_fold(uint32_t s)
{
    while (s >> 16) s = (s & 0xffff) + (s >> 16);
    return (uint16_t)~s;
}

static uint8_t *stub_out(struct stub *s, size_t len)
{
    if (s->qn == STUB_Q || len > SLOP_VNET_FRAME_MAX)
        return NULL;
    unsigned i = (s->qh + s->qn) % STUB_Q;
    s->qlen[i] = len;
    s->qn++;
    return s->q[i];
}

/* An IPv4 reply to frame `f`, with `plen` bytes of L4 payload already
   in place after the IP header; swaps the addresses, fixes the IP
   checksum. Returns the frame length. */
static size_t ip_reply(struct stub *s, uint8_t *o, const uint8_t *f, size_t l4len)
{
    memcpy(o, f + 6, 6);                      /* to: whoever sent it */
    memcpy(o + 6, s->mac, 6);
    put16(o + 12, 0x0800);
    uint8_t *ip = o + 14;
    ip[0] = 0x45; ip[1] = 0;
    put16(ip + 2, (uint16_t)(20 + l4len));
    put16(ip + 4, 0); put16(ip + 6, 0);
    ip[8] = 64; ip[9] = f[14 + 9];
    put16(ip + 10, 0);
    memcpy(ip + 12, s->ip, 4);
    memcpy(ip + 16, f + 14 + 12, 4);
    put16(ip + 10, csum_fold(csum_add(0, ip, 20)));
    return 14 + 20 + l4len;
}

static int stub_send(void *user, const void *frame, size_t len)
{
    struct stub *s = user;
    const uint8_t *f = frame;
    if (len < 14)
        return 0;
    uint16_t et = be16(f + 12);

    if (et == 0x0806 && len >= 42 && be16(f + 20) == 1 &&
        !memcmp(f + 38, s->ip, 4)) {             /* ARP who-has us */
        uint8_t *o = stub_out(s, 42);
        if (!o) return 0;
        memcpy(o, f + 6, 6);
        memcpy(o + 6, s->mac, 6);
        put16(o + 12, 0x0806);
        memcpy(o + 14, f + 14, 6);               /* htype, ptype, hlen, plen */
        put16(o + 20, 2);                        /* reply */
        memcpy(o + 22, s->mac, 6);
        memcpy(o + 28, s->ip, 4);
        memcpy(o + 32, f + 22, 10);              /* their mac and ip */
        return 0;
    }
    if (et != 0x0800 || len < 34 || (f[14] >> 4) != 4 ||
        memcmp(f + 14 + 16, s->ip, 4))
        return 0;
    size_t ihl = (size_t)(f[14] & 15) * 4;
    size_t tot = be16(f + 16);
    if (ihl < 20 || tot < ihl || 14 + tot > len)
        return 0;
    const uint8_t *l4 = f + 14 + ihl;
    size_t l4len = tot - ihl;

    if (f[14 + 9] == 1 && l4len >= 8 && l4[0] == 8) {   /* echo request */
        uint8_t *o = stub_out(s, 14 + 20 + l4len);
        if (!o) return 0;
        uint8_t *ic = o + 34;
        memcpy(ic, l4, l4len);
        ic[0] = 0;                                       /* echo reply */
        put16(ic + 2, 0);
        put16(ic + 2, csum_fold(csum_add(0, ic, l4len)));
        ip_reply(s, o, f, l4len);
        return 0;
    }
    if (f[14 + 9] == 17 && l4len >= 8) {
        uint16_t dport = be16(l4 + 2);
        if (dport == 9) {
            s->disc_bytes += l4len - 8;
            s->disc_dgrams++;
        } else if (dport == 7) {
            uint8_t *o = stub_out(s, 14 + 20 + l4len);
            if (!o) return 0;
            uint8_t *u = o + 34;
            memcpy(u, l4, l4len);
            put16(u, dport);                 /* swap the ports */
            put16(u + 2, be16(l4));
            put16(u + 6, 0);                 /* checksum optional in v4 */
            ip_reply(s, o, f, l4len);
        }
    }
    return 0;
}

static ssize_t stub_recv(void *user, void *buf, size_t cap)
{
    struct stub *s = user;
    if (!s->qn)
        return 0;
    size_t len = s->qlen[s->qh];
    if (len > cap)
        len = cap;
    memcpy(buf, s->q[s->qh], len);
    s->qh = (s->qh + 1) % STUB_Q;
    s->qn--;
    return (ssize_t)len;
}

slop_vnet_port *slop_vnet_stub_port(const uint8_t ip[4], const uint8_t mac[6])
{
    struct stub *s = calloc(1, sizeof(*s));
    if (!s)
        return NULL;
    memcpy(s->ip, ip, 4);
    memcpy(s->mac, mac, 6);
    s->port.send = stub_send;
    s->port.recv = stub_recv;
    s->port.user = s;
    return &s->port;
}

void slop_vnet_stub_free(slop_vnet_port *p)
{
    free(p);
}

void slop_vnet_stub_discarded(const slop_vnet_port *p, uint64_t *bytes,
                              uint64_t *dgrams)
{
    const struct stub *s = (const struct stub *)p;
    if (bytes) *bytes = s->disc_bytes;
    if (dgrams) *dgrams = s->disc_dgrams;
}
