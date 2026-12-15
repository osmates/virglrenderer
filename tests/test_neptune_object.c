/*
 * Copyright 2026 Ngo Quoc Dat
 * SPDX-License-Identifier: MIT
 *
 * The object table against fake COM objects: a command reaches an object
 * only through an interface the object has at the registered pointer, and a
 * call takes only arguments of its own device.
 */

#include "config.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "neptune/npt_context.h"

static int tests_run = 0;
static int tests_failed = 0;

#define RUN_TEST(fn)                                     \
   do {                                                  \
      const char *only = getenv("NPT_TEST_ONLY");        \
      if (only && strcmp(only, #fn))                     \
         break;                                          \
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

#define SLOTS 160
#define ID 30
#define OTHER_ID 31

struct fake {
   void *const *vtbl;
   atomic_int refs;
   const GUID *iids[6];
   const GUID *elsewhere; /* an interface at another pointer */
   struct fake *other;
   struct fake *device;
   int queries;
   int calls;
};

static HRESULT NPT_STDMETHODCALLTYPE
fake_qi(void *self, const GUID *riid, void **out)
{
   struct fake *f = self;
   struct fake *found = NULL;
   if (!memcmp(riid, &NPT_IID_IUnknown, sizeof(*riid)))
      found = f;
   else
      f->queries++;
   if (f->elsewhere && !memcmp(riid, f->elsewhere, sizeof(*riid)))
      found = f->other;
   for (int i = 0; i < 6 && f->iids[i] && !found; i++)
      if (!memcmp(riid, f->iids[i], sizeof(*riid)))
         found = f;
   *out = found;
   if (!found)
      return NPT_E_NOINTERFACE;
   atomic_fetch_add(&found->refs, 1);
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
   return atomic_fetch_sub(&((struct fake *)self)->refs, 1) - 1;
}

/* Every other slot, so a call through the wrong interface is counted. */
static HRESULT NPT_STDMETHODCALLTYPE
fake_call(void *self)
{
   ((struct fake *)self)->calls++;
   return 0;
}

static void NPT_STDMETHODCALLTYPE
child11_get_device(void *self, struct fake **out)
{
   *out = ((struct fake *)self)->device;
   fake_add_ref(*out);
}

static HRESULT NPT_STDMETHODCALLTYPE
child_get_device(void *self, const GUID *riid, void **out)
{
   return fake_qi(((struct fake *)self)->device, riid, out);
}

static void *vtbl[SLOTS];
static void *child11_vtbl[SLOTS];
/* ID3D12DeviceChild and IDXGIDeviceSubObject have it at the same slot. */
static void *child_vtbl[SLOTS];

static void
init_vtbl(void)
{
   for (int i = 0; i < SLOTS; i++)
      vtbl[i] = (void *)fake_call;
   vtbl[0] = (void *)fake_qi;
   vtbl[1] = (void *)fake_add_ref;
   vtbl[2] = (void *)fake_release;
   memcpy(child11_vtbl, vtbl, sizeof(vtbl));
   child11_vtbl[NPT_VTBL_ID3D11DeviceChild_GetDevice] =
      (void *)child11_get_device;
   memcpy(child_vtbl, vtbl, sizeof(vtbl));
   child_vtbl[NPT_VTBL_ID3D12DeviceChild_GetDevice] = (void *)child_get_device;
   static_assert(NPT_VTBL_ID3D12DeviceChild_GetDevice ==
                    NPT_VTBL_IDXGIDeviceSubObject_GetDevice, "one slot");
}

#define FAKE(...) { .vtbl = vtbl, .refs = 1, .iids = { __VA_ARGS__ } }
#define CHILD(table, of, ...)                            \
   { .vtbl = table, .refs = 1, .device = of, .iids = { __VA_ARGS__ } }

static void
retire_fence(uint32_t ctx_id, uint32_t ring_idx, uint64_t fence_id)
{
   (void)ctx_id;
   (void)ring_idx;
   (void)fence_id;
}

static bool
call(struct npt_context *ctx, uint64_t id, uint32_t cmd_type)
{
   const struct npt_command_header cmd = {
      .cmd_type = cmd_type,
      .object_id = id,
      .cmd_size = sizeof(cmd),
   };
   return npt_context_submit_cmd(ctx, &cmd, sizeof(cmd));
}

struct args {
   uint8_t bytes[128];
   size_t size;
};

static void
put(struct args *a, const void *value, size_t size)
{
   memcpy(a->bytes + a->size, value, size);
   a->size += size;
}

static void
put_u32(struct args *a, uint32_t value)
{
   put(a, &value, sizeof(value));
}

static void
put_u64(struct args *a, uint64_t value)
{
   put(a, &value, sizeof(value));
}

/* True when `object` took the call. */
static bool
takes(struct npt_context *ctx, const struct fake *object, uint64_t id,
      uint32_t cmd_type, const struct args *a)
{
   struct args cmd = { 0 };
   const struct npt_command_header hdr = {
      .cmd_type = cmd_type,
      .object_id = id,
      .cmd_size = (uint32_t)(sizeof(hdr) + a->size),
   };
   put(&cmd, &hdr, sizeof(hdr));
   put(&cmd, a->bytes, a->size);
   const int calls = object->calls;
   return npt_context_submit_cmd(ctx, cmd.bytes, cmd.size) &&
          object->calls == calls + 1;
}

#define COM(iface, method)                               \
   NPT_CMD_TYPE(255, NPT_IFACE_ID_##iface, NPT_METHOD_##iface##_##method)

#define FLUSH                                            \
   NPT_CMD_TYPE(255, NPT_IFACE_ID_ID3D11DeviceContext,   \
                NPT_METHOD_ID3D11DeviceContext_Flush)
#define IS_CURRENT                                       \
   NPT_CMD_TYPE(255, NPT_IFACE_ID_IDXGIFactory1,         \
                NPT_METHOD_IDXGIFactory1_IsCurrent)

static int
test_unknown_object_is_asked(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx);
   struct fake factory = FAKE(&NPT_IID_IDXGIFactory, &NPT_IID_IDXGIFactory1);
   npt_context_register_object(ctx, ID, &factory, NPT_OBJECT_TYPE_IUNKNOWN);

   EXPECT(call(ctx, ID, FLUSH));
   EXPECT(factory.calls == 0);
   EXPECT(call(ctx, ID, IS_CURRENT));
   EXPECT(factory.calls == 1);
   EXPECT(call(ctx, ID, FLUSH));
   EXPECT(factory.calls == 1);
   EXPECT(factory.refs == 1);

   npt_context_destroy(ctx);
   return 1;
}

static int
test_base_object_is_asked_once(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx);
   struct fake old = FAKE(&NPT_IID_IDXGIFactory);
   struct fake new = FAKE(&NPT_IID_IDXGIFactory, &NPT_IID_IDXGIFactory1);
   npt_context_register_object(ctx, ID, &old, NPT_OBJECT_TYPE_IDXGIFACTORY);
   npt_context_register_object(ctx, OTHER_ID, &new,
                               NPT_OBJECT_TYPE_IDXGIFACTORY);

   EXPECT(call(ctx, ID, IS_CURRENT));
   EXPECT(old.calls == 0);
   for (int i = 0; i < 3; i++)
      EXPECT(call(ctx, OTHER_ID, IS_CURRENT));
   EXPECT(new.calls == 3);
   EXPECT(new.queries == 1);
   EXPECT(old.refs == 1 && new.refs == 1);

   npt_context_destroy(ctx);
   return 1;
}

static int
test_interface_at_another_pointer(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx);
   struct fake factory1 = FAKE(&NPT_IID_IDXGIFactory1);
   struct fake factory = FAKE(&NPT_IID_IDXGIFactory);
   factory.elsewhere = &NPT_IID_IDXGIFactory1;
   factory.other = &factory1;
   npt_context_register_object(ctx, ID, &factory,
                               NPT_OBJECT_TYPE_IDXGIFACTORY);

   EXPECT(call(ctx, ID, IS_CURRENT));
   EXPECT(factory.calls == 0 && factory1.calls == 0);
   EXPECT(factory1.refs == 1);

   npt_context_destroy(ctx);
   return 1;
}

static int
test_id_reused_for_another_object(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx);
   struct fake object = FAKE(&NPT_IID_IDXGIObject);
   struct fake factory = FAKE(&NPT_IID_IDXGIObject, &NPT_IID_IDXGIFactory,
                              &NPT_IID_IDXGIFactory1);
   npt_context_register_object(ctx, ID, &object, NPT_OBJECT_TYPE_IDXGIOBJECT);
   npt_context_register_object(ctx, ID, &factory,
                               NPT_OBJECT_TYPE_IDXGIFACTORY1);

   EXPECT(call(ctx, ID, IS_CURRENT));
   EXPECT(object.calls == 0);

   npt_context_destroy(ctx);
   return 1;
}

