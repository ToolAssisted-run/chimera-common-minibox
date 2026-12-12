# System test: build a gcc guest .wbx and run it through the host end-to-end.
# Reached only when the guest toolchain is present (guarded in ../meson.build).
# Uses the shared waterbox_guest_* variables from source/guest/meson.build.

guest_wbx = custom_target('guest.wbx',
  input: 'guest.c',
  output: 'guest.wbx',
  command: [
    waterbox_guest_link + [waterbox_musl_gcc], waterbox_guest_cflags, waterbox_guest_ldflags,
    '-std=c11', '-o', '@OUTPUT@', '@INPUT@', waterbox_emulibc_obj, '-lgcc',
  ],
)

# Memory below 4 GiB (MACHINE-SPEC section 1, 2026-12-07). The whole
# conformance flow, which makes a block with a 4 GiB arena too, with the
# guest linked at 0x80000000 (below 4 GiB, past Windows' page at
# 0x7ffe0000); the guest linked at 0x8040000, where a 32-bit Linux program's
# room begins, run with a small layout (its block ends below that page) and
# refused with a 4 GiB arena (its block would cover it); linked at 0x8048000
# (not a 64 KiB boundary), refused by the host and by check-wbx.sh. x86-64
# only: an aarch64 guest cannot be linked that far from its thread pointer
# slot. Not on macOS, which reserves a program's lowest 4 GiB (__PAGEZERO).
if host_machine.cpu_family() == 'x86_64' and host_machine.system() != 'darwin'
  guest_low_wbx = custom_target('guest-low.wbx',
    input: 'guest.c',
    output: 'guest-low.wbx',
    command: [
      waterbox_guest_link + [waterbox_musl_gcc], waterbox_guest_cflags, waterbox_guest_ldflags,
      '-Wl,-Ttext-segment=0x80000000', '-std=c11', '-o', '@OUTPUT@', '@INPUT@', waterbox_emulibc_obj, '-lgcc',
    ],
  )
  guest_low_8040000_wbx = custom_target('guest-low-0x8040000.wbx',
    input: 'guest.c',
    output: 'guest-low-0x8040000.wbx',
    command: [
      waterbox_guest_link + [waterbox_musl_gcc], waterbox_guest_cflags, waterbox_guest_ldflags,
      '-Wl,-Ttext-segment=0x8040000', '-std=c11', '-o', '@OUTPUT@', '@INPUT@', waterbox_emulibc_obj, '-lgcc',
    ],
  )
  guest_low_unaligned_wbx = custom_target('guest-low-unaligned.wbx',
    input: 'guest.c',
    output: 'guest-low-unaligned.wbx',
    command: [
      waterbox_guest_link + [waterbox_musl_gcc], waterbox_guest_cflags, waterbox_guest_ldflags,
      '-Wl,-Ttext-segment=0x8048000', '-std=c11', '-o', '@OUTPUT@', '@INPUT@', waterbox_emulibc_obj, '-lgcc',
    ],
  )
  test('conformance-low', run_guest,
    args: [guest_low_wbx],
    suite: 'system',
    timeout: 120,
  )
  test('conformance-low-small', run_guest,
    args: ['--low-small', guest_low_8040000_wbx],
    suite: 'system',
    timeout: 60,
  )
  test('conformance-low-over-page', run_guest,
    args: ['--low-over-page', guest_low_8040000_wbx],
    suite: 'system',
    timeout: 60,
  )
  # a range kept for a guest's memory, from the process's start (2026-12-08)
  test('conformance-keep', run_guest,
    args: ['--keep', guest_low_wbx],
    suite: 'system',
    timeout: 60,
  )
  test('conformance-low-refused', run_guest,
    args: ['--refused', guest_low_unaligned_wbx],
    suite: 'system',
    timeout: 60,
  )
  # check-wbx.sh on guest-v3.c (guest.c reaches %fs on purpose, for the
  # repair tests, which check-wbx.sh refuses on its own), linked the same two ways
  if host_machine.system() == 'linux'
    foreach low : [['0x8040000', false], ['0x8048000', true]]
      check_low_wbx = custom_target('guest-v3-low-' + low[0] + '.wbx',
        input: 'guest-v3.c',
        output: 'guest-v3-low-' + low[0] + '.wbx',
        command: [
          waterbox_guest_link + [waterbox_musl_gcc], waterbox_guest_cflags, waterbox_guest_ldflags,
          '-Wl,-Ttext-segment=' + low[0], '-std=c11', '-o', '@OUTPUT@', '@INPUT@', waterbox_emulibc_obj, '-lgcc',
        ],
      )
      test('check-wbx-low-' + low[0], find_program('sh'),
        args: [files('../../source/guest/check-wbx.sh'), check_low_wbx],
        should_fail: low[1],
        suite: 'system',
      )
    endforeach
  endif
