# SPDX-License-Identifier: GPL-3.0-or-later
project('smolvirtio', 'c',
  version : '1',
  meson_version : '>= 1.3',
  license : 'GPL-3.0-or-later',
  default_options : ['c_std=gnu11', 'warning_level=2', 'buildtype=debug'])

# The device end of virtio, for a host that reaches the guest's memory
# through a window: split virtqueues (slop_virtq), and the devices on them
# -- block, net, input and 2D gpu, and net's tap and UDP ports where there
# is a libc resolver. A transport is the caller's: it implements
# slop_vtransport and reads the queue addresses out of its own registers.
#
# Use it as a subproject:
#     dependency('smolvirtio', fallback : ['smolvirtio', 'smolvirtio_dep'])
# Sanitizers are on by default only when this is the top-level project.

if get_option('sanitize') and not meson.is_subproject()
  san = ['-fsanitize=address,undefined', '-fno-omit-frame-pointer']
  add_project_arguments(san, language : 'c')
  add_project_link_arguments(san, language : 'c')
endif

smolvirtio_inc = include_directories('src')
smolvirtio_src = ['src/slop_virtq.c', 'src/slop_vblk.c', 'src/slop_vnet.c',
  'src/slop_vinput.c', 'src/slop_vgpu.c']
# The tap and UDP ports for slop_vnet look a peer up by name, which a
# libc without a resolver (nolibc) cannot do; built only where it can.
cc = meson.get_compiler('c')
if cc.has_header('netdb.h')
  smolvirtio_src += 'src/slop_vnet_port.c'
endif
smolvirtio_lib = static_library('smolvirtio', smolvirtio_src,
  include_directories : smolvirtio_inc)
smolvirtio_dep = declare_dependency(link_with : smolvirtio_lib,
  include_directories : smolvirtio_inc)
meson.override_dependency('smolvirtio', smolvirtio_dep)

if not meson.is_subproject()
  tests = ['tb_virtq', 'tb_vgpu', 'tb_vgpu_fmt']
  if cc.has_header('netdb.h')
    tests += 'tb_vnet_port'
  endif
  foreach t : tests
    test(t, executable(t, 'tests' / t + '.c', dependencies : smolvirtio_dep,
                       include_directories : smolvirtio_inc))
  endforeach
endif
