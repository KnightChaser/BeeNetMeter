vmlinux_h = custom_target(
  'vmlinux_h',
  output: 'vmlinux.h',
  command: [bpftool, 'btf', 'dump', 'file', btf_path, 'format', 'c'],
  capture: true,
)

bpf_obj = custom_target(
  'beenetmeter_bpf_o',
  input: 'bpf/beenetmeter.bpf.c',
  output: 'beenetmeter.bpf.o',
  depends: [vmlinux_h],
  depend_files: files('common.h'),
  command: [
    clang,
    '-g',
    '-O2',
    '-target', 'bpf',
    '-mcpu=v3',
    '-D__TARGET_ARCH_x86',
    '-Wall',
    '-Wextra',
    '-Werror',
    '-isystem', meson.current_build_dir(),
    '-I' + meson.current_source_dir(),
    '-c', '@INPUT@',
    '-o', '@OUTPUT@',
  ],
)

skel_h = custom_target(
  'beenetmeter_skel_h',
  input: bpf_obj,
  output: 'beenetmeter.skel.h',
  command: [bpftool, 'gen', 'skeleton', '@INPUT@'],
  capture: true,
)

bnm_core_inc = include_directories('.')

libbnm_core = static_library(
  'bnm_core',
  sources: [
    'cli.c',
    'stats.c',
    'output.c',
  ],
  include_directories: bnm_core_inc,
  dependencies: [m_dep],
  c_args: common_c_args,
)

bnm_core_dep = declare_dependency(
  link_with: libbnm_core,
  include_directories: bnm_core_inc,
  dependencies: [m_dep],
)

executable(
  'beenetmeter',
  sources: [
    'main.c',
    'monitor.c',
    skel_h,
  ],
  include_directories: bnm_core_inc,
  dependencies: [bnm_core_dep, libbpf_dep, m_dep],
  c_args: common_c_args,
)