endif

# The windows kit (waterbox_windows.h) as a C core built with -std=c11
# compiles it. Without _GNU_SOURCE musl declares less, and GCC 14 refuses a
# call to a function not declared (2026-11-19: syscall, on GitHub's Ubuntu
# 26.04 runner); -Werror=implicit-function-declaration makes every compiler
# refuse it, so the build stops here whatever the compiler.
kit_windows_c11 = custom_target('kit-windows-c11.o',
  input: 'kit-windows.c',
  output: 'kit-windows-c11.o',
  command: [waterbox_musl_gcc, '-c', waterbox_guest_cflags, '-std=c11',
    '-Werror=implicit-function-declaration', '-o', '@OUTPUT@', '@INPUT@'],
  build_by_default: true,
)

# run_guest comes from ../runner (built for every target, cross included)
test('conformance-guest', run_guest,
  args: [guest_wbx],
  suite: 'system',
  timeout: 120,
)

# the seal with the pool of thunks full: co_clean still finds none of the
# host's callee-saved registers (2026-12-12)
test('conformance-full-pool', run_guest,
  args: ['--full-pool', guest_wbx],
  suite: 'system',
  timeout: 60,
)

# a guest that never comes back, stopped from another thread (2026-10-19)
test('conformance-stop', run_guest,
  args: ['--stop', guest_wbx],
  suite: 'system',
  timeout: 60,
)

# The same guest built with a guest kit of no revision (emulibc without
# __wbx_kit_revision): it must get the answers cores built before revision 1
# got, sysinfo's among them (MACHINE-SPEC, "Guest kit revisions").
emulibc_kit0 = custom_target('emulibc-kit0.c.o',
  input: waterbox_emulibc_dir / 'emulibc.c',
  output: 'emulibc-kit0.c.o',
  command: [waterbox_musl_gcc, '-c', waterbox_guest_cflags, '-std=c11', '-DWBX_KIT_REVISION=0', '-o', '@OUTPUT@', '@INPUT@'],
)
guest_kit0_wbx = custom_target('guest-kit0.wbx',
  input: 'guest.c',
  output: 'guest-kit0.wbx',
  command: [
    waterbox_guest_link + [waterbox_musl_gcc], waterbox_guest_cflags, waterbox_guest_ldflags,
    '-std=c11', '-o', '@OUTPUT@', '@INPUT@', emulibc_kit0, '-lgcc',
  ],
)
test('conformance-kit0', run_guest,
  args: ['--kit0', guest_kit0_wbx],
  suite: 'system',
  timeout: 120,
)

# x86-64 only: the %fs a host may drop, and FSGSBASE that may be missing.
# aarch64's thread pointer is always the user's and is never lost.
if host_machine.cpu_family() == 'x86_64'
# Dropped-%fs repair: guest toolchain only (Linux), like the guest itself.
# Not on a Mac, which has no rdfsbase or wrfsbase at all.
if host_machine.system() != 'darwin'
test('conformance-fs-repair', run_guest,
  args: ['--fs-repair-child', guest_wbx],
  suite: 'system',
  timeout: 120,
)
endif

# Probe forced off: the FSGSBASE instructions must be unreachable, so the
# whole standard flow has to pass without them.
test('conformance-probe-off', run_guest,
  args: ['--probe-off', guest_wbx],
  suite: 'system',
  timeout: 180,
)
endif

# Guests that die while starting and while being sealed: the host refuses the
# machine with the reason and lives on.
guest_dies_wbx = []
foreach when : ['1', '2']
  guest_dies_wbx += custom_target('guest-dies-' + when + '.wbx',
    input: 'guest-dies.c',
    output: 'guest-dies-' + when + '.wbx',
    command: [
      waterbox_musl_gcc, waterbox_guest_cflags, waterbox_guest_ldflags,
      '-std=c11', '-DDIE_IN=' + when, '-o', '@OUTPUT@', '@INPUT@', waterbox_emulibc_obj, '-lgcc',
    ],
  )
endforeach
test('conformance-dies', run_guest,
  args: ['--dies', guest_dies_wbx[0], guest_dies_wbx[1]],
  suite: 'system',
  timeout: 120,
)

# Spec v3 (virtual time): a guest declaring __wbx_machine_spec = 3.
guest_v3_wbx = custom_target('guest-v3.wbx',
  input: 'guest-v3.c',
  output: 'guest-v3.wbx',
  command: [
    waterbox_guest_link + [waterbox_musl_gcc], waterbox_guest_cflags, waterbox_guest_ldflags,
    '-std=c11', '-o', '@OUTPUT@', '@INPUT@', waterbox_emulibc_obj, '-lgcc',
  ],
)
test('conformance-v3', run_guest,
  args: ['--v3', guest_v3_wbx],
  suite: 'system',
  timeout: 180,
)

