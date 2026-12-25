project(
  'beenetmeter',
  'c',
  version: '0.1.0',
  meson_version: '>=1.1.0',
  default_options: [
    'c_std=c17',
    'warning_level=2',
  ],
)

fs = import('fs')

clang = find_program(
  'clang',
  required: false,
)
if not clang.found()
  error('clang is required to compile eBPF programs (install clang/llvm).')
endif

bpftool = find_program(
  'bpftool',
  required: false,
)
if not bpftool.found()
  error('bpftool is required to generate vmlinux.h and the libbpf skeleton (install bpftool).')
endif

libbpf_dep = dependency(
  'libbpf',
  version: '>=1.0',
  required: false,
)
if not libbpf_dep.found()
  error('libbpf >= 1.0 development files are required (install libbpf-devel and pkg-config).')
endif

cc = meson.get_compiler('c')
m_dep = cc.find_library('m', required: false)

btf_path = get_option('btf_path')
if not fs.exists(btf_path)
  error('Kernel BTF file not found at "@0@". Pass -Dbtf_path=<path> or ensure CONFIG_DEBUG_INFO_BTF=y.'.format(btf_path))
endif

common_c_args = [
  '-D_POSIX_C_SOURCE=200809L',
  '-Wshadow',
  '-Wformat=2',
]

subdir('src')
subdir('tests')
