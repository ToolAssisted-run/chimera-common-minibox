# The GPU bridge's master list and its generator (source/gl): the list is
# append-only, and the compatibility profile's entry points are generated,
# numbered and marked as the core profile's are (test_gl_list.py). On the
# machine that builds, not on a cross build: it compiles and runs a guest
# half for the host, with the host's C++ compiler.
cxx = find_program('c++', 'g++', 'clang++', required: false)
if not meson.is_cross_build() and cxx.found()
  test('test_gl_list', find_program('python3'),
    args: [files('test_gl_list.py'), meson.project_source_root(), meson.current_build_dir() / 'work', cxx.full_path()],
    suite: 'unit', timeout: 120)
endif
