// SPDX-License-Identifier: GPL-3.0-or-later
/* slop_vnet.h - the host end of virtio-net, frames in and out of a port.
 *
 * Where the frames go is the caller's: a `slop_vnet_port` is two
 * callbacks, send one Ethernet frame and receive one if there is one.
 * A tap device, a UDP socket to another emulator, a packet capture --
 * all of them are a port. One is built in (slop_vnet_stub_port): a
 * pretend host that answers ARP and ping for one address and discards
 * or echoes UDP, which is enough to see the link work and to measure it
 * without root on the host.
 *
 * WHAT IS OFFERED: VIRTIO_NET_F_MAC and nothing else. No checksum
 * offload (the guest computes them), no GSO, no mergeable receive
 * buffers, no control queue -- so the guest posts receive buffers big
 * enough for a whole frame, and every frame is one chain. Queue 0 is
 * receive, queue 1 transmit. With VIRTIO_F_VERSION_1 the per-frame
 * header is virtio_net_hdr_v1, 12 bytes; it is stripped on transmit and
 * zeroes on receive.
 */
#ifndef SMOLVIRTIO_VNET_H
#define SMOLVIRTIO_VNET_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include "slop_virtq.h"
#include "slop_vtransport.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SLOP_VIRTIO_ID_NET 1
#define SLOP_VNET_RXQ 0
#define SLOP_VNET_TXQ 1
#define SLOP_VNET_FRAME_MAX 1514

typedef struct {
    /* Send one frame. Return 0, or -1 to count it dropped. */
    int     (*send)(void *user, const void *frame, size_t len);
    /* Receive one frame into `buf` (room for SLOP_VNET_FRAME_MAX),
       without blocking: its length, 0 if there is none. */
    ssize_t (*recv)(void *user, void *buf, size_t cap);
    void    *user;
} slop_vnet_port;

typedef struct slop_vnet slop_vnet_t;

slop_vnet_t *slop_vnet_new(const slop_virtq_mem *mem, const uint8_t mac[6],
                           const slop_vnet_port *port);
void slop_vnet_free(slop_vnet_t *n);

void slop_vnet_present(slop_vnet_t *n, slop_vtransport *t);

/* Move frames both ways. `rx`/`tx` may be NULL until the guest has set
   that queue up. Returns frames moved, or -1 if a ring is malformed. */
int slop_vnet_poll(slop_vnet_t *n, slop_virtq *rx, slop_virtq *tx);

/* Cumulative counters. */
typedef struct {
    uint64_t tx_frames, tx_bytes, rx_frames, rx_bytes;
    uint64_t rx_dropped;     /* arrived with no receive buffer posted */
    uint64_t tx_dropped;     /* the port refused it */
} slop_vnet_stats_t;
void slop_vnet_stats(const slop_vnet_t *n, slop_vnet_stats_t *s);

/*
 * The built-in pretend host: answers ARP for `ip` (network order bytes)
 * as `mac`, ICMP echo, UDP to port 7 (echo) and swallows UDP to port 9
 * (discard), counting it. Everything else is dropped. Free with
 * slop_vnet_stub_free.
 */
slop_vnet_port *slop_vnet_stub_port(const uint8_t ip[4], const uint8_t mac[6]);
void slop_vnet_stub_free(slop_vnet_port *p);
/* What reached the discard port: bytes of UDP payload, datagrams. */
void slop_vnet_stub_discarded(const slop_vnet_port *p, uint64_t *bytes,
                              uint64_t *dgrams);

#ifdef __cplusplus
}
#endif
#endif /* SMOLVIRTIO_VNET_H */
