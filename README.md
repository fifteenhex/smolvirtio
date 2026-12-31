<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# smolvirtio

The device end of virtio, as a small C library: split virtqueues and the
block, network, input and 2D GPU devices that run on them.

It is written for a host that does not share memory with its guest the way
QEMU or a hypervisor does. The guest's rings and buffers sit in memory the
host can only reach through a window (a PCIe BAR, a bus bridge, a debug
port) or a DMA engine, where every access has a cost. Typical guests are a
soft CPU on an FPGA board, or a CPU card on a PCI or VME bus, presented to
a Linux guest as virtio-mmio or virtio-pci devices by a host program.
If your devices live inside an ordinary hypervisor, you want its own virtio
implementation instead.

| File                  | What                                                                  |
| --------------------- | --------------------------------------------------------------------- |
| `slop_virtq`          | split virtqueues, every guest access through the caller's accessors   |
| `slop_vtransport.h`   | what a device needs from its transport: identity, config, query table |
| `slop_vblk`           | virtio-blk over a file descriptor                                     |
| `slop_vnet`           | virtio-net, plus a built-in pretend peer for testing                  |
| `slop_vnet_port`      | slop_vnet ports: a tap device or UDP (needs a libc resolver)          |
| `slop_vinput`         | virtio-input: keyboard, buttons, tablet and wheel in one device       |
| `slop_vgpu`           | virtio-gpu, 2D                                                        |

## How it fits together

The library never touches guest memory directly: the caller supplies
`read`/`write` accessors (and optionally `flush` and a batched
`read_many`) in a `slop_virtq_mem`, and every ring and buffer access goes
through them. The transport is the caller's too: it embeds a
`slop_vtransport`, fills in its ops, reads the queue addresses out of its
own registers and hands the devices `slop_virtq`s to serve.

Each header describes its device and how to drive it.

## Building

```
meson setup build && ninja -C build && meson test -C build
```

Built on its own, the tests run with AddressSanitizer and UBSan
(`-Dsanitize=false` turns them off).

As a meson subproject:

```
smolvirtio_dep = dependency('smolvirtio', fallback : ['smolvirtio', 'smolvirtio_dep'])
```

It builds against glibc, or against
[nolibc](https://git.kernel.org/pub/scm/linux/kernel/git/torvalds/linux.git/tree/tools/include/nolibc)
with nolibc-extensions providing `fdatasync()`. nolibc has no name
resolver, so `slop_vnet_port` is left out of that build (meson checks for
`netdb.h`).
