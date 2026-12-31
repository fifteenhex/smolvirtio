// SPDX-License-Identifier: GPL-3.0-or-later
/* slop_vnet_port.h - slop_vnet ports over a file descriptor.
 *
 *   slop_vnet_tap_port("tap0")     a tap device. Creating one needs
 *                                  CAP_NET_ADMIN once (`ip tuntap add
 *                                  tap0 mode tap user $USER`); after
 *                                  that its owner opens it unprivileged.
 *   slop_vnet_udp_port(l, h, r)    one Ethernet frame per UDP datagram,
 *                                  from local port l to h:r -- QEMU's
 *                                  `-netdev dgram` wire format.
 *
 * Both are non-blocking: recv() returns 0 when nothing is waiting, as
 * slop_vnet wants. NULL on failure, errno set.
 */
#ifndef SMOLVIRTIO_VNET_PORT_H
#define SMOLVIRTIO_VNET_PORT_H

#include "slop_vnet.h"

#ifdef __cplusplus
extern "C" {
#endif

slop_vnet_port *slop_vnet_tap_port(const char *ifname);
slop_vnet_port *slop_vnet_udp_port(int local_port, const char *peer_host,
                                   int peer_port);
/* The descriptor, for a caller that wants to poll() on it. */
int  slop_vnet_port_fd(const slop_vnet_port *p);
void slop_vnet_port_free(slop_vnet_port *p);

#ifdef __cplusplus
}
#endif
#endif /* SMOLVIRTIO_VNET_PORT_H */
