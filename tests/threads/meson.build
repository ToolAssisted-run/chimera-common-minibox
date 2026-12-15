# Green-thread system test: a pthreaded guest (mutex + condvar + join) driven
# through the host. Requires the guest toolchain (guarded in ../meson.build).

guest_threads_wbx = custom_target('guest_threads.wbx',
  input: 'guest_threads.c',
  output: 'guest_threads.wbx',
  command: [
    waterbox_guest_link + [waterbox_musl_gcc], waterbox_guest_cflags, waterbox_guest_ldflags,
    '-std=c11', '-o', '@OUTPUT@', '@INPUT@', waterbox_emulibc_obj, '-lgcc',
  ],
)

# run_threads comes from ../runner (built for every target, cross included)
test('threads', run_threads,
  args: [guest_threads_wbx],
  suite: 'system',
  timeout: 120,
)

# The same guest without GuestFaultHandler, which a host with pages over 4 KiB
# (macOS, Asahi) refuses: its threads and thread locals run on every host.
guest_threads_nofault_wbx = custom_target('guest_threads_nofault.wbx',
  input: 'guest_threads.c',
  output: 'guest_threads_nofault.wbx',
  command: [
    waterbox_guest_link + [waterbox_musl_gcc], waterbox_guest_cflags, waterbox_guest_ldflags,
    '-std=c11', '-DNO_GUEST_FAULT_HANDLER', '-o', '@OUTPUT@', '@INPUT@', waterbox_emulibc_obj, '-lgcc',
  ],
)
test('threads-no-fault-handler', run_threads,
  args: ['--no-fault-handler', guest_threads_nofault_wbx],
  suite: 'system',
  timeout: 120,
)

# The same guest with 200 MiB of .bss after its code, past the 128 MiB an
# aarch64 branch reaches: its thread-pointer reads still reach their
# trampolines, which wbx-tp-rewrite.py puts in the room emulibc keeps in the
# code.
guest_threads_large_wbx = custom_target('guest_threads_large.wbx',
  input: 'guest_threads.c',
  output: 'guest_threads_large.wbx',
  command: [
    waterbox_guest_link + [waterbox_musl_gcc], waterbox_guest_cflags, waterbox_guest_ldflags,
    '-std=c11', '-DNO_GUEST_FAULT_HANDLER', '-DBALLAST_MIB=200', '-o', '@OUTPUT@', '@INPUT@', waterbox_emulibc_obj, '-lgcc',
  ],
)
test('threads-large-image', run_threads,
  args: ['--no-fault-handler', guest_threads_large_wbx],
  suite: 'system',
  timeout: 120,
)

# A host whose page is larger than the machine's (forced here, so any host runs
# it) cannot deliver the faults GuestFaultHandler waits for, and must refuse a
# guest that exports it, saying why (MACHINE-SPEC, guest fault forwarding).
test('threads-grouped-refused', run_threads,
  args: ['--refused', guest_threads_wbx],
  env: ['MB_HOST_PAGE=16384'],
  suite: 'system',
  timeout: 60,
)