static int
test_query_gives_a_higher_tier_its_own_id(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx);
   struct fake factory1 = FAKE(&NPT_IID_IDXGIFactory, &NPT_IID_IDXGIFactory1);
   struct fake factory = FAKE(&NPT_IID_IDXGIFactory);
   factory.elsewhere = &NPT_IID_IDXGIFactory1;
   factory.other = &factory1;
   npt_context_register_object(ctx, ID, &factory,
                               NPT_OBJECT_TYPE_IDXGIFACTORY);

   struct npt_wire_object_ref ref;
   EXPECT(npt_context_query_interface(ctx, ID, &NPT_IID_IDXGIFactory1,
                                      OTHER_ID, &ref) == NPT_S_OK);
   EXPECT(ref.id == OTHER_ID);
   EXPECT(ref.type == NPT_OBJECT_TYPE_IDXGIFACTORY1);
   EXPECT(call(ctx, OTHER_ID, IS_CURRENT));
   EXPECT(factory.calls == 0 && factory1.calls == 1);
   EXPECT(factory.refs == 1 && factory1.refs == 2);

   npt_context_destroy(ctx);
   return 1;
}

static void
map_args(struct args *a, uint64_t id)
{
   put_u64(a, id);
   put_u32(a, 0);
   put_u32(a, D3D11_MAP_WRITE_DISCARD);
   put_u32(a, 0);
}

