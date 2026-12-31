// SPDX-License-Identifier: GPL-3.0-or-later
/* slop_vgpu.h - the host end of virtio-gpu, 2D only.
 *
 * Enough of the device for a guest's fbcon or a plain framebuffer
 * console to come up and be looked at. No virgl, no 3D, no capsets, no
 * cursor plane -- a guest CPU running at tens of MHz is not going to be
 * running a compositor, and every one of those adds a protocol surface
 * with nothing behind it.
 *
 * WHAT THE GUEST DOES, AND WHAT THIS DOES ABOUT IT
 *
 *   RESOURCE_CREATE_2D      allocate a host-side image
 *   RESOURCE_ATTACH_BACKING hand over the guest pages that hold it
 *   SET_SCANOUT             say which resource is the screen
 *   TRANSFER_TO_HOST_2D     "I have written the backing, copy it in"
 *   RESOURCE_FLUSH          "show it"
 *
 * The backing lives in guest memory, which the host reaches only
 * through the caller's accessors (a BAR window, a DMA engine), so
 * TRANSFER is a real copy rather than a pointer swap. FLUSH is what
 * damages the framebuffer.
 *
 * The framebuffer this produces is 0x00RRGGBB, the usual 32-bit format
 * of a VNC server's or a window system's framebuffer, so it can be
 * handed over with no conversion.
 */
#ifndef SMOLVIRTIO_VGPU_H
#define SMOLVIRTIO_VGPU_H

#include <stdint.h>
#include "slop_virtq.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct slop_vgpu slop_vgpu_t;

/* Called when a flush changes part of the screen. May be NULL. */
typedef void (*slop_vgpu_damage_fn)(void *user, int x, int y, int w, int h);

/*
 * `w`/`h` are what the device advertises in DISPLAY_INFO -- the guest
 * will size its framebuffer to this. The scanout buffer is allocated
 * here and lives until slop_vgpu_free().
 */
slop_vgpu_t *slop_vgpu_new(const slop_virtq_mem *mem, int w, int h,
                           slop_vgpu_damage_fn damage, void *user);

/* The screen, w*h pixels of 0x00RRGGBB, e.g. for a VNC server to serve. */
const uint32_t *slop_vgpu_framebuffer(const slop_vgpu_t *g);
int slop_vgpu_width(const slop_vgpu_t *g);

/*
 * Completions that could not be delivered, cumulative.
 *
 * A push fails when the guest's chain has no room for the response. The
 * guest then waits on that descriptor FOR EVER, and from outside it
 * looks exactly like a guest that stopped sending commands -- which is
 * a very expensive thing to have to tell apart. Any nonzero value here
 * is a bug in this device or a malformed chain, never normal.
 */
unsigned slop_vgpu_push_failures(const slop_vgpu_t *g);

/*
 * Commands answered with an error, cumulative.
 *
 * A backend refusing everything is indistinguishable, by every other
 * measure, from a healthy busy one -- same ring traffic, same command
 * count, same interrupts. Only the screen differs. A restarted backend
 * meeting a guest whose resources it never created does exactly this.
 */
unsigned slop_vgpu_refusals(const slop_vgpu_t *g);

/*
 * What TRANSFER_TO_HOST_2D has cost: bytes pulled through the caller's
 * accessors, nanoseconds spent doing it, how many transfers, and the
 * largest rectangle seen.
 *
 * The rate this yields is the honest answer to "is the slow window
 * actually the problem", and the largest rectangle says whether the
 * guest is sending tidy damage or repainting the screen every time --
 * two completely different fixes.
 */
void slop_vgpu_transfer_stats(const slop_vgpu_t *g, uint64_t *bytes,
                              uint64_t *ns, unsigned *n,
                              uint32_t *wmax, uint32_t *hmax);
int slop_vgpu_height(const slop_vgpu_t *g);

/*
 * Drain the control queue. Returns the number of commands handled, or
 * -1 if the queue itself is broken (a malformed chain is not an error
 * here: it is answered with ERR_UNSPEC and counted).
 */
int slop_vgpu_poll(slop_vgpu_t *g, slop_virtq *ctrlq);

/*
 * The same, handling at most `max` commands (0: no limit). A transfer is
 * a whole rectangle pulled through the caller's accessors, and over a
 * slow window with no DMA a full screen can take half a second; a
 * backend that also
 * serves other devices from the same loop takes one or two per pass so
 * a keystroke is not left waiting behind a queue of repaints.
 */
int slop_vgpu_poll_n(slop_vgpu_t *g, slop_virtq *ctrlq, int max);

void slop_vgpu_free(slop_vgpu_t *g);

#ifdef __cplusplus
}
#endif
#endif /* SMOLVIRTIO_VGPU_H */
