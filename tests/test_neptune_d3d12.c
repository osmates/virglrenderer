/*
 * Copyright 2026 Ngo Quoc Dat
 * SPDX-License-Identifier: MIT
 *
 * VIRGL_RENDERER_D3D12: the capset's D3D12 and DXIL bits and the D3D12
 * library slot, against stand-in backend libraries with and without
 * D3D12CreateDevice.
 */

#include "config.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <virglrenderer.h>

#include "drm/drm-uapi/virtgpu_drm.h"
#include "neptune/npt_library.h"
#include "neptune_hw.h"

#ifdef __APPLE__
#include <dlfcn.h>
#include <sys/stat.h>
#include <unistd.h>

#include "neptune/npt_macho.h"
#endif

#define D3D12 VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_D3D12
#define DXIL  VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_DXIL

#define DXMT_CAPS                                                  \
   (VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_TBDR |                       \
    VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_MSAA_RTV_FORCED_SC1 |        \
    VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_MAP_DEFAULT_BUFFERS |        \
    VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_SHADER_CACHE |               \
    VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_D3D11_EXTERNAL_BUFFERS)

static struct virgl_renderer_callbacks test_cbs = { .version = 1 };
static int cookie;
static int tests_run = 0;
static int tests_failed = 0;

#define RUN_TEST(fn)                                     \
   do {                                                  \
      tests_run++;                                       \
      printf("  %-56s ", #fn);                           \
      fflush(stdout);                                    \
      if (fn()) {                                        \
         printf("PASS\n");                               \
      } else {                                           \
         printf("FAIL\n");                               \
         tests_failed++;                                 \
      }                                                  \
   } while (0)

#define EXPECT(cond)                                     \
   do {                                                  \
      if (!(cond)) {                                     \
         fprintf(stderr, "    EXPECT failed: %s:%d: %s\n", \
                 __FILE__, __LINE__, #cond);             \
         return 0;                                       \
      }                                                  \
   } while (0)

static const char *
fixture(const char *name)
{
   const char *path = getenv(name);
   assert(path);
   return path;
}

/* The capset a renderer started with `flags` fills for `library`. */
static uint32_t
capset_caps(int flags, const char *library)
{
   virgl_renderer_set_d3d12_library(library);
   int r = virgl_renderer_init(&cookie,
                               VIRGL_RENDERER_NEPTUNE | VIRGL_RENDERER_NO_VIRGL |
                               VIRGL_RENDERER_RENDER_SERVER | flags,
                               &test_cbs);
   assert(r == 0);
   (void)r;

   struct virgl_renderer_capset_neptune caps;
   memset(&caps, 0xff, sizeof(caps));
   virgl_renderer_fill_caps(VIRTGPU_DRM_CAPSET_NEPTUNE, 0, &caps);
   virgl_renderer_cleanup(&cookie);
   virgl_renderer_set_d3d12_library(NULL);
   return caps.caps_flags;
}

static int
test_capset_without_the_flag_has_no_d3d12(void)
{
   const uint32_t caps = capset_caps(0, fixture("NPT_TEST_BACKEND_D3D12"));
   EXPECT(!(caps & (D3D12 | DXIL)));
#if defined(__APPLE__) && defined(__aarch64__)
   EXPECT(caps == DXMT_CAPS);
#endif
   return 1;
}

static int
test_capset_with_the_flag_and_a_d3d12_backend(void)
{
   const char *library = fixture("NPT_TEST_BACKEND_D3D12");
   const uint32_t caps = capset_caps(VIRGL_RENDERER_D3D12, library);
   EXPECT(caps & D3D12);
#if defined(__APPLE__) && defined(__aarch64__)
   EXPECT(caps == (DXMT_CAPS | D3D12 | DXIL));
#elif !defined(__APPLE__)
   EXPECT(!(caps & DXIL));
#endif
#ifdef __APPLE__
   /* Read, never loaded: the library tests below are the first to open it. */
   EXPECT(!dlopen(library, RTLD_NOLOAD));
#endif
   return 1;
}

static int
test_capset_with_the_flag_and_a_d3d11_backend(void)
{
   const uint32_t caps =
      capset_caps(VIRGL_RENDERER_D3D12, fixture("NPT_TEST_BACKEND_D3D11"));
   EXPECT(!(caps & D3D12));
#if defined(__APPLE__) && defined(__aarch64__)
   EXPECT(caps == DXMT_CAPS);
#endif
   return 1;
}

static int
test_capset_with_the_flag_and_no_backend(void)
{
   EXPECT(!(capset_caps(VIRGL_RENDERER_D3D12, "/nonexistent/libnpt.dylib") & D3D12));
#ifdef __APPLE__
   /* The default name is the render server's to resolve, not a file here. */
   EXPECT(!(capset_caps(VIRGL_RENDERER_D3D12, NULL) & D3D12));
#endif
   return 1;
}

static int
test_capset_overrides_need_the_flag(void)
{
   setenv("NPT_CAPSET_D3D12", "1", 1);
   setenv("NPT_CAPSET_CAPS", "0x41", 1);
   const uint32_t caps = capset_caps(0, fixture("NPT_TEST_BACKEND_D3D12"));
   unsetenv("NPT_CAPSET_CAPS");
   EXPECT(!(caps & (D3D12 | DXIL)));

   const uint32_t probed = capset_caps(VIRGL_RENDERER_D3D12, fixture("NPT_TEST_BACKEND_D3D11"));
   unsetenv("NPT_CAPSET_D3D12");
#ifdef ENABLE_NEPTUNE_CAPSET_OVERRIDES
   EXPECT(probed & D3D12);
#else
   /* Only a build with -Dcapset-overrides=true reads them. */
   EXPECT(!(probed & D3D12));
#endif

   setenv("NPT_CAPSET_CAPS", "0x22", 1);
   const uint32_t word = capset_caps(VIRGL_RENDERER_D3D12, fixture("NPT_TEST_BACKEND_D3D12"));
   unsetenv("NPT_CAPSET_CAPS");
#ifdef ENABLE_NEPTUNE_CAPSET_OVERRIDES
   EXPECT(word == 0x22u);
#else
   EXPECT(word == capset_caps(VIRGL_RENDERER_D3D12, fixture("NPT_TEST_BACKEND_D3D12")));
#endif
   return 1;
}

static void
point_slots_at(const char *path)
{
   setenv("NPT_D3D11_LIBRARY_PATH", path, 1);
   setenv("NPT_DXGI_LIBRARY_PATH", path, 1);
   setenv("NPT_D3D12_LIBRARY_PATH", path, 1);
}

static void
clear_slots(void)
{
   unsetenv("NPT_D3D11_LIBRARY_PATH");
   unsetenv("NPT_DXGI_LIBRARY_PATH");
   unsetenv("NPT_D3D12_LIBRARY_PATH");
}

static int
test_library_binds_d3d12_only_with_the_flag(void)
{
   point_slots_at(fixture("NPT_TEST_BACKEND_D3D12"));
   struct npt_d3d_library lib;

   EXPECT(npt_library_init(&lib, false));
   const bool off_ok = lib.pfn_D3D11CreateDevice && lib.pfn_CreateDXGIFactory1 &&
                       !lib.d3d12_module && !lib.pfn_D3D12CreateDevice &&
                       !lib.pfn_D3D12SerializeRootSignature &&
                       !lib.pfn_D3D12SerializeVersionedRootSignature &&
                       !lib.pfn_D3D11On12CreateDevice &&
                       !lib.pfn_darwin_open_existing_heap_from_fd &&
                       !lib.pfn_vkd3d_open_existing_heap_from_dmabuf;
   npt_library_fini(&lib);

   EXPECT(npt_library_init(&lib, true));
   bool on_ok = lib.pfn_D3D11CreateDevice && lib.pfn_D3D12CreateDevice &&
                lib.pfn_D3D12SerializeRootSignature &&
                lib.pfn_D3D12SerializeVersionedRootSignature &&
                lib.pfn_D3D11On12CreateDevice;
#ifdef __APPLE__
   on_ok = on_ok && lib.backend == NPT_BACKEND_DXMT &&
           lib.pfn_darwin_open_existing_heap_from_fd;
#else
   on_ok = on_ok && lib.pfn_vkd3d_open_existing_heap_from_dmabuf;
#endif
   npt_library_fini(&lib);
   clear_slots();

   EXPECT(off_ok);
   EXPECT(on_ok);
   return 1;
}

static int
test_library_without_d3d12_degrades(void)
{
   point_slots_at(fixture("NPT_TEST_BACKEND_D3D11"));
   struct npt_d3d_library lib;
   const bool loaded = npt_library_init(&lib, true);
   const bool ok = lib.pfn_D3D11CreateDevice && lib.pfn_CreateDXGIFactory1 &&
                   !lib.d3d12_module && !lib.pfn_D3D12CreateDevice &&
                   !lib.pfn_D3D11On12CreateDevice &&
                   !lib.pfn_darwin_open_existing_heap_from_fd;
   npt_library_fini(&lib);
   clear_slots();

   EXPECT(loaded);
   EXPECT(ok);
   return 1;
}

#ifdef __APPLE__
static int
test_library_gives_dxmt_shared_memory(void)
{
   point_slots_at(fixture("NPT_TEST_BACKEND_D3D11"));
   struct npt_d3d_library lib;
   EXPECT(npt_library_init(&lib, false));
   int (**create)(uint64_t) = dlsym(lib.d3d11_module, "npt_fixture_create");
   void (**release)(uint64_t) = dlsym(lib.d3d11_module, "npt_fixture_release");
   EXPECT(create && *create && release && *release);

   const uint64_t size = 4 * (uint64_t)getpagesize();
   const int fd = (*create)(size);
   struct stat st;
   const bool ok = fd >= 0 && !fstat(fd, &st) && (uint64_t)st.st_size == size;
   (*release)(size);
   close(fd);
   npt_library_fini(&lib);
   clear_slots();
   EXPECT(ok);
   return 1;
}

static int
test_macho_reads_exports_without_loading(void)
{
   const char *d3d12 = fixture("NPT_TEST_BACKEND_D3D12");
   const char *d3d11 = fixture("NPT_TEST_BACKEND_D3D11");
   EXPECT(npt_macho_exports(d3d12, "_D3D12CreateDevice"));
   EXPECT(npt_macho_exports(d3d12, "_D3D11CreateDevice"));
   EXPECT(npt_macho_exports(d3d11, "_D3D11CreateDevice"));
   EXPECT(!npt_macho_exports(d3d11, "_D3D12CreateDevice"));
   /* A prefix of an export, and an export's name with more after it. */
   EXPECT(!npt_macho_exports(d3d12, "_D3D12Create"));
   EXPECT(!npt_macho_exports(d3d12, "_D3D12CreateDeviceX"));
   EXPECT(!npt_macho_exports(d3d12, "D3D12CreateDevice"));
   EXPECT(!npt_macho_exports("/nonexistent/libnpt.dylib", "_D3D12CreateDevice"));
   /* Not a Mach-O file. */
   EXPECT(!npt_macho_exports(fixture("NPT_TEST_NOT_MACHO"), "_D3D12CreateDevice"));

   const char *universal = getenv("NPT_TEST_BACKEND_UNIVERSAL");
   if (universal) {
      EXPECT(npt_macho_exports(universal, "_D3D12CreateDevice"));
      EXPECT(!npt_macho_exports(universal, "_D3D12CreateDeviceX"));
   }
   return 1;
}
#endif

int
main(void)
{
   printf("Neptune D3D12 tests:\n");

   RUN_TEST(test_capset_without_the_flag_has_no_d3d12);
   RUN_TEST(test_capset_with_the_flag_and_a_d3d12_backend);
   RUN_TEST(test_capset_with_the_flag_and_a_d3d11_backend);
   RUN_TEST(test_capset_with_the_flag_and_no_backend);
   RUN_TEST(test_capset_overrides_need_the_flag);
   RUN_TEST(test_library_binds_d3d12_only_with_the_flag);
   RUN_TEST(test_library_without_d3d12_degrades);
#ifdef __APPLE__
   RUN_TEST(test_library_gives_dxmt_shared_memory);
   RUN_TEST(test_macho_reads_exports_without_loading);
#endif

   printf("\n%d/%d tests passed\n", tests_run - tests_failed, tests_run);
   return tests_failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