static void
draw_args(struct args *a, uint64_t id)
{
   put_u64(a, id);
   put_u32(a, 0);
}

static void
bind_args(struct args *a, uint64_t id)
{
   put_u32(a, 0);
   put_u32(a, 2);
   put_u64(a, 2);
   put_u64(a, 0);
   put_u64(a, id);
}

/* IDs of the first device's objects; the second's are one higher. */
#define DEVICE 40
#define CONTEXT 42
#define BUFFER 44
#define LIST 46
#define QUEUE 48
#define ALLOCATOR 50
#define TEXTURE 52

static void
copy_args(struct args *a, uint64_t id)
{
   put_u64(a, BUFFER);
   put_u64(a, id);
}

static int
test_d3d11_call_takes_its_own_devices_objects(void)
{
   static const struct {
      uint32_t cmd;
      void (*args)(struct args *, uint64_t);
      uint64_t id;
   } calls[] = {
      { COM(ID3D11DeviceContext, DrawInstancedIndirect), draw_args, BUFFER },
      { COM(ID3D11DeviceContext, PSSetConstantBuffers), bind_args, BUFFER },
      { COM(ID3D11DeviceContext, CopyResource), copy_args, BUFFER },
      { COM(ID3D11DeviceContext, ExecuteCommandList), draw_args, LIST },
   };
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx);
   struct fake device[2], context[2], buffer[2], list[2];
   for (int i = 0; i < 2; i++) {
      device[i] = (struct fake)FAKE(&NPT_IID_ID3D11Device);
      context[i] = (struct fake)CHILD(child11_vtbl, &device[i],
                                      &NPT_IID_ID3D11DeviceChild);
      buffer[i] = list[i] = context[i];
      npt_context_register_object(ctx, DEVICE + i, &device[i],
                                  NPT_OBJECT_TYPE_ID3D11DEVICE);
      npt_context_register_object(ctx, CONTEXT + i, &context[i],
                                  NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
      npt_context_register_object(ctx, BUFFER + i, &buffer[i],
                                  NPT_OBJECT_TYPE_ID3D11BUFFER);
      npt_context_register_object(ctx, LIST + i, &list[i],
                                  NPT_OBJECT_TYPE_ID3D11COMMANDLIST);
   }

   for (uint32_t i = 0; i < ARRAY_SIZE(calls); i++) {
      struct args own = { 0 }, other = { 0 };
      calls[i].args(&own, calls[i].id);
      calls[i].args(&other, calls[i].id + 1);
      /* Twice each, as the second finds the object in the decoder's cache. */
      for (int again = 0; again < 2; again++) {
         EXPECT(takes(ctx, &context[0], CONTEXT, calls[i].cmd, &own));
         EXPECT(!takes(ctx, &context[0], CONTEXT, calls[i].cmd, &other));
      }
   }

   /* A device's own call, which takes no object lock. */
   for (int i = 0; i < 2; i++) {
      struct args view = { 0 };
      put_u64(&view, BUFFER + i);
      put_u64(&view, 0);
      put_u64(&view, 0);
      EXPECT(takes(ctx, &device[0], DEVICE,
                   COM(ID3D11Device, CreateShaderResourceView), &view) == !i);
   }

   npt_context_destroy(ctx);
   for (int i = 0; i < 2; i++)
      EXPECT(device[i].refs == 1);
   return 1;
}

