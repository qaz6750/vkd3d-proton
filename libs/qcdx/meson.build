qcdx_fs = import('fs')
qcdx_abi_includes = include_directories(meson.get_external_property(
  'qcdx_abi_include_dir', qcdx_fs.parent(meson.project_source_root()) / 'qcdxkm/kmd/driver/inc'))

qcdx_backend_name = 'qcdx_d3d12_backend'
if host_machine.cpu_family() == 'x86'
  qcdx_backend_name = 'qcdx_d3d12_backend_x86'
elif vkd3d_compiler.has_define('_M_ARM64EC')
  qcdx_backend_name = 'qcdx_d3d12_backend_arm64ec'
endif
qcdx_backend = shared_library(qcdx_backend_name,
  '../d3d12core/main.c', '../d3d12core/debug.c',
  name_prefix         : '',
  dependencies        : [vkd3d_dep, lib_gdi32],
  include_directories : vkd3d_private_includes,
  vs_module_defs      : 'qcdx_d3d12_backend.def',
  install             : false)

shared_library('qcdx_d3d12',
  'adapter.cpp',
  'caps.cpp',
  'command.cpp',
  'resource.cpp',
  'queue.cpp',
  'descriptor.cpp',
  'root.cpp',
  'shader.cpp',
  'pipeline.cpp',
  'present.cpp',
  'device.cpp',
  name_prefix         : '',
  link_with           : qcdx_backend,
  include_directories : qcdx_abi_includes,
  vs_module_defs      : 'qcdx_d3d12.def',
  install             : false)

executable('qcdx-ddi-check', '../../tests/qcdx_ddi.cpp',
  include_directories : qcdx_abi_includes,
  dependencies : [lib_dxgi],
  install      : false)

executable('qcdx-runtime-check', '../../tests/qcdx_runtime.cpp',
  include_directories : qcdx_abi_includes,
  dependencies : [vkd3d_compiler.find_library('user32'), lib_gdi32],
  install      : false)
