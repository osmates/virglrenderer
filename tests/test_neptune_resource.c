/*
 * Copyright 2026 Ngo Quoc Dat
 * SPDX-License-Identifier: MIT
 *
 * RESOURCE_UPDATE, MAP and UNMAP against fake D3D objects: the payload
 * must cover what the backend reads, a copy stays inside what the
 * backend mapped, and a release ends what the resource left mapped.
 */

#include "config.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "virgl_context.h"
#include "neptune/npt_context.h"
#include "neptune/npt_resource.h"

static int tests_run = 0;
static int tests_failed = 0;

#define RUN_TEST(fn)                                     \
   do {                                                  \
      tests_run++;                                       \
      printf("  %-50s ", #fn);                           \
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

#define SHM_ID 7
#define SHM_SIZE 65536
#define CANARY 0xAA

/* One fake for every role: a D3D12 resource, a D3D11 buffer or texture,
 * or a D3D11 context; the vtable picks which. */
struct fake {
   void *const *vtbl;
   atomic_int refs;
   bool destroyed;
   D3D12_RESOURCE_DESC desc12;
   D3D11_RESOURCE_DIMENSION dim11;
   D3D11_BUFFER_DESC buffer11;
   D3D11_TEXTURE2D_DESC tex11;
   uint8_t *mem;
   UINT row_pitch, depth_pitch;
   int writes;
   int unmaps;
   size_t renames;   /* bytes a discard frees and takes anew, or 0 */
   int device;
   int maps;
};

static HRESULT NPT_STDMETHODCALLTYPE
fake_qi(void *self, const GUID *riid, void **out)
{
   (void)riid;
   atomic_fetch_add(&((struct fake *)self)->refs, 1);
   *out = self;
   return 0;
}

static uint32_t NPT_STDMETHODCALLTYPE
fake_add_ref(void *self)
{
   return atomic_fetch_add(&((struct fake *)self)->refs, 1) + 1;
}

static uint32_t NPT_STDMETHODCALLTYPE
fake_release(void *self)
{
   struct fake *f = self;
   const int left = atomic_fetch_sub(&f->refs, 1) - 1;
   if (!left)
      f->destroyed = true;
   return left;
}

static HRESULT NPT_STDMETHODCALLTYPE
res12_map(void *self, UINT sub, const D3D12_RANGE *range, void **data)
{
   (void)sub;
   (void)range;
   if (data)
      *data = ((struct fake *)self)->mem;
   return 0;
}

static void NPT_STDMETHODCALLTYPE
res12_unmap(void *self, UINT sub, const D3D12_RANGE *range)
{
   (void)sub;
   (void)range;
   ((struct fake *)self)->unmaps++;
}

static D3D12_RESOURCE_DESC *NPT_STDMETHODCALLTYPE
res12_get_desc(void *self, D3D12_RESOURCE_DESC *out)
{
   *out = ((struct fake *)self)->desc12;
   return out;
}

static HRESULT NPT_STDMETHODCALLTYPE
res12_write(void *self, UINT sub, const D3D12_BOX *box, const void *src,
            UINT row_pitch, UINT depth_pitch)
{
   (void)sub;
   (void)box;
   (void)src;
   (void)row_pitch;
   (void)depth_pitch;
   ((struct fake *)self)->writes++;
   return 0;
}

static void *const device11_vtbl[] = {
   [0] = (void *)fake_qi, [1] = (void *)fake_add_ref,
   [2] = (void *)fake_release,
};

static struct fake devices[2] = {
   { .vtbl = device11_vtbl, .refs = 1 }, { .vtbl = device11_vtbl, .refs = 1 },
};

static void NPT_STDMETHODCALLTYPE
child11_get_device(void *self, ID3D11Device **out)
{
   struct fake *device = &devices[((struct fake *)self)->device];
   fake_add_ref(device);
   *out = (ID3D11Device *)device;
}

static HRESULT NPT_STDMETHODCALLTYPE
child12_get_device(void *self, const GUID *riid, void **out)
{
   return fake_qi(&devices[((struct fake *)self)->device], riid, out);
}

static void NPT_STDMETHODCALLTYPE
res11_get_type(void *self, D3D11_RESOURCE_DIMENSION *out)
{
   *out = ((struct fake *)self)->dim11;
}

static void NPT_STDMETHODCALLTYPE
buffer11_get_desc(void *self, D3D11_BUFFER_DESC *out)
{
   *out = ((struct fake *)self)->buffer11;
}

static void NPT_STDMETHODCALLTYPE
tex11_get_desc(void *self, D3D11_TEXTURE2D_DESC *out)
{
   *out = ((struct fake *)self)->tex11;
}

static HRESULT NPT_STDMETHODCALLTYPE
ctx11_map(void *self, void *res, UINT sub, D3D11_MAP type, UINT flags,
          D3D11_MAPPED_SUBRESOURCE *out)
{
   (void)self;
   (void)sub;
   (void)flags;
   struct fake *r = res;
   r->maps++;
   if (r->renames && type == D3D11_MAP_WRITE_DISCARD) {
      uint8_t *mem = malloc(r->renames);
      memset(mem, CANARY, r->renames);
      free(r->mem);
      r->mem = mem;
   }
   out->pData = r->mem;
   out->RowPitch = r->row_pitch;
   out->DepthPitch = r->depth_pitch;
   return 0;
}

static void NPT_STDMETHODCALLTYPE
ctx11_unmap(void *self, void *res, UINT sub)
{
   (void)self;
   (void)sub;
   ((struct fake *)res)->unmaps++;
}

static void NPT_STDMETHODCALLTYPE
ctx11_update(void *self, void *res, UINT sub, const D3D11_BOX *box,
             const void *src, UINT row_pitch, UINT depth_pitch)
{
   (void)self;
   (void)sub;
   (void)box;
   (void)src;
   (void)row_pitch;
   (void)depth_pitch;
   ((struct fake *)res)->writes++;
}

static void NPT_STDMETHODCALLTYPE
ctx11_flush(void *self)
{
   (void)self;
}

static void *const res12_vtbl[] = {
   [0] = (void *)fake_qi, [1] = (void *)fake_add_ref,
   [2] = (void *)fake_release,
   [NPT_VTBL_ID3D12DeviceChild_GetDevice] = (void *)child12_get_device,
   [NPT_VTBL_ID3D12Resource_Map] = (void *)res12_map,
   [NPT_VTBL_ID3D12Resource_Unmap] = (void *)res12_unmap,
   [NPT_VTBL_ID3D12Resource_GetDesc] = (void *)res12_get_desc,
   [NPT_VTBL_ID3D12Resource_WriteToSubresource] = (void *)res12_write,
};

static void *const buffer11_vtbl[] = {
   [0] = (void *)fake_qi, [1] = (void *)fake_add_ref,
   [2] = (void *)fake_release,
   [NPT_VTBL_ID3D11DeviceChild_GetDevice] = (void *)child11_get_device,
   [NPT_VTBL_ID3D11Resource_GetType] = (void *)res11_get_type,
   [NPT_VTBL_ID3D11Buffer_GetDesc] = (void *)buffer11_get_desc,
};

static void *const tex11_vtbl[] = {
   [0] = (void *)fake_qi, [1] = (void *)fake_add_ref,
   [2] = (void *)fake_release,
   [NPT_VTBL_ID3D11DeviceChild_GetDevice] = (void *)child11_get_device,
   [NPT_VTBL_ID3D11Resource_GetType] = (void *)res11_get_type,
   [NPT_VTBL_ID3D11Texture2D_GetDesc] = (void *)tex11_get_desc,
};

static void *const ctx11_vtbl[] = {
   [0] = (void *)fake_qi, [1] = (void *)fake_add_ref,
   [2] = (void *)fake_release,
   [NPT_VTBL_ID3D11DeviceChild_GetDevice] = (void *)child11_get_device,
   [NPT_VTBL_ID3D11DeviceContext_Map] = (void *)ctx11_map,
   [NPT_VTBL_ID3D11DeviceContext_Unmap] = (void *)ctx11_unmap,
   [NPT_VTBL_ID3D11DeviceContext_UpdateSubresource] = (void *)ctx11_update,
   [NPT_VTBL_ID3D11DeviceContext_Flush] = (void *)ctx11_flush,
};

/* A fake owned by the object table, as a Create leaves it, with `mem`
 * bytes of canary behind its mapping. */
static struct fake *
fake_new(void *const *vtbl, size_t mem)
{
   struct fake *f = calloc(1, sizeof(*f));
   f->vtbl = vtbl;
   atomic_init(&f->refs, 1);
   if (mem) {
      f->mem = malloc(mem);
      memset(f->mem, CANARY, mem);
   }
   return f;
}

static void
fake_free(struct fake *f)
{
   free(f->mem);
   free(f);
}

static struct fake *
buffer12(uint64_t width, size_t mem)
{
   struct fake *f = fake_new(res12_vtbl, mem);
   f->desc12.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
   f->desc12.Width = width;
   f->desc12.Height = 1;
   f->desc12.DepthOrArraySize = 1;
   f->desc12.MipLevels = 1;
   return f;
}

static struct fake *
texture12(uint32_t w, uint32_t h, uint32_t format)
{
   struct fake *f = fake_new(res12_vtbl, 0);
   f->desc12.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
   f->desc12.Width = w;
   f->desc12.Height = h;
   f->desc12.DepthOrArraySize = 1;
   f->desc12.MipLevels = 1;
   f->desc12.Format = format;
   return f;
}

static struct fake *
texture11(uint32_t w, uint32_t h, uint32_t format, size_t mem)
{
   struct fake *f = fake_new(tex11_vtbl, mem);
   f->dim11 = D3D11_RESOURCE_DIMENSION_TEXTURE2D;
   f->tex11.Width = w;
   f->tex11.Height = h;
   f->tex11.MipLevels = 1;
   f->tex11.ArraySize = 1;
   f->tex11.Format = format;
   return f;
}

static void
retire_fence(uint32_t ctx_id, uint32_t ring_idx, uint64_t fence_id)
{
   (void)ctx_id;
   (void)ring_idx;
   (void)fence_id;
}

static struct npt_context *
make_context(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   struct virgl_context_blob blob;
   if (ctx && !npt_context_create_resource(ctx, SHM_ID, 0, SHM_SIZE, 0, &blob)) {
      npt_context_destroy(ctx);
      return NULL;
   }
   return ctx;
}

static uint8_t *
shm(struct npt_context *ctx)
{
   return npt_context_get_resource(ctx, SHM_ID)->u.data;
}

static bool
untouched(const uint8_t *p, size_t from, size_t to)
{
   for (size_t i = from; i < to; i++)
      if (p[i] != CANARY)
         return false;
   return true;
}

static uint8_t payload[SHM_SIZE];

static void
update(struct npt_context *ctx, uint64_t context_id, uint64_t id,
       uint32_t row_pitch, uint32_t byte_size, const D3D11_BOX *box)
{
   npt_resource_update(ctx, context_id, id, 0, row_pitch, 0, byte_size,
                       box != NULL, box ? box->left : 0, box ? box->top : 0,
                       box ? box->front : 0, box ? box->right : 0,
                       box ? box->bottom : 0, box ? box->back : 0, payload);
}

static HRESULT
map(struct npt_context *ctx, uint64_t context_id, uint64_t id,
    uint32_t access, uint64_t byte_size, uint32_t mip_rows,
    uint32_t *mapped_size)
{
   uint32_t row_pitch, depth_pitch, cookie;
   return npt_resource_map(ctx, context_id, id, 0, access, 0, SHM_ID,
                           NPT_MAP_RANGE_NULL, NPT_MAP_RANGE_NULL, byte_size,
                           mip_rows, mip_rows ? 1 : 0, 0, &row_pitch,
                           &depth_pitch, mapped_size, &cookie);
}

static HRESULT
unmap(struct npt_context *ctx, uint64_t context_id, uint64_t id,
      uint64_t byte_size)
{
   return npt_resource_unmap(ctx, context_id, id, 0, SHM_ID, 0, byte_size,
                             0, NPT_MAP_RANGE_NULL, NPT_MAP_RANGE_NULL);
}

static int
test_update_d3d12_payload_covers_rows(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   struct fake *tex = texture12(64, 64, 28);
   npt_context_register_object(ctx, 10, tex, NPT_OBJECT_TYPE_ID3D12RESOURCE);

   update(ctx, 0, 10, 256, 16, NULL);
   EXPECT(tex->writes == 0);
   update(ctx, 0, 10, 256, 64 * 256 - 1, NULL);
   EXPECT(tex->writes == 0);
   update(ctx, 0, 10, 256, 64 * 256, NULL);
   EXPECT(tex->writes == 1);

   npt_context_destroy(ctx);
   fake_free(tex);
   return 1;
}

static int
test_update_inverted_box(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   struct fake *tex = texture12(64, 64, 28);
   npt_context_register_object(ctx, 10, tex, NPT_OBJECT_TYPE_ID3D12RESOURCE);

   const D3D11_BOX inverted = { 10, 0, 0, 5, 1, 1 };
   update(ctx, 0, 10, 256, SHM_SIZE, &inverted);
   EXPECT(tex->writes == 0);

   npt_context_destroy(ctx);
   fake_free(tex);
   return 1;
}

static int
test_update_d3d11_payload_covers_box(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   struct fake *dc = fake_new(ctx11_vtbl, 0);
   struct fake *tex = texture11(64, 64, 28, 0);
   npt_context_register_object(ctx, 20, dc, NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
   npt_context_register_object(ctx, 21, tex, NPT_OBJECT_TYPE_ID3D11TEXTURE2D);

   const D3D11_BOX box = { 0, 0, 0, 64, 32, 1 };
   update(ctx, 20, 21, 256, 4096, &box);
   EXPECT(tex->writes == 0);
   /* The last row needs only its own bytes, not a full pitch. */
   update(ctx, 20, 21, 512, 31 * 512 + 256, &box);
   EXPECT(tex->writes == 1);

   npt_context_destroy(ctx);
   fake_free(tex);
   fake_free(dc);
   return 1;
}

static int
test_update_d3d11_bc_mip_box(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   struct fake *dc = fake_new(ctx11_vtbl, 0);
   struct fake *tex = texture11(2, 2, 71, 0);
   npt_context_register_object(ctx, 20, dc, NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
   npt_context_register_object(ctx, 21, tex, NPT_OBJECT_TYPE_ID3D11TEXTURE2D);

   /* A 2x2 BC1 mip takes a block-aligned box and one 8-byte block. */
   const D3D11_BOX box = { 0, 0, 0, 4, 4, 1 };
   update(ctx, 20, 21, 8, 8, &box);
   EXPECT(tex->writes == 1);

   npt_context_destroy(ctx);
   fake_free(tex);
   fake_free(dc);
   return 1;
}

static int
test_update_d3d11_packed_422(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   struct fake *dc = fake_new(ctx11_vtbl, 0);
   struct fake *tex = texture11(8, 4, 68, 0);
   npt_context_register_object(ctx, 20, dc, NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
   npt_context_register_object(ctx, 21, tex, NPT_OBJECT_TYPE_ID3D11TEXTURE2D);

   /* Two bytes a texel, in pairs: 8x4 is four rows of 16 bytes. */
   update(ctx, 20, 21, 16, 63, NULL);
   EXPECT(tex->writes == 0);
   update(ctx, 20, 21, 16, 64, NULL);
   EXPECT(tex->writes == 1);
   /* A 3-texel box reads two pairs. */
   const D3D11_BOX odd = { 4, 3, 0, 7, 4, 1 };
   update(ctx, 20, 21, 8, 7, &odd);
   EXPECT(tex->writes == 1);
   update(ctx, 20, 21, 8, 8, &odd);
   EXPECT(tex->writes == 2);

   npt_context_destroy(ctx);
   fake_free(tex);
   fake_free(dc);
   return 1;
}

static int
test_update_d3d11_buffer_box(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   struct fake *dc = fake_new(ctx11_vtbl, 0);
   struct fake *buf = fake_new(buffer11_vtbl, 0);
   buf->dim11 = D3D11_RESOURCE_DIMENSION_BUFFER;
   buf->buffer11.ByteWidth = 1024;
   npt_context_register_object(ctx, 20, dc, NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
   npt_context_register_object(ctx, 22, buf, NPT_OBJECT_TYPE_ID3D11BUFFER);

   const D3D11_BOX box = { 16, 0, 0, 528, 1, 1 };
   update(ctx, 20, 22, 0, 64, &box);
   EXPECT(buf->writes == 0);
   update(ctx, 20, 22, 0, 512, &box);
   EXPECT(buf->writes == 1);

   npt_context_destroy(ctx);
   fake_free(buf);
   fake_free(dc);
   return 1;
}

/* A box past the subresource is refused whatever the payload, and one that
 * ends on its edge, or on a small BC mip's last block, still runs. */
static int
test_update_box_outside_subresource(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   struct fake *dc = fake_new(ctx11_vtbl, 0);
   struct fake *tex = texture11(64, 64, 28, 0);
   struct fake *bc = texture11(2, 2, 71, 0);
   struct fake *buf = fake_new(buffer11_vtbl, 0);
   struct fake *tex12 = texture12(64, 64, 28);
   buf->dim11 = D3D11_RESOURCE_DIMENSION_BUFFER;
   buf->buffer11.ByteWidth = 1024;
   npt_context_register_object(ctx, 20, dc, NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
   npt_context_register_object(ctx, 21, tex, NPT_OBJECT_TYPE_ID3D11TEXTURE2D);
   npt_context_register_object(ctx, 22, buf, NPT_OBJECT_TYPE_ID3D11BUFFER);
   npt_context_register_object(ctx, 23, bc, NPT_OBJECT_TYPE_ID3D11TEXTURE2D);
   npt_context_register_object(ctx, 10, tex12, NPT_OBJECT_TYPE_ID3D12RESOURCE);

   static const D3D11_BOX tex_boxes[] = {
      { 60, 0, 0, 65, 1, 1 },
      { 0, 63, 0, 4, 65, 1 },
      { 0, 0, 0, 4, 1, 2 },
      { 0, 0, 1, 4, 1, 2 },
   };
   for (unsigned i = 0; i < ARRAY_SIZE(tex_boxes); i++) {
      update(ctx, 20, 21, 4096, SHM_SIZE, &tex_boxes[i]);
      update(ctx, 0, 10, 4096, SHM_SIZE, &tex_boxes[i]);
   }
   EXPECT(tex->writes == 0);
   EXPECT(tex12->writes == 0);
   const D3D11_BOX edge = { 60, 60, 0, 64, 64, 1 };
   update(ctx, 20, 21, 4096, SHM_SIZE, &edge);
   update(ctx, 0, 10, 4096, SHM_SIZE, &edge);
   EXPECT(tex->writes == 1);
   EXPECT(tex12->writes == 1);

   const D3D11_BOX past_block = { 0, 0, 0, 8, 4, 1 };
   update(ctx, 20, 23, 16, SHM_SIZE, &past_block);
   EXPECT(bc->writes == 0);
   const D3D11_BOX last_block = { 0, 0, 0, 4, 4, 1 };
   update(ctx, 20, 23, 8, SHM_SIZE, &last_block);
   EXPECT(bc->writes == 1);

   const D3D11_BOX past_end = { 1000, 0, 0, 1025, 1, 1 };
   update(ctx, 20, 22, 0, SHM_SIZE, &past_end);
   EXPECT(buf->writes == 0);
   const D3D11_BOX to_end = { 1000, 0, 0, 1024, 1, 1 };
   update(ctx, 20, 22, 0, SHM_SIZE, &to_end);
   EXPECT(buf->writes == 1);

   npt_context_destroy(ctx);
   fake_free(tex);
   fake_free(bc);
   fake_free(buf);
   fake_free(tex12);
   fake_free(dc);
   return 1;
}

static int
test_map_d3d12_buffer_bounded_by_width(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   struct fake *buf = buffer12(4096, SHM_SIZE);
   npt_context_register_object(ctx, 30, buf, NPT_OBJECT_TYPE_ID3D12RESOURCE);

   uint32_t mapped_size = 0;
   EXPECT(map(ctx, 0, 30, NPT_MAP_ACCESS_WRITE, SHM_SIZE, 0,
              &mapped_size) == NPT_S_OK);
   EXPECT(mapped_size == 4096);
   memset(shm(ctx), 0x55, SHM_SIZE);
   EXPECT(unmap(ctx, 0, 30, SHM_SIZE) == NPT_S_OK);
   EXPECT(buf->mem[4095] == 0x55);
   EXPECT(untouched(buf->mem, 4096, SHM_SIZE));

   npt_context_destroy(ctx);
   fake_free(buf);
   return 1;
}

static int
test_map_d3d12_texture_refused(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   struct fake *tex = texture12(64, 64, 28);
   tex->mem = malloc(16);
   npt_context_register_object(ctx, 31, tex, NPT_OBJECT_TYPE_ID3D12RESOURCE);

   uint32_t mapped_size = 0;
   EXPECT(map(ctx, 0, 31, NPT_MAP_ACCESS_WRITE, SHM_SIZE, 0,
              &mapped_size) == NPT_E_INVALIDARG);

   npt_context_destroy(ctx);
   fake_free(tex);
   return 1;
}

static int
test_map_d3d11_texture_bounded_by_pitches(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   struct fake *dc = fake_new(ctx11_vtbl, 0);
   struct fake *tex = texture11(16, 16, 28, SHM_SIZE);
   tex->row_pitch = 64;
   tex->depth_pitch = 1024;
   npt_context_register_object(ctx, 20, dc, NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
   npt_context_register_object(ctx, 23, tex, NPT_OBJECT_TYPE_ID3D11TEXTURE2D);

   uint32_t mapped_size = 0;
   EXPECT(map(ctx, 20, 23, NPT_MAP_ACCESS_WRITE, SHM_SIZE, 1000,
              &mapped_size) == NPT_S_OK);
   EXPECT(mapped_size == 1024);
   memset(shm(ctx), 0x55, SHM_SIZE);
   EXPECT(unmap(ctx, 20, 23, SHM_SIZE) == NPT_S_OK);
   EXPECT(untouched(tex->mem, 1024, SHM_SIZE));

   npt_context_destroy(ctx);
   fake_free(tex);
   fake_free(dc);
   return 1;
}

static int
test_map_d3d11_texture_past_32_bits(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   struct fake *dc = fake_new(ctx11_vtbl, 0);
   struct fake *tex = texture11(16384, 16384, 2, SHM_SIZE);
   tex->row_pitch = 262144;
   npt_context_register_object(ctx, 20, dc, NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
   npt_context_register_object(ctx, 23, tex, NPT_OBJECT_TYPE_ID3D11TEXTURE2D);

   uint32_t mapped_size = 0;
   EXPECT(map(ctx, 20, 23, NPT_MAP_ACCESS_WRITE, SHM_SIZE, 16384,
              &mapped_size) == NPT_E_INVALIDARG);

   npt_context_destroy(ctx);
   fake_free(tex);
   fake_free(dc);
   return 1;
}

/* A write map that discards nothing keeps the bytes the guest leaves alone,
 * whatever its slot held before. */
static int
test_map_write_keeps_the_rest(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   struct fake *dc = fake_new(ctx11_vtbl, 0);
   struct fake *tex = texture11(16, 16, 28, SHM_SIZE);
   tex->row_pitch = 64;
   tex->depth_pitch = 1024;
   struct fake *buf = buffer12(4096, SHM_SIZE);
   npt_context_register_object(ctx, 20, dc, NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
   npt_context_register_object(ctx, 23, tex, NPT_OBJECT_TYPE_ID3D11TEXTURE2D);
   npt_context_register_object(ctx, 30, buf, NPT_OBJECT_TYPE_ID3D12RESOURCE);

   uint32_t mapped_size = 0;
   memset(shm(ctx), 0x55, SHM_SIZE);
   EXPECT(map(ctx, 20, 23, NPT_MAP_ACCESS_WRITE, SHM_SIZE, 16,
              &mapped_size) == NPT_S_OK);
   memset(shm(ctx), 0x11, 16);
   EXPECT(unmap(ctx, 20, 23, SHM_SIZE) == NPT_S_OK);
   EXPECT(tex->mem[0] == 0x11 && tex->mem[15] == 0x11);
   EXPECT(untouched(tex->mem, 16, SHM_SIZE));

   memset(shm(ctx), 0x55, SHM_SIZE);
   EXPECT(map(ctx, 0, 30, NPT_MAP_ACCESS_READ | NPT_MAP_ACCESS_WRITE, SHM_SIZE,
              0, &mapped_size) == NPT_S_OK);
   memset(shm(ctx), 0x11, 16);
   EXPECT(unmap(ctx, 0, 30, SHM_SIZE) == NPT_S_OK);
   EXPECT(buf->mem[0] == 0x11 && buf->mem[15] == 0x11);
   EXPECT(untouched(buf->mem, 16, SHM_SIZE));

   npt_context_destroy(ctx);
   fake_free(buf);
   fake_free(tex);
   fake_free(dc);
   return 1;
}

/* The guest re-arms a D3D12 buffer's map before each submission and doesn't
 * wait, so what the app writes meanwhile reaches the slot before the map. */
static int
test_remap_d3d12_keeps_the_guests_writes(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   struct fake *buf = buffer12(4096, SHM_SIZE);
   npt_context_register_object(ctx, 30, buf, NPT_OBJECT_TYPE_ID3D12RESOURCE);

   uint32_t mapped_size = 0;
   EXPECT(map(ctx, 0, 30, NPT_MAP_ACCESS_READ | NPT_MAP_ACCESS_WRITE, SHM_SIZE,
              0, &mapped_size) == NPT_S_OK);
   EXPECT(unmap(ctx, 0, 30, SHM_SIZE) == NPT_S_OK);
   memset(shm(ctx), 0x11, 16);
   EXPECT(map(ctx, 0, 30, NPT_MAP_ACCESS_WRITE, SHM_SIZE, 0,
              &mapped_size) == NPT_S_OK);
   EXPECT(unmap(ctx, 0, 30, SHM_SIZE) == NPT_S_OK);
   EXPECT(buf->mem[0] == 0x11 && buf->mem[15] == 0x11);
   EXPECT(untouched(buf->mem, 16, SHM_SIZE));

   npt_context_destroy(ctx);
   fake_free(buf);
   return 1;
}

static int
test_unmap_after_the_buffer_moved(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   struct fake *dc = fake_new(ctx11_vtbl, 0);
   struct fake *buf = fake_new(buffer11_vtbl, 4096);
   buf->dim11 = D3D11_RESOURCE_DIMENSION_BUFFER;
   buf->buffer11.ByteWidth = 4096;
   buf->renames = 4096;
   npt_context_register_object(ctx, 20, dc, NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
   npt_context_register_object(ctx, 22, buf, NPT_OBJECT_TYPE_ID3D11BUFFER);

   const uint32_t access = NPT_MAP_ACCESS_WRITE | NPT_MAP_ACCESS_DISCARD;
   uint32_t mapped_size = 0;
   memset(shm(ctx), 0x55, SHM_SIZE);
   EXPECT(map(ctx, 20, 22, access, 4096, 0, &mapped_size) == NPT_S_OK);
   EXPECT(unmap(ctx, 20, 22, 4096) == NPT_S_OK);
   EXPECT(buf->mem[0] == 0x55 && buf->mem[4095] == 0x55);

   EXPECT(map(ctx, 20, 22, access, 4096, 0, &mapped_size) == NPT_S_OK);
   EXPECT(npt_resource_unmap(ctx, 20, 22, 0, SHM_ID, 0, 16, access,
                             NPT_MAP_RANGE_NULL, NPT_MAP_RANGE_NULL) ==
          NPT_S_OK);
   unmap(ctx, 20, 22, 4096);
   EXPECT(buf->mem[0] == 0x55 && buf->mem[15] == 0x55);
   EXPECT(untouched(buf->mem, 16, 4096));

   npt_context_destroy(ctx);
   fake_free(buf);
   fake_free(dc);
   return 1;
}

static int
test_unmap_window_past_the_memory(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   struct fake *dc = fake_new(ctx11_vtbl, 0);
   struct fake *buf = fake_new(buffer11_vtbl, 8192);
   buf->dim11 = D3D11_RESOURCE_DIMENSION_BUFFER;
   buf->buffer11.ByteWidth = 4096;
   npt_context_register_object(ctx, 20, dc, NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
   npt_context_register_object(ctx, 22, buf, NPT_OBJECT_TYPE_ID3D11BUFFER);

   /* The size brings the sum with the offset back to 0. */
   const uint32_t offset = SHM_SIZE + 4096;
   const uint32_t replayed = NPT_MAP_ACCESS_WRITE | NPT_MAP_ACCESS_DISCARD;
   uint32_t mapped_size = 0;
   EXPECT(map(ctx, 20, 22, NPT_MAP_ACCESS_WRITE, 4096, 0, &mapped_size) ==
          NPT_S_OK);
   EXPECT(npt_resource_unmap(ctx, 20, 22, 0, SHM_ID, offset,
                             -(uint64_t)offset, 0, NPT_MAP_RANGE_NULL,
                             NPT_MAP_RANGE_NULL) != NPT_S_OK);
   EXPECT(npt_resource_unmap(ctx, 20, 22, 0, SHM_ID, offset,
                             -(uint64_t)offset, replayed, NPT_MAP_RANGE_NULL,
                             NPT_MAP_RANGE_NULL) != NPT_S_OK);
   EXPECT(untouched(buf->mem, 0, 8192));

   npt_context_destroy(ctx);
   fake_free(buf);
   fake_free(dc);
   return 1;
}

/* A persistent map sees no UNMAP: the release is all that ends it. */
static int
test_release_ends_the_mapping(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   for (int persistent = 0; persistent < 2; persistent++) {
      struct fake *a = buffer12(4096, 8192);
      struct fake *b = buffer12(4096, 8192);
      npt_context_register_object(ctx, 32, a, NPT_OBJECT_TYPE_ID3D12RESOURCE);

      uint32_t mapped_size = 0;
      EXPECT(map(ctx, 0, 32, NPT_MAP_ACCESS_WRITE |
                 (persistent ? NPT_MAP_ACCESS_PERSISTENT : 0), 4096, 0,
                 &mapped_size) == NPT_S_OK);
      npt_context_release_object_ordered(ctx, 32, NULL, 0);
      EXPECT(a->destroyed);
      EXPECT(ctx->sync_maps.count == 0);

      /* The id now names another buffer, which is not mapped. */
      npt_context_register_object(ctx, 32, b, NPT_OBJECT_TYPE_ID3D12RESOURCE);
      memset(shm(ctx), 0x55, SHM_SIZE);
      EXPECT(unmap(ctx, 0, 32, 4096) != NPT_S_OK);
      EXPECT(untouched(a->mem, 0, 8192));
      EXPECT(untouched(b->mem, 0, 8192));
      npt_context_release_object_ordered(ctx, 32, NULL, 0);
      fake_free(a);
      fake_free(b);
   }
   npt_context_destroy(ctx);
   return 1;
}

static int
test_map_through_another_device(void)
{
   const uint32_t access = NPT_MAP_ACCESS_WRITE | NPT_MAP_ACCESS_DISCARD;
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   struct fake *dc = fake_new(ctx11_vtbl, 0);
   struct fake *other = fake_new(ctx11_vtbl, 0);
   struct fake *buf = fake_new(buffer11_vtbl, 4096);
   buf->dim11 = D3D11_RESOURCE_DIMENSION_BUFFER;
   buf->buffer11.ByteWidth = 4096;
   other->device = 1;
   npt_context_register_object(ctx, 20, dc, NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
   npt_context_register_object(ctx, 21, other, NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
   npt_context_register_object(ctx, 22, buf, NPT_OBJECT_TYPE_ID3D11BUFFER);
   memset(shm(ctx), 0x55, SHM_SIZE);

   uint32_t mapped_size = 0;
   EXPECT(map(ctx, 21, 22, access, 4096, 0, &mapped_size) != NPT_S_OK);
   EXPECT(npt_resource_unmap(ctx, 21, 22, 0, SHM_ID, 0, 4096, access,
                             NPT_MAP_RANGE_NULL, NPT_MAP_RANGE_NULL) !=
          NPT_S_OK);
   EXPECT(buf->maps == 0);

   update(ctx, 21, 22, 4096, 4096, NULL);
   EXPECT(buf->writes == 0);
   update(ctx, 20, 22, 4096, 4096, NULL);
   EXPECT(buf->writes == 1);

   EXPECT(map(ctx, 20, 22, access, 4096, 0, &mapped_size) == NPT_S_OK);
   EXPECT(unmap(ctx, 21, 22, 4096) != NPT_S_OK);
   EXPECT(buf->maps == 1);
   EXPECT(untouched(buf->mem, 0, 4096));

   npt_context_destroy(ctx);
   fake_free(buf);
   fake_free(other);
   fake_free(dc);
   return 1;
}

int
main(void)
{
   printf("neptune resource tests:\n");
   RUN_TEST(test_update_d3d12_payload_covers_rows);
   RUN_TEST(test_update_inverted_box);
   RUN_TEST(test_update_d3d11_payload_covers_box);
   RUN_TEST(test_update_d3d11_bc_mip_box);
   RUN_TEST(test_update_d3d11_packed_422);
   RUN_TEST(test_update_d3d11_buffer_box);
   RUN_TEST(test_update_box_outside_subresource);
   RUN_TEST(test_map_d3d12_buffer_bounded_by_width);
   RUN_TEST(test_map_d3d12_texture_refused);
   RUN_TEST(test_map_d3d11_texture_bounded_by_pitches);
   RUN_TEST(test_map_d3d11_texture_past_32_bits);
   RUN_TEST(test_map_write_keeps_the_rest);
   RUN_TEST(test_remap_d3d12_keeps_the_guests_writes);
   RUN_TEST(test_unmap_after_the_buffer_moved);
   RUN_TEST(test_unmap_window_past_the_memory);
   RUN_TEST(test_release_ends_the_mapping);
   RUN_TEST(test_map_through_another_device);
   printf("%d/%d passed\n", tests_run - tests_failed, tests_run);
   return tests_failed ? 1 : 0;
}