# check-wbx refuses a guest whose __wbx_machine_spec is a local symbol: the
# host would not see it and would run the guest as version 2 (2026-12-07).
guest_v3_local_wbx = custom_target('guest-v3-local.wbx',
  input: 'guest-v3.c',
  output: 'guest-v3-local.wbx',
  command: [
    waterbox_guest_link + [waterbox_musl_gcc], waterbox_guest_cflags, waterbox_guest_ldflags,
    '-std=c11', '-DSPEC_LOCAL_ONLY', '-o', '@OUTPUT@', '@INPUT@', waterbox_emulibc_obj, '-lgcc',
  ],
)
# check-wbx.sh reads the image with GNU binutils, which a Mac does not have
if host_machine.system() == 'linux'
  test('check-wbx-local-spec', find_program('sh'),
    args: [files('../../source/guest/check-wbx.sh'), guest_v3_local_wbx],
    should_fail: true,
    suite: 'system',
  )
  test('check-wbx-global-spec', find_program('sh'),
    args: [files('../../source/guest/check-wbx.sh'), guest_v3_wbx],
    suite: 'system',
  )
endif

# The same v3 guest built with a guest kit of no revision: the virtual-time
# answers of revision 2 must not reach it (MACHINE-SPEC, "Guest kit revisions").
guest_v3_kit0_wbx = custom_target('guest-v3-kit0.wbx',
  input: 'guest-v3.c',
  output: 'guest-v3-kit0.wbx',
  command: [
    waterbox_musl_gcc, waterbox_guest_cflags, waterbox_guest_ldflags,
    '-std=c11', '-o', '@OUTPUT@', '@INPUT@', emulibc_kit0, '-lgcc',
  ],
)
test('conformance-v3-kit0', run_guest,
  args: ['--v3-kit0', guest_v3_kit0_wbx],
  suite: 'system',
  timeout: 180,
)

# The functions kit (waterbox_functions.h, Chimera issue 711): a core's own
# Lua functions. A guest of six functions, built as a C core with -std=c11
# and every implicit declaration an error, answers the requests run_guest
# writes as Chimera does: the values of every type, a refusal, a function
# it does not have, the requests it cannot read, an answer too big; reads
# leave the savestate as it was, a write changes it.
kit_functions_wbx = custom_target('kit-functions.wbx',
  input: 'kit-functions.c',
  output: 'kit-functions.wbx',
  # the kit is a header: a change to it builds the guest again
  depend_files: files('../../source/guest/include/waterbox_functions.h'),
  command: [
    waterbox_guest_link + [waterbox_musl_gcc], waterbox_guest_cflags, waterbox_guest_ldflags,
    '-std=c11', '-Werror=implicit-function-declaration', '-o', '@OUTPUT@', '@INPUT@', waterbox_emulibc_obj, '-lgcc',
  ],
)
test('conformance-kit-functions', run_guest,
  args: ['--functions', kit_functions_wbx],
  suite: 'system',
  timeout: 60,
)

# Export Save Data through the windows kit (waterbox_windows.h): a core's
# files written into a zip by the kit's window as Chimera asks for it
# (run_guest --savedata), and the zip read by kit_savedata.py, which says what
# each case checks. Three builds of one core: its files served a window at a
# time; served whole; and with the kit's zip64 limit lowered to 64 KiB, so the
# zip64 records are made and read with small files on every run. The case with
# files of 2, 3 and 5 GiB needs about 9.7 GB of disk and some minutes, so it
# runs only with MINIBOX_BIG_TESTS=1 in the environment and is skipped otherwise.
kit_savedata_deps = files('../../source/guest/include/waterbox_windows.h')
kit_savedata_cmd = [waterbox_guest_link + [waterbox_musl_gcc], waterbox_guest_cflags, waterbox_guest_ldflags,
  '-std=c11', '-Werror=implicit-function-declaration']
