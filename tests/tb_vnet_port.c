// SPDX-License-Identifier: GPL-3.0-or-later
/* tb_vnet_port.c - slop_vnet_fd_port on a descriptor somebody else opened.
 *
 * A message-oriented socketpair stands in for the tap: like a tap it moves
 * one whole frame per read and write, and needs no privileges. (A real tap
 * is opened with TUNSETIFF, which does; the only difference in this code is
 * that a tap is not a socket, so it is read and written with read() and
 * write() instead of recv() and send().)
 */
#include "slop_vnet_port.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int fails;

#define CHECK(c, ...) do { if (!(c)) { \
    printf("FAIL %s:%d: ", __func__, __LINE__); printf(__VA_ARGS__); \
    printf("\n"); fails++; } } while (0)

static void run(int type, const char *what)
{
    int sv[2];
    if (socketpair(AF_UNIX, type, 0, sv) < 0) {
        perror("socketpair");
        fails++;
        return;
    }

    /* the port takes the descriptor over and makes it non-blocking */
    CHECK(!(fcntl(sv[0], F_GETFL) & O_NONBLOCK), "%s: precondition", what);
    slop_vnet_port *p = slop_vnet_fd_port(sv[0]);
    CHECK(p != NULL, "%s: fd_port failed", what);
    if (!p)
        return;
    CHECK(fcntl(sv[0], F_GETFL) & O_NONBLOCK, "%s: fd left blocking", what);
    CHECK(fcntl(sv[0], F_GETFD) & FD_CLOEXEC, "%s: fd not close-on-exec", what);
    CHECK(slop_vnet_port_fd(p) == sv[0], "%s: port_fd is not the one passed", what);

    /* nothing waiting: recv returns 0, it does not block */
    unsigned char buf[2048];
    CHECK(p->recv(p->user, buf, sizeof buf) == 0, "%s: recv on an idle port", what);

    /* a frame out */
    static const unsigned char out[60] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                           2, 0, 0, 0, 0, 1, 0x08, 0x06 };
    CHECK(p->send(p->user, out, sizeof out) == 0, "%s: send failed", what);
    ssize_t n = recv(sv[1], buf, sizeof buf, 0);
    CHECK(n == (ssize_t)sizeof out && !memcmp(buf, out, sizeof out),
          "%s: frame out: got %zd bytes", what, n);

    /* frames in, and the boundaries are kept */
    static const unsigned char in1[64] = { 2, 0, 0, 0, 0, 1, 2, 0, 0, 0, 0, 2 };
    static const unsigned char in2[90] = { 9 };
    CHECK(send(sv[1], in1, sizeof in1, 0) == sizeof in1, "%s: inject 1", what);
    CHECK(send(sv[1], in2, sizeof in2, 0) == sizeof in2, "%s: inject 2", what);
    n = p->recv(p->user, buf, sizeof buf);
    CHECK(n == sizeof in1 && !memcmp(buf, in1, sizeof in1), "%s: frame in 1: %zd", what, n);
    n = p->recv(p->user, buf, sizeof buf);
    CHECK(n == sizeof in2 && !memcmp(buf, in2, sizeof in2), "%s: frame in 2: %zd", what, n);
    CHECK(p->recv(p->user, buf, sizeof buf) == 0, "%s: recv after drain", what);

    /* the other end goes away: sending fails, and it does not raise SIGPIPE */
    close(sv[1]);
    CHECK(p->send(p->user, out, sizeof out) != 0, "%s: send to a dead peer succeeded", what);

    /* freeing the port closes the descriptor it was given */
    slop_vnet_port_free(p);
    errno = 0;
    CHECK(fcntl(sv[0], F_GETFD) < 0 && errno == EBADF, "%s: fd still open after free", what);
}

int main(void)
{
    /* a SIGPIPE would kill the test; the port must not raise one */
    struct sigaction sa = { .sa_handler = SIG_DFL };
    sigaction(SIGPIPE, &sa, NULL);

    run(SOCK_SEQPACKET, "seqpacket");
    run(SOCK_DGRAM, "dgram");

    /* a bad descriptor, and a stream socket (no frame boundaries), are refused
       with errno set; the descriptor stays the caller's */
    errno = 0;
    CHECK(slop_vnet_fd_port(-1) == NULL && errno == EBADF, "fd -1: errno %d", errno);
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0) {
        errno = 0;
        CHECK(slop_vnet_fd_port(sv[0]) == NULL && errno == EPROTOTYPE, "a stream socket: errno %d", errno);
        CHECK(fcntl(sv[0], F_GETFD) >= 0, "a refused fd is left open");
        close(sv[0]);
        close(sv[1]);
    }

    printf(fails ? "tb_vnet_port: %d FAILED\n" : "tb_vnet_port: ok\n", fails);
    return fails != 0;
}