static int
test_d3d12_call_takes_its_own_devices_objects(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx);
   struct fake device[2], queue[2], list[2], allocator[2], texture[2];
   for (int i = 0; i < 2; i++) {
      device[i] = (struct fake)FAKE(&NPT_IID_ID3D12Device);
      queue[i] = (struct fake)CHILD(child_vtbl, &device[i],
                                    &NPT_IID_ID3D12DeviceChild);
      list[i] = allocator[i] = texture[i] = queue[i];
      npt_context_register_object(ctx, DEVICE + i, &device[i],
                                  NPT_OBJECT_TYPE_ID3D12DEVICE);
      npt_context_register_object(ctx, QUEUE + i, &queue[i],
                                  NPT_OBJECT_TYPE_ID3D12COMMANDQUEUE);
      npt_context_register_object(ctx, LIST + i, &list[i],
                                  NPT_OBJECT_TYPE_ID3D12GRAPHICSCOMMANDLIST);
      npt_context_register_object(ctx, ALLOCATOR + i, &allocator[i],
                                  NPT_OBJECT_TYPE_ID3D12COMMANDALLOCATOR);
      npt_context_register_object(ctx, TEXTURE + i, &texture[i],
                                  NPT_OBJECT_TYPE_ID3D12RESOURCE);
   }

   for (int i = 1; i >= 0; i--) {
      struct args reset = { 0 };
      put_u64(&reset, ALLOCATOR + i);
      put_u64(&reset, 0);
      EXPECT(takes(ctx, &list[0], LIST,
                   COM(ID3D12GraphicsCommandList, Reset), &reset) == !i);
   }
   for (int i = 0; i < 2; i++) {
      struct args copy = { 0 };
      put_u64(&copy, 1);
      put_u64(&copy, TEXTURE);
      put_u32(&copy, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX);
      put_u32(&copy, 0);
      put_u32(&copy, 0);
      put_u32(&copy, 0);
      put_u32(&copy, 0);
      put_u64(&copy, 1);
      put_u64(&copy, TEXTURE + i);
      put_u32(&copy, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX);
      put_u32(&copy, 0);
      put_u64(&copy, 0);
      EXPECT(takes(ctx, &list[0], LIST,
                   COM(ID3D12GraphicsCommandList, CopyTextureRegion),
                   &copy) == !i);

      struct args execute = { 0 };
      put_u32(&execute, 2);
      put_u64(&execute, 2);
      put_u64(&execute, LIST);
      put_u64(&execute, LIST + i);
      EXPECT(takes(ctx, &queue[0], QUEUE,
                   COM(ID3D12CommandQueue, ExecuteCommandLists),
                   &execute) == !i);
   }

   npt_context_destroy(ctx);
   return 1;
}

/* An object of no device goes to any, and any goes to it. */
static int
test_objects_of_no_device(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx);
   struct fake device = FAKE(&NPT_IID_ID3D11Device);
   struct fake output = FAKE(&NPT_IID_IDXGIOutput);
   struct fake swapchain =
      CHILD(child_vtbl, &device, &NPT_IID_IDXGIDeviceSubObject);
   npt_context_register_object(ctx, DEVICE, &device,
                               NPT_OBJECT_TYPE_ID3D11DEVICE);
   npt_context_register_object(ctx, ID, &output, NPT_OBJECT_TYPE_IDXGIOUTPUT);
   npt_context_register_object(ctx, OTHER_ID, &swapchain,
                               NPT_OBJECT_TYPE_IDXGISWAPCHAIN);

   struct args own = { 0 }, full = { 0 };
   put_u64(&own, DEVICE);
   put_u32(&own, 1);
   EXPECT(takes(ctx, &output, ID, COM(IDXGIOutput, TakeOwnership), &own));
   put_u32(&full, 1);
   put_u64(&full, ID);
   EXPECT(takes(ctx, &swapchain, OTHER_ID,
                COM(IDXGISwapChain, SetFullscreenState), &full));

   npt_context_destroy(ctx);
   return 1;
}

