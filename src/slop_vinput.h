// SPDX-License-Identifier: GPL-3.0-or-later
/* slop_vinput.h - the host end of virtio-input: a keyboard and an
 * absolute pointer (a tablet) in one device, typically fed from a VNC
 * (RFB) server.
 *
 * An RFB server hands over X keysyms and absolute pointer positions; this
 * turns them into evdev events and pushes them into the guest's event
 * queue (queue 0), each followed by a SYN_REPORT. Queue 1 (status: LED
 * changes from the guest) is drained and ignored.
 *
 * THE CONFIG SPACE NEEDS THE TRANSPORT'S HELP. virtio-input asks its
 * config space questions -- "which EV_KEY codes do you have?" -- by
 * writing select/subsel and reading the answer at once, and a host that
 * services the device by polling cannot answer between the write and the
 * read. So slop_vinput_present() loads
 * every answer into the transport's config query table (cfg_table in
 * slop_vtransport.h); on a transport without one the guest sees a
 * device with no capabilities and binds nothing useful.
 *
 * One device carrying both is legal virtio-input and Linux makes one
 * input device of it with keys, BTN_LEFT/RIGHT/MIDDLE, ABS_X/Y and
 * REL_WHEEL. Pointer coordinates are the framebuffer's, 0..w-1 and
 * 0..h-1, so a tablet event lands where the viewer's cursor is.
 */
#ifndef SMOLVIRTIO_VINPUT_H
#define SMOLVIRTIO_VINPUT_H

#include <stdint.h>
#include "slop_virtq.h"
#include "slop_vtransport.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SLOP_VIRTIO_ID_INPUT 18
#define SLOP_VINPUT_EVQ 0
#define SLOP_VINPUT_STSQ 1

typedef struct slop_vinput slop_vinput_t;

slop_vinput_t *slop_vinput_new(const slop_virtq_mem *mem, int w, int h);
void slop_vinput_free(slop_vinput_t *v);

/* Config query table entries, then identity. */
void slop_vinput_present(slop_vinput_t *v, slop_vtransport *t);

/* From the viewer: shaped like an RFB server's key and pointer
   callbacks (KeyEvent and PointerEvent: an X keysym, a position and the
   RFB button mask), with the slop_vinput_t as `user`. Events are queued
   until the guest has posted buffers for them. */
void slop_vinput_key(void *user, uint32_t keysym, int down);
void slop_vinput_pointer(void *user, int x, int y, unsigned int buttons);

/* Deliver what is queued and drain the status queue. Either queue may
   be NULL. Returns events delivered, -1 on a malformed ring. */
int slop_vinput_poll(slop_vinput_t *v, slop_virtq *evq, slop_virtq *stsq);

/* The same for an input source that already has the Linux keycode (one
   that reads evdev, for example, and may send keys with no keysym at all,
   SysRq among them): `user` is the slop_vinput_t, code is KEY_* (0 is
   ignored). */
void slop_vinput_key_code(void *user, uint16_t code, int down);

/* Linux keycode for an X keysym, 0 if there is none. */
int slop_vinput_keysym_to_key(uint32_t keysym);

/* Events delivered and events dropped for want of buffers. */
void slop_vinput_stats(const slop_vinput_t *v, uint64_t *delivered,
                       uint64_t *dropped);

#ifdef __cplusplus
}
#endif
#endif /* SMOLVIRTIO_VINPUT_H */
