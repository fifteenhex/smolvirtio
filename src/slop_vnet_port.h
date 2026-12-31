// SPDX-License-Identifier: GPL-3.0-or-later
/* slop_vnet_port.h - slop_vnet ports over a file descriptor.
 *
 *   slop_vnet_tap_port("tap0")     a tap device. Creating one needs
 *                                  CAP_NET_ADMIN once (`ip tuntap add
 *                                  tap0 mode tap user $USER`); after
 *                                  that its owner opens it unprivileged.
 *   slop_vnet_fd_port(fd)          frames over a descriptor somebody
 *                                  else already opened: a tap device, or a
 *                                  SOCK_SEQPACKET (or SOCK_DGRAM) socket,
 *                                  one Ethernet frame per read and per
 *                                  write. Typically received over a Unix
 *                                  socket from a process that has the
 *                                  privilege, so this one needs none.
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
/* fd carries whole frames, one per read() and per write(): a tap opened with
 * IFF_TAP | IFF_NO_PI (frames without the packet-information header), or a
 * message-oriented socket (SOCK_SEQPACKET, SOCK_DGRAM) whose peer reads and
 * writes frames the same way. A SOCK_STREAM socket has no frame boundaries
 * and is refused (EPROTOTYPE). It is made non-blocking and close-on-exec,
 * and the port owns it from then on (slop_vnet_port_free closes it). On a
 * socket a vanished peer drops frames; it does not raise SIGPIPE. On failure
 * NULL is returned, errno is set, and fd is left open for the caller. */
slop_vnet_port *slop_vnet_fd_port(int fd);
slop_vnet_port *slop_vnet_udp_port(int local_port, const char *peer_host,
                                   int peer_port);
/* The descriptor, for a caller that wants to poll() on it. */
int  slop_vnet_port_fd(const slop_vnet_port *p);
void slop_vnet_port_free(slop_vnet_port *p);

#ifdef __cplusplus
}
#endif
#endif /* SMOLVIRTIO_VNET_PORT_H */
