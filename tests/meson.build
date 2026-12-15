#############################################################################
#
# Copyright (C) 2019 Collabora Ltd
#
# Permission is hereby granted, free of charge, to any person obtaining a
# copy of this software and associated documentation files (the "Software"),
# to deal in the Software without restriction, including without limitation
# the rights to use, copy, modify, merge, publish, distribute, sublicense,
# and/or sell copies of the Software, and to permit persons to whom the
# Software is furnished to do so, subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included
# in all copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
# OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
# THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
# OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
# ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
# OTHER DEALINGS IN THE SOFTWARE.
#

check_dep = dependency('check')

libvrtest_sources = [
   'testvirgl.c',
   'testvirgl.h',
   'testvirgl_encode.c',
   'testvirgl_encode.h',
]

libvrtest_depends = [
   libvirgl_dep,
   gallium_dep,
   check_dep,
]

if with_tracing == 'percetto'
   libvrtest_depends += [percetto_dep]
endif

libvrtest = static_library(
   'vrtest',
   libvrtest_sources,
   dependencies : libvrtest_depends
)

tests = [
   ['test_virgl_init', 'test_virgl_init.c'],
   ['test_virgl_fence', 'test_virgl_fence.c'],
   ['test_virgl_resource', 'test_virgl_resource.c'],
   ['test_virgl_transfer', 'test_virgl_transfer.c'],
   ['test_virgl_cmd', 'test_virgl_cmd.c'],
   ['test_virgl_cursor', 'test_virgl_cursor.c'],
   ['test_virgl_strbuf', 'test_virgl_strbuf.c'],
   ['test_virgl_limits', 'test_virgl_limits.c']
]

fuzzy_tests = [
   ['test_fuzzer_formats', 'test_fuzzer_formats.c'],
]

test_depends = [
   libvirglrenderer_dep,
   check_dep,
]

if with_tracing == 'percetto'
   test_depends += [percetto_dep]
endif

foreach t : tests
   test_virgl = executable(t[0], t[1], link_with: libvrtest,
                           dependencies : test_depends)
   test(t[0], test_virgl)
endforeach

# For some unknown reason running this test in paralel with the others
# breaks some tests, so run it sequentially until we figure out what
# goes wrong
test_virgl_gbm_resources = executable(
   'test_virgl_gbm_resources',
   'test_virgl_gbm_resources.c',
   link_with: libvrtest,
   dependencies : test_depends)

test('test_virgl_gbm_resources', test_virgl_gbm_resources, is_parallel : false)

fuzzytest_depends = [
   libvirglrenderer_dep,
   epoxy_dep,
]

if with_tracing == 'percetto'
   fuzzytest_depends += [percetto_dep]
endif

foreach t : fuzzy_tests
   test_virgl_fuzzy = executable(t[0], t[1], link_with: libvrtest,
                                 dependencies : fuzzytest_depends)
   test(t[0], test_virgl)
endforeach


if with_valgrind
   valgrind = find_program('valgrind')
   surpression_path = join_paths(meson.current_source_dir(), 'valgrind.suppressions')
   args = ['--leak-check=full', '--quiet', '--error-exitcode=3',
           '--suppressions='+ surpression_path]
   foreach t : tests
      test('valgrind-' + t[0],
           valgrind,
           args : args + [join_paths(meson.current_build_dir(), t[0])],
           timeout : 1800)
   endforeach
endif

if with_fuzzer
   subdir('fuzzer')
endif

if with_render_server != ''
   test_proxy_context = executable('test_proxy_context', 'test_proxy_context.c',
                                   include_directories : include_directories('../src'),
                                   dependencies : [libvirglrenderer_dep, drm_uapi_dep])
   test('test_proxy_context', test_proxy_context)
endif

if with_neptune
   dxn_headers_dep = dependency('directx-native-headers',
      fallback : ['directx-native', 'directx_native_headers_dep'])
   neptune_test_depends = [
      libvirglrenderer_dep,
      dxn_headers_dep,
   ]

   neptune_test_inc = include_directories('../src')

   neptune_tests = [
      ['test_neptune_init', 'test_neptune_init.c'],
      ['test_neptune_async_create', 'test_neptune_async_create.c'],
      ['test_neptune_lifetime', 'test_neptune_lifetime.c'],
      ['test_neptune_object', 'test_neptune_object.c'],
      ['test_neptune_ring_qos', 'test_neptune_ring_qos.c'],
      ['test_neptune_resource', 'test_neptune_resource.c'],
      ['test_neptune_serial', 'test_neptune_serial.c'],
   ]

   # Neptune init forks the render server, so point at the in-tree
   # binary instead of the install-prefix path baked into config.h.
   neptune_test_env = environment()
   neptune_test_env.set('RENDER_SERVER_EXEC_PATH',
                        virgl_render_server.full_path())

   foreach t : neptune_tests
      exe = executable(t[0], t[1],
                       include_directories : neptune_test_inc,
                       dependencies : neptune_test_depends)
      test(t[0], exe, env : neptune_test_env)
   endforeach

   # Stand-ins for a backend library with and without D3D12, which the
   # capset reads and the D3D12 test's loader opens.
   npt_fixture_d3d12 = shared_library('npt-fixture-d3d12',
      'neptune_backend_fixture.c',
      c_args : ['-DNPT_FIXTURE_D3D12'],
      dependencies : dxn_headers_dep,
      gnu_symbol_visibility : 'hidden')
   npt_fixture_d3d11 = shared_library('npt-fixture-d3d11',
      'neptune_backend_fixture.c',
      dependencies : dxn_headers_dep,
      gnu_symbol_visibility : 'hidden')
   neptune_d3d12_env = environment()
   neptune_d3d12_env.set('RENDER_SERVER_EXEC_PATH',
                         virgl_render_server.full_path())
   neptune_d3d12_env.set('NPT_TEST_BACKEND_D3D12', npt_fixture_d3d12.full_path())
   neptune_d3d12_env.set('NPT_TEST_BACKEND_D3D11', npt_fixture_d3d11.full_path())
   neptune_d3d12_env.set('NPT_TEST_NOT_MACHO',
                         meson.current_source_dir() / 'test_neptune_d3d12.c')
   if host_machine.system() == 'darwin'
      npt_fixture_universal = shared_library('npt-fixture-universal',
         'neptune_backend_fixture.c',
         c_args : ['-DNPT_FIXTURE_D3D12', '-arch', 'arm64', '-arch', 'x86_64'],
         link_args : ['-arch', 'arm64', '-arch', 'x86_64'],
         dependencies : dxn_headers_dep,
         gnu_symbol_visibility : 'hidden')
      neptune_d3d12_env.set('NPT_TEST_BACKEND_UNIVERSAL',
                            npt_fixture_universal.full_path())
   endif
   exe = executable('test_neptune_d3d12', 'test_neptune_d3d12.c',
                    include_directories : neptune_test_inc,
                    dependencies : neptune_test_depends)
   test('test_neptune_d3d12', exe, env : neptune_d3d12_env,
        depends : [npt_fixture_d3d12, npt_fixture_d3d11])
endif