# check-wbx.sh reads the image with GNU binutils, which macOS lacks. On x86-64
# a guest with non-empty PT_TLS must carry .wbx_fs_sites with zero non-patchable
# %fs references unless waterbox.config excludes macos-x86_64 from runsOn.
if host_machine.system() == 'linux' and host_machine.cpu_family() == 'x86_64'
  check_wbx = files('../../source/guest/check-wbx.sh')
  test('check-wbx-threads', find_program('sh'),
    args: [check_wbx, guest_threads_wbx],
    suite: 'system',
  )

  guest_tls_wbx = custom_target('guest_tls.wbx',
    input: 'guest_tls.c',
    output: 'guest_tls.wbx',
    command: [
      waterbox_guest_link + [waterbox_musl_gcc], waterbox_guest_cflags, waterbox_guest_ldflags,
      '-std=c11', '-o', '@OUTPUT@', '@INPUT@', waterbox_emulibc_obj, '-lgcc',
    ],
  )
  test('check-wbx-x86-tls-ok', find_program('sh'),
    args: [check_wbx, guest_tls_wbx],
    suite: 'system',
  )

  guest_tls_unrewritten_wbx = custom_target('guest_tls_unrewritten.wbx',
    input: 'guest_tls.c',
    output: 'guest_tls_unrewritten.wbx',
    command: [
      waterbox_musl_gcc, waterbox_guest_cflags, waterbox_guest_ldflags,
      '-std=c11', '-o', '@OUTPUT@', '@INPUT@', waterbox_emulibc_obj, '-lgcc',
    ],
  )
  test('check-wbx-x86-tls-no-sites', find_program('sh'),
    args: ['-c', 'if out="$(sh "$0" "$1" 2>&1)"; then echo "$out"; exit 1; fi; echo "$out"; echo "$out" | grep -q "without .wbx_fs_sites"',
      check_wbx, guest_tls_unrewritten_wbx],
    suite: 'system',
  )
  test('check-wbx-x86-tls-no-sites-excluded', find_program('python3'),
    args: ['-c', 'import json,os,subprocess,sys,tempfile; f=tempfile.NamedTemporaryFile("w",delete=False); json.dump(dict(runsOn=["linux-x86_64","windows-x86_64"]),f); f.close(); r=subprocess.run(["sh",sys.argv[1],sys.argv[2],f.name]); os.unlink(f.name); sys.exit(r.returncode)',
      check_wbx, guest_tls_unrewritten_wbx],
    suite: 'system',
  )
  test('check-wbx-x86-tls-no-sites-listed', find_program('python3'),
    args: ['-c', 'import json,os,subprocess,sys,tempfile; f=tempfile.NamedTemporaryFile("w",delete=False); json.dump(dict(runsOn=["linux-x86_64","macos-x86_64"]),f); f.close(); r=subprocess.run(["sh",sys.argv[1],sys.argv[2],f.name],stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True); os.unlink(f.name); print(r.stdout); sys.exit(0 if (r.returncode != 0 and "without .wbx_fs_sites" in r.stdout) else 1)',
      check_wbx, guest_tls_unrewritten_wbx],
    suite: 'system',
  )
  test('check-wbx-x86-tls-autodiscover-excluded', find_program('python3'),
    args: ['-c', 'import json,os,shutil,subprocess,sys,tempfile; d=tempfile.mkdtemp(); os.makedirs(os.path.join(d,"waterbox")); os.makedirs(os.path.join(d,"build","meson-guest")); json.dump(dict(runsOn=["linux-x86_64","windows-x86_64"]),open(os.path.join(d,"waterbox","waterbox.config"),"w")); w=os.path.join(d,"build","meson-guest","core.wbx"); shutil.copy2(sys.argv[2],w); r=subprocess.run(["sh",sys.argv[1],w]); shutil.rmtree(d); sys.exit(r.returncode)',
      check_wbx, guest_tls_unrewritten_wbx],
    suite: 'system',
  )

  guest_tls_direct_fs_wbx = custom_target('guest_tls_direct_fs.wbx',
    input: 'guest_tls.c',
    output: 'guest_tls_direct_fs.wbx',
    command: [
      waterbox_guest_link + [waterbox_musl_gcc], waterbox_guest_cflags, '-mtls-direct-seg-refs', waterbox_guest_ldflags,
      '-std=c11', '-o', '@OUTPUT@', '@INPUT@', waterbox_emulibc_obj, '-lgcc',
    ],
  )
  test('check-wbx-x86-tls-direct-fs', find_program('sh'),
    args: ['-c', 'if out="$(sh "$0" "$1" 2>&1)"; then echo "$out"; exit 1; fi; echo "$out"; echo "$out" | grep -q "non-patchable %fs"',
      check_wbx, guest_tls_direct_fs_wbx],
    suite: 'system',
  )
  test('check-wbx-x86-tls-direct-fs-excluded', find_program('python3'),
    args: ['-c', 'import json,os,subprocess,sys,tempfile; f=tempfile.NamedTemporaryFile("w",delete=False); json.dump(dict(runsOn=["linux-x86_64","windows-x86_64"]),f); f.close(); r=subprocess.run(["sh",sys.argv[1],sys.argv[2],f.name]); os.unlink(f.name); sys.exit(r.returncode)',
      check_wbx, guest_tls_direct_fs_wbx],
    suite: 'system',
  )
endif
