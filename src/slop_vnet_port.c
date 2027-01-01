// SPDX-License-Identifier: GPL-3.0-or-later
/* slop_vnet_port.c - ports for slop_vnet that are file descriptors: a tap
 * device (by name, or one already open), and a UDP socket that carries one frame per datagram (QEMU's
 * `-netdev dgram`/`socket,udp=` wire format, so a guest served by this
 * library and a guest in QEMU can share a segment). See slop_vnet_port.h.
 */
#define _GNU_SOURCE
#include "slop_vnet_port.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <linux/if.h>
#include <linux/if_tun.h>

struct fdport {
    slop_vnet_port port;          /* first: the handle is this */
    int fd;
    struct sockaddr_storage peer;
    socklen_t peer_len;
    int dgram;                    /* UDP: sendto() the peer, recv() */
    int sock;                     /* some other socket, already connected */
};

static int fd_send(void *user, const void *frame, size_t len)
{
    struct fdport *p = user;
    ssize_t r = p->dgram
        ? sendto(p->fd, frame, len, 0, (struct sockaddr *)&p->peer, p->peer_len)
        : p->sock ? send(p->fd, frame, len, MSG_NOSIGNAL)
                  : write(p->fd, frame, len);
    return r == (ssize_t)len ? 0 : -1;
}

static ssize_t fd_recv(void *user, void *buf, size_t cap)
{
    struct fdport *p = user;
    ssize_t r = p->dgram || p->sock ? recv(p->fd, buf, cap, MSG_DONTWAIT)
                                    : read(p->fd, buf, cap);
    if (r < 0)
        return 0;            /* EAGAIN, or anything else: nothing now */
    return r;
}

static slop_vnet_port *wrap(int fd, int dgram)
{
    struct fdport *p = calloc(1, sizeof(*p));
    if (!p) {
        close(fd);
        return NULL;
    }
    p->fd = fd;
    p->dgram = dgram;
    p->port.send = fd_send;
    p->port.recv = fd_recv;
    p->port.user = p;
    return &p->port;
}

slop_vnet_port *slop_vnet_tap_port(const char *ifname)
{
    int fd = open("/dev/net/tun", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return NULL;
    struct ifreq ifr;
    memset(&ifr, 0, sizeof ifr);
    ifr.ifr_flags = IFF_TAP | IFF_NO_PI;
    snprintf(ifr.ifr_name, sizeof ifr.ifr_name, "%s", ifname);
    if (ioctl(fd, TUNSETIFF, &ifr) < 0) {
        int e = errno;
        close(fd);
        errno = e;
        return NULL;
    }
    return wrap(fd, 0);
}

slop_vnet_port *slop_vnet_fd_port(int fd)
{
    int ty = 0;
    socklen_t tl = sizeof ty;
    int is_sock = getsockopt(fd, SOL_SOCKET, SO_TYPE, &ty, &tl) == 0;
    if (!is_sock && errno != ENOTSOCK)
        return NULL;                  /* EBADF, and so on */
    if (is_sock && ty == SOCK_STREAM) {
        errno = EPROTOTYPE;           /* no frame boundaries */
        return NULL;
    }
    int fl = fcntl(fd, F_GETFL);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0 ||
        fcntl(fd, F_SETFD, FD_CLOEXEC) < 0)
        return NULL;
    struct fdport *p = calloc(1, sizeof(*p));
    if (!p)
        return NULL;
    p->fd = fd;
    p->sock = is_sock;
    p->port.send = fd_send;
    p->port.recv = fd_recv;
    p->port.user = p;
    return &p->port;
}

slop_vnet_port *slop_vnet_udp_port(int local_port, const char *peer_host,
                                   int peer_port)
{
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_DGRAM };
    struct addrinfo *ai;
    char ps[16];
    snprintf(ps, sizeof ps, "%d", peer_port);
    if (getaddrinfo(peer_host, ps, &hints, &ai) != 0)
        return NULL;
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        freeaddrinfo(ai);
        return NULL;
    }
    struct sockaddr_in me = { .sin_family = AF_INET,
                              .sin_port = htons((uint16_t)local_port) };
    if (bind(fd, (struct sockaddr *)&me, sizeof me) < 0) {
        freeaddrinfo(ai);
        close(fd);
        return NULL;
    }
    slop_vnet_port *port = wrap(fd, 1);
    if (port) {
        struct fdport *p = port->user;
        memcpy(&p->peer, ai->ai_addr, ai->ai_addrlen);
        p->peer_len = ai->ai_addrlen;
    }
    freeaddrinfo(ai);
    return port;
}

int slop_vnet_port_fd(const slop_vnet_port *p)
{
    return ((const struct fdport *)p->user)->fd;
}

void slop_vnet_port_free(slop_vnet_port *p)
{
    if (!p)
        return;
    struct fdport *f = p->user;
    close(f->fd);
    free(f);
}
