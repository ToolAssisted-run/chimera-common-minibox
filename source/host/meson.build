# The miniBox host runtime (C port). Builds libminiboxhost and exposes a meson
# dependency so consumers (Chimera, core packages) can use it as a subproject:
#
#   minibox = subproject('miniBox')
#   minibox_host_dep = minibox.get_variable('minibox_host_dep')
#
# Phase 1: Linux x86-64 (and aarch64), single guest thread, C guests.

minibox_host_inc = include_directories('.')

minibox_host_sources = files(
  'sha256.c',
  'memblock.c',
  'diag.c',
  'tripguard.c',
  'context.c',
  'elf.c',
  'fs.c',
  'kept.c',
  'host.c',
  'threading.c',
  'cinterface.c',
)

# The machine's own code - the interop area and the guarded call - is written
# for the CPU it runs on: x86-64 (the spec's) or aarch64.
if host_machine.cpu_family() == 'aarch64'
  minibox_host_sources += files('interop_aarch64.S', 'guarded_aarch64.S')
elif host_machine.cpu_family() == 'x86_64'
  # (the win64<->sysv64 adapters are x86-64's: aarch64 has one ABI)
  minibox_host_sources += files('interop_bin.c', 'guarded.S', 'calling_convention_adapters.c')
else
  error('miniBox runs on x86-64 and aarch64 only, not ' + host_machine.cpu_family())
endif

# The PAL is platform-specific (each file self-guards with #ifdef, so listing
# both is also fine, but select the right one for clarity).
if host_machine.system() == 'windows'
  minibox_host_sources += files('pal_win.c')
elif host_machine.system() == 'darwin'
  minibox_host_sources += files('pal_darwin.c')
else
  minibox_host_sources += files('pal_linux.c')
endif

# -fno-strict-aliasing: the memory block reinterprets guest bytes freely through
# the mirror; keep the optimizer honest about that.
# Provenance, compiled in: what this library was built from, so a frontend can show
# it and a movie can record it (see mb_build_info in diag.c). Inputs only - a
# timestamp here would make two builds of one commit differ.
minibox_git_commit = run_command(
  'git', '-C', meson.project_source_root(), 'rev-parse', '--short=12', 'HEAD',
  check: false).stdout().strip()
if minibox_git_commit == ''
  minibox_git_commit = 'unknown'
endif
minibox_build_os = run_command(
  'sh', '-c', '[ -r /etc/os-release ] && . /etc/os-release && printf "%s %s" "$ID" "$VERSION_ID" || { [ "$(uname -s)" = Darwin ] && printf "macos %s" "$(sw_vers -productVersion)"; } || uname -s',
  check: false).stdout().strip()

minibox_host_c_args = [
  '-fno-strict-aliasing',
  # MB_HOST_PAGE (memblock.c) is read only by this build, for the tests; a
  # frontend that compiles the host itself leaves it out
  '-DMB_HOST_PAGE_TESTING=1',
  '-DMB_BUILD_COMMIT="' + minibox_git_commit + '"',
  '-DMB_BUILD_COMPILER="' + meson.get_compiler('c').get_id() + ' ' + meson.get_compiler('c').version() + '"',
  '-DMB_BUILD_OS="' + minibox_build_os + '"',
]

libminiboxhost = both_libraries(
  'miniboxhost',
  minibox_host_sources,
  include_directories: minibox_host_inc,
  c_args: minibox_host_c_args,
  gnu_symbol_visibility: 'default',
  install: true,
)

install_headers('minibox.h')

minibox_host_dep = declare_dependency(
  link_with: libminiboxhost.get_shared_lib(),
  include_directories: minibox_host_inc,
)
# A static variant for consumers that prefer to fold the host in (e.g. a core
# package that ships one fused native artifact).
minibox_host_static_dep = declare_dependency(
  link_with: libminiboxhost.get_static_lib(),
  include_directories: minibox_host_inc,
)
