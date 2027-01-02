# SPDX-License-Identifier: BSD-2-Clause-Patent
# Read by Turnip's meson.build, next to which tools/build-support/metal_backend.py puts this directory.

tu_link_with += static_library(
  'adreno',
  files(
    'acceleration.cc',
    'commands.cc',
    'device.cc',
    'heap.cc',
    'jobs.cc',
    'kernel.cc',
    'memory.cc',
    'queue.cc',
    'record.cc',
    'shader.cc',
    'sparse.cc',
    'steps.cc',
    'tu_knl_darwin.cc',
    'windows.cc',
  ),
  tu_drirc[1], tu_entrypoints[0], tu_tracepoints[1], freedreno_xml_header_files,
  include_directories : [libtu_includes, include_directories('../..')],
  dependencies : [idep_libfreedreno_common, idep_nir_headers, idep_vulkan_util, tu_runtime, idep_vulkan_wsi_headers, idep_mesautil],
  cpp_args : [tu_cpp_args, tu_flags],
  gnu_symbol_visibility : 'hidden',
  override_options : ['cpp_std=c++20'],
)