kit_savedata_stream_wbx = custom_target('kit-savedata-stream.wbx',
  input: 'kit-savedata.c',
  output: 'kit-savedata-stream.wbx',
  depend_files: kit_savedata_deps,
  command: [kit_savedata_cmd, '-o', '@OUTPUT@', '@INPUT@', waterbox_emulibc_obj, '-lgcc'],
)
kit_savedata_whole_wbx = custom_target('kit-savedata-whole.wbx',
  input: 'kit-savedata.c',
  output: 'kit-savedata-whole.wbx',
  depend_files: kit_savedata_deps,
  command: [kit_savedata_cmd, '-DWHOLE', '-o', '@OUTPUT@', '@INPUT@', waterbox_emulibc_obj, '-lgcc'],
)
kit_savedata_zip64_wbx = custom_target('kit-savedata-zip64.wbx',
  input: 'kit-savedata.c',
  output: 'kit-savedata-zip64.wbx',
  depend_files: kit_savedata_deps,
  command: [kit_savedata_cmd, '-DWBX_SD_ZIP64_FROM=65536', '-o', '@OUTPUT@', '@INPUT@', waterbox_emulibc_obj, '-lgcc'],
)
kit_savedata_py = files('kit_savedata.py')
test('conformance-kit-savedata', find_program('python3'),
  args: [kit_savedata_py, 'classic', run_guest, meson.current_build_dir() / 'kit-savedata-classic',
    kit_savedata_stream_wbx, kit_savedata_whole_wbx],
  suite: 'system',
  timeout: 60,
)
test('conformance-kit-savedata-zip64', find_program('python3'),
  args: [kit_savedata_py, 'zip64-small', run_guest, meson.current_build_dir() / 'kit-savedata-zip64',
    kit_savedata_zip64_wbx, kit_savedata_stream_wbx],
  suite: 'system',
  timeout: 60,
)
test('conformance-kit-savedata-big', find_program('python3'),
  args: [kit_savedata_py, 'big', run_guest, meson.current_build_dir() / 'kit-savedata-big', kit_savedata_stream_wbx],
  suite: 'system',
  timeout: 1800,
)

# aarch64: return-address signing, which the distribution's libgcc is built
# with. A signed address is made with a key the host picks for each process,
# so one left in guest memory is another number in the next process, and the
# same movie saves different states (MACHINE-SPEC, "aarch64"; Chimera issue
# 721). The conformance guest is built here WITH signing: its object has
# signing instructions (check-wbx.sh refuses it, as it must), the linked image
# has none left (wbx-tp-rewrite.py made them nops), and the guest still passes
# the conformance run.
if host_machine.cpu_family() == 'aarch64'
  guest_signed_obj = custom_target('guest-signed.o',
    input: 'guest.c',
    output: 'guest-signed.o',
    command: [waterbox_musl_gcc, '-c', waterbox_guest_cflags, '-std=c11', '-mbranch-protection=standard',
      '-o', '@OUTPUT@', '@INPUT@'],
  )
  guest_signed_wbx = custom_target('guest-signed.wbx',
    input: guest_signed_obj,
    output: 'guest-signed.wbx',
    command: [
      waterbox_guest_link + [waterbox_musl_gcc], waterbox_guest_cflags, waterbox_guest_ldflags,
      '-o', '@OUTPUT@', '@INPUT@', waterbox_emulibc_obj, '-lgcc',
    ],
  )
  test('conformance-signed', run_guest,
    args: [guest_signed_wbx],
    suite: 'system',
    timeout: 120,
  )
  # check-wbx.sh reads the code with GNU binutils, which a Mac does not have
  if host_machine.system() == 'linux'
    check_wbx = files('../../source/guest/check-wbx.sh')
    # (refused for that reason, not for another: the message is asked for)
    test('conformance-signed-object-refused', find_program('sh'),
      args: ['-c', 'sh "$0" "$1" 2>&1 | grep "pointer-authentication instructions"', check_wbx, guest_signed_obj],
      suite: 'system',
    )
    # The linked image is checked whole on guest-v3.c built the same way, with
    # signing: guest.c reads x18 on purpose (EntryX18, the test of what the
    # host leaves in it), and check-wbx.sh refuses an image that touches x18.
    guest_v3_signed_wbx = custom_target('guest-v3-signed.wbx',
      input: 'guest-v3.c',
      output: 'guest-v3-signed.wbx',
      command: [
        waterbox_guest_link + [waterbox_musl_gcc], waterbox_guest_cflags, waterbox_guest_ldflags,
        '-std=c11', '-mbranch-protection=standard', '-o', '@OUTPUT@', '@INPUT@', waterbox_emulibc_obj, '-lgcc',
      ],
    )
    test('conformance-signed-unsigned', find_program('sh'),
      args: [check_wbx, guest_v3_signed_wbx],
      suite: 'system',
    )
    # check-wbx.sh refuses guest.c's image for x18 and for nothing else: the
    # one function it names is EntryX18, which reads x18 on purpose. Any other
    # name there (a libgcc member, musl) is code that touches x18 by mistake.
    test('check-wbx-x18-refused', find_program('sh'),
      args: ['-c', 'out="$(sh "$0" "$1" 2>&1)"; echo "$out"; ' +
        'echo "$out" | grep -q "uses x18, which is not the guest" && ' +
        '[ "$(echo "$out" | grep -c "^ ")" = 1 ] && echo "$out" | grep -q "^ *1  EntryX18$"',
        check_wbx, guest_wbx],
      suite: 'system',
    )
  endif
endif
