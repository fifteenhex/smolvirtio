// SPDX-License-Identifier: GPL-3.0-or-later
/* slop_vtransport.h - what a device needs from its transport.
 *
 * A device model owns its rings and its config space contents, but not
 * the registers the guest reads them through: for a soft CPU in an FPGA
 * those may be virtio-mmio registers implemented in logic, for a CPU card
 * on a bus a block in a shared memory window, and so on. The device only ever has to say three things
 * to them, so that is all this is: who it is, what its config space
 * holds, and (virtio-input) the answers to its config queries.
 *
 * A transport embeds a slop_vtransport and points `ops` at its functions;
 * a device takes a pointer to that member. The queues are not here: the
 * caller reads their addresses out of its transport and hands the device
 * a slop_virtq.
 */
#ifndef SMOLVIRTIO_VTRANSPORT_H
#define SMOLVIRTIO_VTRANSPORT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct slop_vtransport slop_vtransport;

typedef struct {
    /* Advertise the device. Must happen before the guest probes. `features`
       is the low 32 bits of DeviceFeatures; the transport sets
       VIRTIO_F_VERSION_1 (bit 32) itself. */
    void (*present)(slop_vtransport *t, uint32_t device_id, uint32_t vendor_id,
                    uint32_t features, uint32_t queue_num_max);
    /* Write `len` bytes of config space at `off`, before presenting. */
    void (*config)(slop_vtransport *t, unsigned off, const void *src,
                   unsigned len);
    /* Load entry `idx` of the config query table: when the guest writes
       `select` and `subsel`, it reads back `len` bytes of `data` (at most
       128). `data` NULL with `len` 0 clears the entry. Optional: NULL for
       a transport with no table, and then a device that needs one (virtio-
       input) presents itself without it. */
    void (*cfg_table)(slop_vtransport *t, unsigned idx, uint8_t select,
                      uint8_t subsel, const void *data, unsigned len);
} slop_vtransport_ops;

struct slop_vtransport {
    const slop_vtransport_ops *ops;
};

static inline void slop_vtransport_present(slop_vtransport *t,
                                           uint32_t device_id,
                                           uint32_t vendor_id,
                                           uint32_t features,
                                           uint32_t queue_num_max)
{
    t->ops->present(t, device_id, vendor_id, features, queue_num_max);
}

static inline void slop_vtransport_config(slop_vtransport *t, unsigned off,
                                          const void *src, unsigned len)
{
    t->ops->config(t, off, src, len);
}

static inline void slop_vtransport_cfg_table(slop_vtransport *t, unsigned idx,
                                             uint8_t select, uint8_t subsel,
                                             const void *data, unsigned len)
{
    if (t->ops->cfg_table)
        t->ops->cfg_table(t, idx, select, subsel, data, len);
}

#ifdef __cplusplus
}
#endif
#endif /* SMOLVIRTIO_VTRANSPORT_H */