/* An id that names only IUnknown doesn't hide the object's device. */
static int
test_unknown_object_has_its_device(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx);
   struct fake device[2], context, buffer[2];
   for (int i = 0; i < 2; i++) {
      device[i] = (struct fake)FAKE(&NPT_IID_ID3D11Device);
      buffer[i] = (struct fake)CHILD(child11_vtbl, &device[i],
                                     &NPT_IID_ID3D11DeviceChild,
                                     &NPT_IID_ID3D11Resource,
                                     &NPT_IID_ID3D11Buffer);
      npt_context_register_object(ctx, BUFFER + i, &buffer[i],
                                  NPT_OBJECT_TYPE_IUNKNOWN);
   }
   context = (struct fake)CHILD(child11_vtbl, &device[0],
                                &NPT_IID_ID3D11DeviceChild);
   npt_context_register_object(ctx, CONTEXT, &context,
                               NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);

   for (int i = 0; i < 2; i++) {
      struct args a = { 0 };
      draw_args(&a, BUFFER + i);
      EXPECT(takes(ctx, &context, CONTEXT,
                   COM(ID3D11DeviceContext, DrawInstancedIndirect),
                   &a) == !i);
   }

   npt_context_destroy(ctx);
   return 1;
}

/* MAP_RESOURCE is the only way to a mapping: Map's own reply would carry the
 * host address of one. */
static int
test_map_calls_refused(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx);
   struct fake device = FAKE(&NPT_IID_ID3D11Device);
   struct fake device12 = FAKE(&NPT_IID_ID3D12Device);
   struct fake context = CHILD(child11_vtbl, &device,
                               &NPT_IID_ID3D11DeviceChild);
   struct fake buffer = context;
   struct fake resource = CHILD(child_vtbl, &device12,
                                &NPT_IID_ID3D12DeviceChild);
   struct fake surface = CHILD(child_vtbl, &device,
                               &NPT_IID_IDXGIDeviceSubObject,
                               &NPT_IID_IDXGISurface);
   npt_context_register_object(ctx, ID, &surface,
                               NPT_OBJECT_TYPE_IDXGISURFACE);
   npt_context_register_object(ctx, CONTEXT, &context,
                               NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
   npt_context_register_object(ctx, BUFFER, &buffer,
                               NPT_OBJECT_TYPE_ID3D11BUFFER);
   npt_context_register_object(ctx, TEXTURE, &resource,
                               NPT_OBJECT_TYPE_ID3D12RESOURCE);

   struct args map11 = { 0 }, unmap11 = { 0 }, map12 = { 0 };
   map_args(&map11, BUFFER);
   draw_args(&unmap11, BUFFER);
   put_u32(&map12, 0);
   put_u64(&map12, 0);
   EXPECT(!takes(ctx, &context, CONTEXT, COM(ID3D11DeviceContext, Map),
                 &map11));
   EXPECT(!takes(ctx, &context, CONTEXT, COM(ID3D11DeviceContext, Unmap),
                 &unmap11));
   EXPECT(!takes(ctx, &resource, TEXTURE, COM(ID3D12Resource, Map), &map12));
   EXPECT(!takes(ctx, &resource, TEXTURE, COM(ID3D12Resource, Unmap),
                 &map12));
   const struct args none = { 0 };
   EXPECT(!takes(ctx, &surface, ID, COM(IDXGISurface, Unmap), &none));

   /* Refused, not malformed: the same objects still take other calls. */
   EXPECT(takes(ctx, &surface, ID, COM(IDXGISurface, GetDesc), &none));
   EXPECT(takes(ctx, &context, CONTEXT,
                COM(ID3D11DeviceContext, DrawInstancedIndirect), &unmap11));
   EXPECT(takes(ctx, &resource, TEXTURE,
                COM(ID3D12Resource, GetGPUVirtualAddress), &none));

   npt_context_destroy(ctx);
   return 1;
}

int
main(void)
{
   init_vtbl();
   printf("neptune object tests:\n");
   RUN_TEST(test_unknown_object_is_asked);
   RUN_TEST(test_base_object_is_asked_once);
   RUN_TEST(test_interface_at_another_pointer);
   RUN_TEST(test_id_reused_for_another_object);
   RUN_TEST(test_query_gives_a_higher_tier_its_own_id);
   RUN_TEST(test_d3d11_call_takes_its_own_devices_objects);
   RUN_TEST(test_d3d12_call_takes_its_own_devices_objects);
   RUN_TEST(test_objects_of_no_device);
   RUN_TEST(test_unknown_object_has_its_device);
   RUN_TEST(test_map_calls_refused);
   printf("%d/%d passed\n", tests_run - tests_failed, tests_run);
   return tests_failed ? 1 : 0;
}
