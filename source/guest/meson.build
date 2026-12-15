# The waterbox guest toolchain, exposed to meson consumers.
#
# musl (extern/musl, the guest libc) is built into the build dir by the
# top-level meson.build; this file builds emulibc against it and exports the
# pieces a consumer needs to compile a .wbx guest via a custom_target:
#
#   minibox = subproject('miniBox')
#   guest = custom_target('core.wbx',
#     input: 'core.c', output: 'core.wbx',
#     command: [ minibox.get_variable('waterbox_musl_gcc'),
#                minibox.get_variable('waterbox_guest_cflags'),
#                minibox.get_variable('waterbox_guest_ldflags'),
#                '-o', '@OUTPUT@', '@INPUT@',
#                minibox.get_variable('waterbox_emulibc_obj'), '-lgcc' ])
#
# A linked guest is finished by wbx-tp-rewrite.py. On aarch64 it points
# thread-pointer reads at the machine's slot (MACHINE-SPEC, "aarch64") and
# strips hint-space pointer signing; on x86-64 with thread locals it writes
# .wbx_fs_sites so Intel Macs can patch them at load. Put
# minibox.get_variable('waterbox_guest_link') in front of the link command to
# have it done (it links, then runs wbx-tp-rewrite.py on the -o).
#
# A generated cross-file (waterbox-guest.ini) is also emitted for consumers that
# prefer building the guest as a separate cross-compiled meson project.
#
# All of this is native-only: a guest targets the fake machine and is built with
# the host gcc, so it is skipped for cross builds (build_guest_toolchain is set
# in the top-level meson.build).

if not build_guest_toolchain
  subdir_done()
endif

waterbox_emulibc_dir = meson.project_source_root() / 'extern' / 'emulibc'
waterbox_guestkit_inc = meson.current_source_dir() / 'include'     # miniBox guest kit headers
waterbox_jsmn_dir     = meson.project_source_root() / 'extern' / 'jsmn'
waterbox_linkscript  = meson.current_source_dir() / 'linkscript.T'

# The frozen guest flags (BizHawk waterbox COMMONFLAGS; C, no C++/LTO).
# (waterbox_cpu_flags and waterbox_common_flags: the top-level meson.build,
# per guest CPU; on x86-64 they are exactly the list this used to spell out)
waterbox_guest_cflags = [
  '-fvisibility=hidden', '-I' + waterbox_emulibc_dir,
  '-I' + waterbox_guestkit_inc, '-I' + waterbox_jsmn_dir,
  '-Wall'] + waterbox_cpu_flags + waterbox_common_flags + [
  '-O2', '-DNDEBUG',
]
waterbox_guest_ldflags = [
  '-static', '-no-pie', '-Wl,--eh-frame-hdr,-O2', '-T', waterbox_linkscript,
]
# Every guest link goes through this: the link, then wbx-tp-rewrite.py on its
# output (an aarch64 guest reads its thread pointer from the machine's slot,
# not TPIDR_EL0; an x86-64 guest with PT_TLS gains .wbx_fs_sites for Intel
# Macs).
waterbox_tp_rewrite = files('wbx-tp-rewrite.py')
waterbox_guest_link = [find_program('python3'), waterbox_tp_rewrite, '--']

# emulibc.o is a meson build artifact, compiled with the just-built musl-gcc.
# Passing the musl-gcc custom_target as command[0] makes ninja build musl first.
# Built by default, and musl with it: cores outside this tree link the kit, and
# a plain build has to leave it ready for them. Meson 1.3 built it anyway,
# because the guest tests use it; Meson 1.10 and later do not.
waterbox_emulibc_ct = custom_target('emulibc.c.o',
  input: waterbox_emulibc_dir / 'emulibc.c',
  output: 'emulibc.c.o',
  command: [waterbox_musl_gcc, '-c', waterbox_guest_cflags, '-std=c11', '-o', '@OUTPUT@', '@INPUT@'],
  # every guest link takes emulibc, so the sysroot's libgcc (aarch64) is in
  # place before any of them
  depends: waterbox_libgcc,
  build_by_default: true,
)
waterbox_emulibc_obj = waterbox_emulibc_ct

# ---------------------------------------------------------------------------
# C++ guests (-Dguest_cpp=true). The link recipe below is not obvious and is
# exported so cores do not have to rediscover it:
#   * library ORDER matters: -lstdc++ -lgcc -lgcc_eh -lc, with libc LAST.
#   * -Wl,--no-relax: the large code model otherwise fails to convert GOTPCREL.
#   * -Wl,-u,pthread_*: libgcc_eh references these WEAKLY, and weak refs do not
#     pull members out of an archive - they would stay undefined at address 0,
#     and a PC-relative reloc from the 0x36f00000000 base cannot reach it.
#   * cxxglue.o supplies __dso_handle and _dl_find_object (see cxxglue.c).
# Cores compile with -fno-exceptions -fno-rtti by default (Tier 2: STL, no EH);
# exceptions would additionally need the unwinder wired at the fixed base.
# ---------------------------------------------------------------------------
if waterbox_cpp_guest
  waterbox_musl_gxx = 'g++'
  waterbox_guest_cxxflags = waterbox_guest_cflags + [
    '-specs', waterbox_sysroot / 'lib' / 'musl-gcc.specs',
    '-I' + waterbox_gxx_include,
    '-I' + waterbox_gxx_include / waterbox_guest_triplet,
    '-fno-exceptions', '-fno-rtti',
  ]
  waterbox_guest_cxx_ldflags = [
    '-static', '-no-pie', '-Wl,--eh-frame-hdr,-O2,--no-relax',
    '-T', waterbox_linkscript,
    '-Wl,-u,pthread_once', '-Wl,-u,pthread_cond_wait',
    '-Wl,-u,pthread_cond_broadcast', '-Wl,-u,pthread_key_create',
  ]
  # Linked AFTER the objects; order is load-bearing (see above).
  waterbox_guest_cxx_libs = [
    '-L' + waterbox_sysroot / 'lib', '-lstdc++', '-lgcc', '-lgcc_eh', '-lc',
  ]
  waterbox_cxxglue_obj = custom_target('cxxglue.c.o',
    input: 'cxxglue.c',
    output: 'cxxglue.c.o',
    command: [waterbox_musl_gcc, '-c', waterbox_guest_cflags, '-std=c11', '-o', '@OUTPUT@', '@INPUT@'],
    depends: waterbox_libstdcxx,
    build_by_default: true,   # and libstdc++ with it, as emulibc above
  )
endif

# Emit a cross-file for consumers who want to build the guest as a cross project.
waterbox_machine_args_quoted = []
foreach f : waterbox_cpu_flags + waterbox_common_flags
  waterbox_machine_args_quoted += '\'' + f + '\''
endforeach
waterbox_machine_args_ini = ', '.join(waterbox_machine_args_quoted)
configure_file(
  input: 'waterbox-guest.ini.in',
  output: 'waterbox-guest.ini',
  configuration: {
    'MUSL_GCC': waterbox_musl_gcc.full_path(),
    'EMULIBC_INC': waterbox_emulibc_dir,
    'GUESTKIT_INC': waterbox_guestkit_inc,
    'JSMN_INC': waterbox_jsmn_dir,
    'EMULIBC_OBJ': waterbox_emulibc_ct.full_path(),
    'LINKSCRIPT': waterbox_linkscript,
    'MACHINE_ARGS': waterbox_machine_args_ini,
    'CPU_FAMILY': host_machine.cpu_family(),
    'TP_REWRITE': meson.current_source_dir() / 'wbx-tp-rewrite.py',
  },
)
