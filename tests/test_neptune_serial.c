/*
 * Copyright 2026 Ngo Quoc Dat
 * SPDX-License-Identifier: MIT
 *
 * Two rings on one object: a command list, the allocator a list records
 * into, or a D3D11 context runs one method at a time, and a release on
 * one ring waits for a call on another.  Each thread stands in for a ring
 * with its own decoder, but where a ring's end matters it is a live one;
 * the objects are fakes that count overlapping calls.
 */

#include "config.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "neptune/npt_context.h"
#include "neptune/npt_ring.h"
#include "neptune/neptune-protocol/npt_protocol_transport.h"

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

#define ROUNDS 300
#define CALL_US 30

/* How long each fake method takes; the bench runs them at 0. */
static int call_us = CALL_US;

struct fake {
   void *const *vtbl;
   atomic_int refs;
   atomic_int inside;
   atomic_int overlaps;
   /* Released to zero while a method was running on it. */
   atomic_int freed_inside;
   atomic_int calls;
   /* A list's allocator, as its last Reset left it. */
   struct fake *allocator;
   /* How many more of a list's Resets fail, leaving it as it was. */
   int fail_resets;
   D3D11_RESOURCE_DIMENSION dim11;
   D3D11_TEXTURE2D_DESC tex11;
   /* How long a method on it takes, when not call_us. */
   int hold_us;
   /* The threads its context calls came from, in order. */
   uintptr_t callers[1024];
   /* ID3D11Multithread::Enter and Leave reaching the host library, whose
    * lock belongs to a thread. */
   atomic_int host_enters;
   bool unprotected;
   /* A device's immediate context. */
   struct fake *immediate;
   /* Its device, when not the one all others share. */
   struct fake *device;
   /* Its ID3D11Multithread, at a pointer of its own. */
   struct fake_mt {
      void *const *vtbl;
      struct fake *of;
   } mt;
   _Atomic uint64_t value;
   atomic_int private_interfaces;
   /* A device's last CreateCommandList. */
   struct fake *created;
};

static void
pause_call(const struct fake *f)
{
   const int us = f && f->hold_us ? f->hold_us : call_us;
   if (us)
      usleep(us);
}

static void
enter(struct fake *f)
{
   if (atomic_fetch_add(&f->inside, 1))
      atomic_fetch_add(&f->overlaps, 1);
   atomic_fetch_add(&f->calls, 1);
}

static void
leave(struct fake *f)
{
   atomic_fetch_sub(&f->inside, 1);
}

static HRESULT NPT_STDMETHODCALLTYPE
fake_qi(void *self, const GUID *riid, void **out)
{
   struct fake *f = self;
   atomic_fetch_add(&f->refs, 1);
   if (!memcmp(riid, &NPT_IID_ID3D11Multithread, sizeof(*riid)))
      *out = &f->mt;
   else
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
   if (!left && atomic_load(&f->inside))
      atomic_fetch_add(&f->freed_inside, 1);
   return left;
}

/* Records into the list's allocator, as a host list does. */
static HRESULT NPT_STDMETHODCALLTYPE
list_close(void *self)
{
   struct fake *list = self;
   struct fake *allocator = list->allocator;
   enter(list);
   if (allocator)
      enter(allocator);
   pause_call(list);
   if (allocator)
      leave(allocator);
   leave(list);
   return 0;
}

static void NPT_STDMETHODCALLTYPE
list_execute_bundle(void *self, void *bundle_ptr)
{
   struct fake *list = self, *bundle = bundle_ptr;
   struct fake *allocator = bundle->allocator;
   enter(list);
   enter(bundle);
   if (allocator)
      enter(allocator);
   pause_call(bundle);
   if (allocator)
      leave(allocator);
   leave(bundle);
   leave(list);
}

static HRESULT NPT_STDMETHODCALLTYPE
list_reset(void *self, void *allocator, void *pso)
{
   (void)pso;
   struct fake *list = self;
   enter(list);
   if (list->fail_resets) {
      list->fail_resets--;
      leave(list);
      return NPT_E_INVALIDARG;
   }
   enter(allocator);
   list->allocator = allocator;
   pause_call(NULL);
   leave(allocator);
   leave(list);
   return 0;
}

static HRESULT NPT_STDMETHODCALLTYPE
allocator_reset(void *self)
{
   enter(self);
   pause_call(NULL);
   leave(self);
   return 0;
}

/* Walks each list in the allocator it recorded into. */
static void NPT_STDMETHODCALLTYPE
queue_execute(void *self, UINT count, void *const *lists)
{
   atomic_fetch_add(&((struct fake *)self)->calls, 1);
   for (UINT i = 0; i < count; i++) {
      struct fake *list = lists[i];
      struct fake *allocator = list->allocator;
      enter(list);
      if (allocator)
         enter(allocator);
      pause_call(list);
      if (allocator)
         leave(allocator);
      leave(list);
   }
}

static void NPT_STDMETHODCALLTYPE
ctx11_flush(void *self)
{
   struct fake *f = self;
   f->callers[atomic_load(&f->calls) % 1024] = (uintptr_t)pthread_self();
   enter(self);
   pause_call(self);
   leave(self);
}

static HRESULT NPT_STDMETHODCALLTYPE
mt_qi(void *self, const GUID *riid, void **out)
{
   return npt_com_query_interface(((struct fake_mt *)self)->of, riid, out);
}

static uint32_t NPT_STDMETHODCALLTYPE
mt_add_ref(void *self)
{
   return fake_add_ref(((struct fake_mt *)self)->of);
}

static uint32_t NPT_STDMETHODCALLTYPE
mt_release(void *self)
{
   return fake_release(((struct fake_mt *)self)->of);
}

static void NPT_STDMETHODCALLTYPE
mt_enter_leave(void *self)
{
   atomic_fetch_add(&((struct fake_mt *)self)->of->host_enters, 1);
}

static BOOL NPT_STDMETHODCALLTYPE
mt_get_protected(void *self)
{
   return !((struct fake_mt *)self)->of->unprotected;
}

static void *const mt_vtbl[] = {
   [0] = (void *)mt_qi, [1] = (void *)mt_add_ref, [2] = (void *)mt_release,
   [NPT_VTBL_ID3D11Multithread_Enter] = (void *)mt_enter_leave,
   [NPT_VTBL_ID3D11Multithread_Leave] = (void *)mt_enter_leave,
   [NPT_VTBL_ID3D11Multithread_GetMultithreadProtected] =
      (void *)mt_get_protected,
};

static void *const any_vtbl[] = {
   [0] = (void *)fake_qi, [1] = (void *)fake_add_ref,
   [2] = (void *)fake_release,
};
static struct fake any_device = { .vtbl = any_vtbl, .refs = 1 };

static void NPT_STDMETHODCALLTYPE
child11_get_device(void *self, void **out)
{
   struct fake *device = ((struct fake *)self)->device;
   *out = device ? device : &any_device;
   fake_add_ref(*out);
}

static HRESULT NPT_STDMETHODCALLTYPE
child12_get_device(void *self, const GUID *riid, void **out)
{
   struct fake *device = ((struct fake *)self)->device;
   return fake_qi(device ? device : &any_device, riid, out);
}

static void NPT_STDMETHODCALLTYPE
ctx11_update(void *self, void *res, UINT sub, const D3D11_BOX *box,
             const void *src, UINT row_pitch, UINT depth_pitch)
{
   (void)res;
   (void)sub;
   (void)box;
   (void)src;
   (void)row_pitch;
   (void)depth_pitch;
   enter(self);
   pause_call(NULL);
   leave(self);
}

static void NPT_STDMETHODCALLTYPE
res11_get_type(void *self, D3D11_RESOURCE_DIMENSION *out)
{
   *out = ((struct fake *)self)->dim11;
}

static void NPT_STDMETHODCALLTYPE
tex11_get_desc(void *self, D3D11_TEXTURE2D_DESC *out)
{
   *out = ((struct fake *)self)->tex11;
}

static void *const list_vtbl[] = {
   [0] = (void *)fake_qi, [1] = (void *)fake_add_ref,
   [2] = (void *)fake_release,
   [NPT_VTBL_ID3D12DeviceChild_GetDevice] = (void *)child12_get_device,
   [NPT_VTBL_ID3D12GraphicsCommandList_Close] = (void *)list_close,
   [NPT_VTBL_ID3D12GraphicsCommandList_Reset] = (void *)list_reset,
   [NPT_VTBL_ID3D12GraphicsCommandList_ExecuteBundle] =
      (void *)list_execute_bundle,
};

static struct fake *fake_new(void *const *vtbl);

/* A list recording into `allocator`, as the host's Create leaves it. */
static HRESULT NPT_STDMETHODCALLTYPE
device_create_list(void *self, UINT node_mask, D3D12_COMMAND_LIST_TYPE type,
                   void *allocator, void *pso, const IID *riid, void **out)
{
   (void)node_mask;
   (void)type;
   (void)pso;
   (void)riid;
   struct fake *list = fake_new(list_vtbl);
   list->allocator = allocator;
   ((struct fake *)self)->created = list;
   *out = list;
   return 0;
}

static UINT64 NPT_STDMETHODCALLTYPE
fence_get_value(void *self)
{
   return atomic_load(&((struct fake *)self)->value);
}

static HRESULT NPT_STDMETHODCALLTYPE
fence_set_event(void *self, UINT64 value, HANDLE event)
{
   (void)value;
   (void)event;
   enter(self);
   leave(self);
   return 0;
}

static void *const fence_vtbl[] = {
   [0] = (void *)fake_qi, [1] = (void *)fake_add_ref,
   [2] = (void *)fake_release,
   [NPT_VTBL_ID3D12DeviceChild_GetDevice] = (void *)child12_get_device,
   [NPT_VTBL_ID3D12Fence_GetCompletedValue] = (void *)fence_get_value,
   [NPT_VTBL_ID3D12Fence_SetEventOnCompletion] = (void *)fence_set_event,
};

static void *const device_vtbl[] = {
   [0] = (void *)fake_qi, [1] = (void *)fake_add_ref,
   [2] = (void *)fake_release,
   [NPT_VTBL_ID3D12Device_CreateCommandList] = (void *)device_create_list,
};

static void *const allocator_vtbl[] = {
   [0] = (void *)fake_qi, [1] = (void *)fake_add_ref,
   [2] = (void *)fake_release,
   [NPT_VTBL_ID3D12DeviceChild_GetDevice] = (void *)child12_get_device,
   [NPT_VTBL_ID3D12CommandAllocator_Reset] = (void *)allocator_reset,
};

static void *const queue_vtbl[] = {
   [0] = (void *)fake_qi, [1] = (void *)fake_add_ref,
   [2] = (void *)fake_release,
   [NPT_VTBL_ID3D12DeviceChild_GetDevice] = (void *)child12_get_device,
   [NPT_VTBL_ID3D12CommandQueue_ExecuteCommandLists] = (void *)queue_execute,
};

static void *const ctx11_vtbl[] = {
   [0] = (void *)fake_qi, [1] = (void *)fake_add_ref,
   [2] = (void *)fake_release,
   [NPT_VTBL_ID3D11DeviceChild_GetDevice] = (void *)child11_get_device,
   [NPT_VTBL_ID3D11DeviceContext_UpdateSubresource] = (void *)ctx11_update,
   [NPT_VTBL_ID3D11DeviceContext_Flush] = (void *)ctx11_flush,
};

static HRESULT NPT_STDMETHODCALLTYPE
device11_qi(void *self, const GUID *riid, void **out)
{
   if (!memcmp(riid, &NPT_IID_ID3D11DeviceContext, sizeof(*riid)) ||
       !memcmp(riid, &NPT_IID_ID3D11DeviceChild, sizeof(*riid)) ||
       !memcmp(riid, &NPT_IID_ID3D12DeviceChild, sizeof(*riid)) ||
       !memcmp(riid, &NPT_IID_IDXGIDeviceSubObject, sizeof(*riid))) {
      *out = NULL;
      return NPT_E_NOINTERFACE;
   }
   return fake_qi(self, riid, out);
}

static void NPT_STDMETHODCALLTYPE
device11_get_context(void *self, void **out)
{
   struct fake *dc = ((struct fake *)self)->immediate;
   fake_add_ref(dc);
   *out = dc;
}

static void *const device11_vtbl[] = {
   [0] = (void *)device11_qi, [1] = (void *)fake_add_ref,
   [2] = (void *)fake_release,
   [NPT_VTBL_ID3D11Device_GetImmediateContext] = (void *)device11_get_context,
};

static HRESULT NPT_STDMETHODCALLTYPE
set_private_interface(void *self, const GUID *guid, void *iface)
{
   (void)guid;
   (void)iface;
   atomic_fetch_add(&((struct fake *)self)->private_interfaces, 1);
   return 0;
}

static void *const private_vtbl[] = {
   [0] = (void *)fake_qi, [1] = (void *)fake_add_ref,
   [2] = (void *)fake_release,
   [NPT_VTBL_ID3D11DeviceChild_GetDevice] = (void *)child11_get_device,
   [NPT_VTBL_IDXGIObject_SetPrivateDataInterface] =
      (void *)set_private_interface,
   [NPT_VTBL_ID3D11DeviceChild_SetPrivateDataInterface] =
      (void *)set_private_interface,
   [NPT_VTBL_ID3D11VideoDevice_SetPrivateDataInterface] =
      (void *)set_private_interface,
   [NPT_VTBL_ID3D11Device_SetPrivateDataInterface] =
      (void *)set_private_interface,
   [NPT_VTBL_ID3D12Object_SetPrivateDataInterface] =
      (void *)set_private_interface,
};

static void *const tex11_vtbl[] = {
   [0] = (void *)fake_qi, [1] = (void *)fake_add_ref,
   [2] = (void *)fake_release,
   [NPT_VTBL_ID3D11DeviceChild_GetDevice] = (void *)child11_get_device,
   [NPT_VTBL_ID3D11Resource_GetType] = (void *)res11_get_type,
   [NPT_VTBL_ID3D11Texture2D_GetDesc] = (void *)tex11_get_desc,
};

/* Owned by the object table, as a Create leaves it. */
static struct fake *
fake_new(void *const *vtbl)
{
   struct fake *f = calloc(1, sizeof(*f));
   f->vtbl = vtbl;
   f->mt = (struct fake_mt){ mt_vtbl, f };
   atomic_init(&f->refs, 1);
   return f;
}

/* A command stream, as a guest ring carries it. */
struct stream {
   uint8_t bytes[4096];
   size_t size;
};

static void
put(struct stream *s, const void *data, size_t size)
{
   memcpy(s->bytes + s->size, data, size);
   s->size += size;
}

static void
put_u32(struct stream *s, uint32_t v)
{
   put(s, &v, sizeof(v));
}

static void
put_u64(struct stream *s, uint64_t v)
{
   put(s, &v, sizeof(v));
}

static size_t
begin_call(struct stream *s, uint16_t iface, uint8_t method, uint64_t self)
{
   const size_t at = s->size;
   const struct npt_command_header hdr = {
      .cmd_type = NPT_CMD_TYPE(255, iface, method),
      .object_id = self,
   };
   put(s, &hdr, sizeof(hdr));
   return at;
}

static void
end_call(struct stream *s, size_t at)
{
   struct npt_command_header *hdr = (void *)(s->bytes + at);
   hdr->cmd_size = (uint32_t)(s->size - at);
}

#define METHOD_LIST_CLOSE 0
#define METHOD_LIST_RESET 1
#define METHOD_LIST_EXECUTE_BUNDLE 18
#define METHOD_ALLOCATOR_RESET 0
#define METHOD_QUEUE_EXECUTE 2
#define METHOD_DEVICE_CREATE_LIST 5
#define METHOD_CTX11_FLUSH 104
#define METHOD_MT_ENTER 0
#define METHOD_MT_LEAVE 1
#define METHOD_FENCE_SET_EVENT 1

static void
call_list_close(struct stream *s, uint64_t list)
{
   end_call(s, begin_call(s, NPT_IFACE_ID_ID3D12GraphicsCommandList,
                          METHOD_LIST_CLOSE, list));
}

static void
call_list_reset(struct stream *s, uint64_t list, uint64_t allocator)
{
   const size_t at = begin_call(s, NPT_IFACE_ID_ID3D12GraphicsCommandList,
                                METHOD_LIST_RESET, list);
   put_u64(s, allocator);
   put_u64(s, 0);
   end_call(s, at);
}

static void
call_allocator_reset(struct stream *s, uint64_t allocator)
{
   end_call(s, begin_call(s, NPT_IFACE_ID_ID3D12CommandAllocator,
                          METHOD_ALLOCATOR_RESET, allocator));
}

static void
call_execute(struct stream *s, uint64_t queue, uint64_t list)
{
   const size_t at = begin_call(s, NPT_IFACE_ID_ID3D12CommandQueue,
                                METHOD_QUEUE_EXECUTE, queue);
   put_u32(s, 1);
   put_u64(s, 1);
   put_u64(s, list);
   end_call(s, at);
}

static void
call_execute_two(struct stream *s, uint64_t queue, uint64_t first,
                 uint64_t second)
{
   const size_t at = begin_call(s, NPT_IFACE_ID_ID3D12CommandQueue,
                                METHOD_QUEUE_EXECUTE, queue);
   put_u32(s, 2);
   put_u64(s, 2);
   put_u64(s, first);
   put_u64(s, second);
   end_call(s, at);
}

static void
call_execute_bundle(struct stream *s, uint64_t list, uint64_t bundle)
{
   const size_t at = begin_call(s, NPT_IFACE_ID_ID3D12GraphicsCommandList,
                                METHOD_LIST_EXECUTE_BUNDLE, list);
   put_u64(s, bundle);
   end_call(s, at);
}

static void
call_create_list(struct stream *s, uint64_t device, uint64_t allocator,
                 uint64_t list)
{
   const size_t at = begin_call(s, NPT_IFACE_ID_ID3D12Device,
                                METHOD_DEVICE_CREATE_LIST, device);
   put_u32(s, 0);
   put_u32(s, D3D12_COMMAND_LIST_TYPE_DIRECT);
   put_u64(s, allocator);
   put_u64(s, 0);
   put_u64(s, 1);
   static const uint8_t iid[16];
   put(s, iid, sizeof(iid));
   put_u64(s, list);
   end_call(s, at);
}

static void
call_fence_set_event(struct stream *s, uint64_t fence, uint64_t event)
{
   const size_t at = begin_call(s, NPT_IFACE_ID_ID3D12Fence,
                                METHOD_FENCE_SET_EVENT, fence);
   put_u64(s, 1);
   put_u64(s, event);
   end_call(s, at);
}

static void
call_mt(struct stream *s, uint64_t multithread, uint8_t method)
{
   end_call(s, begin_call(s, NPT_IFACE_ID_ID3D11Multithread, method,
                          multithread));
}

static void
call_ctx11_flush(struct stream *s, uint64_t context)
{
   end_call(s, begin_call(s, NPT_IFACE_ID_ID3D11DeviceContext,
                          METHOD_CTX11_FLUSH, context));
}

static void
call_set_private_interface(struct stream *s, uint16_t iface, uint8_t method,
                           uint64_t self, uint64_t data)
{
   const size_t at = begin_call(s, iface, method, self);
   put_u64(s, 1);
   static const uint8_t guid[16] = { 1 };
   put(s, guid, sizeof(guid));
   put_u64(s, data);
   end_call(s, at);
}

/* RESOURCE_UPDATE of a whole 4x4 RGBA8 texture through `context`. */
static void
call_resource_update(struct stream *s, uint64_t context, uint64_t texture)
{
   struct npt_cmd_resource_update cmd = {
      .header = {
         .cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RESOURCE,
                                           NPT_TRANSPORT_RESOURCE_UPDATE),
         .object_id = texture,
         .cmd_size = sizeof(cmd) + 64,
      },
      .row_pitch = 16,
      .depth_pitch = 64,
      .byte_size = 64,
      .context_id = context,
   };
   put(s, &cmd, sizeof(cmd));
   static const uint8_t payload[64];
   put(s, payload, sizeof(payload));
}

/* One ring: its own decoder, encoder and dispatch, as npt_ring_create
 * sets them up. */
struct ring {
   struct npt_context *ctx;
   atomic_bool fatal;
   struct npt_cs_decoder dec;
   struct npt_cs_encoder enc;
   struct npt_dispatch_context dispatch;
   struct stream stream;
   int rounds;
   /* When set, the ring runs until it turns true instead. */
   atomic_bool *until;
   bool ok;
   pthread_t thread;
};

static void
ring_init(struct ring *r, struct npt_context *ctx)
{
   memset(r, 0, sizeof(*r));
   r->ctx = ctx;
   npt_cs_decoder_init(&r->dec, &r->fatal);
   npt_cs_encoder_init(&r->enc, ctx, &r->fatal);
   r->dispatch = ctx->dispatch;
   r->dispatch.decoder = &r->dec;
   r->dispatch.encoder = &r->enc;
   npt_context_add_dispatcher(ctx, &r->dec);
}

static void
ring_fini(struct ring *r)
{
   npt_context_remove_dispatcher(r->ctx, &r->dec);
   npt_cs_decoder_fini(&r->dec);
   npt_cs_encoder_fini(&r->enc);
}

static bool
ring_submit(struct ring *r)
{
   npt_cs_decoder_set_buffer_stream(&r->dec, r->stream.bytes,
                                    r->stream.size);
   while (npt_cs_decoder_has_command(&r->dec)) {
      if (!npt_context_dispatch_one_command(r->ctx, &r->dispatch, &r->dec,
                                            &r->enc))
         return false;
   }
   npt_cs_decoder_reset(&r->dec);
   return true;
}

static void *
ring_main(void *arg)
{
   struct ring *r = arg;
   r->ok = true;
   for (int i = 0; (r->until ? !atomic_load(r->until) : i < r->rounds) && r->ok;
        i++)
      r->ok = ring_submit(r);
   return NULL;
}

static void
ring_start(struct ring *r, int rounds)
{
   r->rounds = rounds;
   pthread_create(&r->thread, NULL, ring_main, r);
}

static void
ring_start_until(struct ring *r, atomic_bool *until)
{
   r->until = until;
   pthread_create(&r->thread, NULL, ring_main, r);
}

static bool
ring_join(struct ring *r)
{
   pthread_join(r->thread, NULL);
   return r->ok;
}

/* A live ring on memory of its own, with npt_ring.c's thread. */
#define LIVE_BUFFER 65536u

struct live_ring {
   struct npt_ring *ring;
   struct npt_resource res;
   uint32_t tail;
   _Alignas(4096) uint8_t mem[4096 + LIVE_BUFFER];
};

static struct live_ring *
live_new(struct npt_context *ctx)
{
   struct live_ring *l = aligned_alloc(4096, sizeof(*l));
   memset(l, 0, sizeof(*l));
   l->res.u.data = l->mem;
   l->res.size = sizeof(l->mem);
   const struct npt_ring_layout layout = {
      .resource = &l->res,
      .head = { 0, 4 },
      .tail = { 64, 68 },
      .status = { 128, 132 },
      .buffer = { 4096, 4096 + LIVE_BUFFER },
   };
   l->ring = npt_ring_create(&layout, ctx, 1000 * 1000);
   list_inithead(&l->ring->head);
   npt_ring_start(l->ring);
   return l;
}

static void
live_submit(struct live_ring *l, const struct stream *s)
{
   memcpy(l->mem + 4096 + l->tail, s->bytes, s->size);
   l->tail += (uint32_t)s->size;
   atomic_store((atomic_uint *)(l->mem + 64), l->tail);
   npt_ring_notify(l->ring);
}

static bool
live_drained(const struct live_ring *l)
{
   return atomic_load((const atomic_uint *)l->mem) == l->tail;
}

static void
live_end(struct live_ring *l)
{
   npt_ring_stop(l->ring);
   npt_ring_destroy(l->ring);
   free(l);
}

static bool
comes_true(bool (*test)(const void *), const void *arg, int ms)
{
   for (int i = 0; i < ms; i++) {
      if (test(arg))
         return true;
      usleep(1000);
   }
   return test(arg);
}

static bool
is_drained(const void *l)
{
   return live_drained(l);
}

static void
retire_fence(uint32_t ctx_id, uint32_t ring_idx, uint64_t fence_id)
{
   (void)ctx_id;
   (void)ring_idx;
   (void)fence_id;
}

#define ID_LIST 0x100
#define ID_ALLOCATOR 0x200
#define ID_ALLOCATOR2 0x201
#define ID_QUEUE 0x300
#define ID_CTX11 0x400
#define ID_TEX11 0x500
#define ID_MT 0x600
#define ID_DEVICE 0x700
#define ID_FENCE 0x800
#define ID_PRIVATE 0x900
#define ID_MT2 0xa00

static void
wait_inside(struct fake *f)
{
   while (!atomic_load(&f->inside))
      usleep(100);
}

/* Registers a list recording into `allocator`, through a Reset and a
 * Close on `ring`. */
static void
add_list(struct npt_context *ctx, struct ring *ring, uint64_t id,
         struct fake *list, uint64_t allocator_id)
{
   npt_context_register_object(ctx, id, list,
                               NPT_OBJECT_TYPE_ID3D12GRAPHICSCOMMANDLIST);
   ring->stream.size = 0;
   call_list_reset(&ring->stream, id, allocator_id);
   call_list_close(&ring->stream, id);
   ring_submit(ring);
   ring->stream.size = 0;
}

static void
add_allocator(struct npt_context *ctx, uint64_t id, struct fake *allocator)
{
   npt_context_register_object(ctx, id, allocator,
                               NPT_OBJECT_TYPE_ID3D12COMMANDALLOCATOR);
}

static int
test_two_rings_close_one_list(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx);
   struct fake *list = fake_new(list_vtbl);
   npt_context_register_object(ctx, ID_LIST, list,
                               NPT_OBJECT_TYPE_ID3D12GRAPHICSCOMMANDLIST);

   struct ring a, b;
   ring_init(&a, ctx);
   ring_init(&b, ctx);
   call_list_close(&a.stream, ID_LIST);
   call_list_close(&b.stream, ID_LIST);
   ring_start(&a, ROUNDS);
   ring_start(&b, ROUNDS);
   EXPECT(ring_join(&a));
   EXPECT(ring_join(&b));

   EXPECT(atomic_load(&list->calls) == 2 * ROUNDS);
   EXPECT(atomic_load(&list->overlaps) == 0);

   ring_fini(&a);
   ring_fini(&b);
   npt_context_destroy(ctx);
   free(list);
   return 1;
}

/* Ring A executes a list while ring B resets the allocator the list
 * recorded into; the queue walks what the reset would free. */
static int
test_execute_against_allocator_reset(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx);
   struct fake *list = fake_new(list_vtbl);
   struct fake *allocator = fake_new(allocator_vtbl);
   struct fake *queue = fake_new(queue_vtbl);
   npt_context_register_object(ctx, ID_LIST, list,
                               NPT_OBJECT_TYPE_ID3D12GRAPHICSCOMMANDLIST);
   npt_context_register_object(ctx, ID_ALLOCATOR, allocator,
                               NPT_OBJECT_TYPE_ID3D12COMMANDALLOCATOR);
   npt_context_register_object(ctx, ID_QUEUE, queue,
                               NPT_OBJECT_TYPE_ID3D12COMMANDQUEUE);

   struct ring a, b;
   ring_init(&a, ctx);
   ring_init(&b, ctx);
   call_list_reset(&a.stream, ID_LIST, ID_ALLOCATOR);
   call_list_close(&a.stream, ID_LIST);
   EXPECT(ring_submit(&a));
   EXPECT(list->allocator == allocator);

   a.stream.size = 0;
   call_execute(&a.stream, ID_QUEUE, ID_LIST);
   call_allocator_reset(&b.stream, ID_ALLOCATOR);
   ring_start(&a, ROUNDS);
   ring_start(&b, ROUNDS);
   EXPECT(ring_join(&a));
   EXPECT(ring_join(&b));

   /* The setup's Reset and Close, then every walk and reset. */
   EXPECT(atomic_load(&allocator->calls) == 2 + 2 * ROUNDS);
   EXPECT(atomic_load(&allocator->overlaps) == 0);

   ring_fini(&a);
   ring_fini(&b);
   npt_context_destroy(ctx);
   free(list);
   free(allocator);
   free(queue);
   return 1;
}

/* A closed list takes no record call, also after a Reset that failed,
 * until one succeeds.  A Reset that fails on an open list leaves it open. */
static int
test_closed_list_refuses_record_calls(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx);
   struct fake *list = fake_new(list_vtbl);
   struct fake *bundle = fake_new(list_vtbl);
   struct fake *first = fake_new(allocator_vtbl);
   struct fake *second = fake_new(allocator_vtbl);
   struct ring r;
   ring_init(&r, ctx);
   add_allocator(ctx, ID_ALLOCATOR, first);
   add_allocator(ctx, ID_ALLOCATOR2, second);
   add_list(ctx, &r, ID_LIST, list, ID_ALLOCATOR);
   add_list(ctx, &r, ID_LIST + 1, bundle, ID_ALLOCATOR);

   list->fail_resets = 1;
   call_list_reset(&r.stream, ID_LIST, ID_ALLOCATOR2);
   call_execute_bundle(&r.stream, ID_LIST, ID_LIST + 1);
   int calls = atomic_load(&list->calls);
   EXPECT(ring_submit(&r));
   EXPECT(atomic_load(&list->calls) == calls + 1);
   EXPECT(list->allocator == first);

   /* Close is the host's to answer. */
   r.stream.size = 0;
   call_list_close(&r.stream, ID_LIST);
   call_list_reset(&r.stream, ID_LIST, ID_ALLOCATOR2);
   call_execute_bundle(&r.stream, ID_LIST, ID_LIST + 1);
   calls = atomic_load(&list->calls);
   EXPECT(ring_submit(&r));
   EXPECT(atomic_load(&list->calls) == calls + 3);
   EXPECT(list->allocator == second);

   r.stream.size = 0;
   list->fail_resets = 1;
   call_list_reset(&r.stream, ID_LIST, ID_ALLOCATOR);
   call_execute_bundle(&r.stream, ID_LIST, ID_LIST + 1);
   calls = atomic_load(&list->calls);
   EXPECT(ring_submit(&r));
   EXPECT(atomic_load(&list->calls) == calls + 2);
   EXPECT(list->allocator == second);

   r.stream.size = 0;
   call_list_close(&r.stream, ID_LIST);
   call_execute_bundle(&r.stream, ID_LIST, ID_LIST + 1);
   calls = atomic_load(&list->calls);
   EXPECT(ring_submit(&r));
   EXPECT(atomic_load(&list->calls) == calls + 1);

   ring_fini(&r);
   npt_context_destroy(ctx);
   free(list);
   free(bundle);
   free(first);
   free(second);
   return 1;
}

/* A list moved to another allocator by a Reset on one ring holds the new
 * one from then on, against a Reset of that allocator on another. */
static int
test_reset_moves_list_to_new_allocator(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx);
   struct fake *list = fake_new(list_vtbl);
   struct fake *first = fake_new(allocator_vtbl);
   struct fake *second = fake_new(allocator_vtbl);
   struct fake *queue = fake_new(queue_vtbl);
   npt_context_register_object(ctx, ID_LIST, list,
                               NPT_OBJECT_TYPE_ID3D12GRAPHICSCOMMANDLIST);
   npt_context_register_object(ctx, ID_ALLOCATOR, first,
                               NPT_OBJECT_TYPE_ID3D12COMMANDALLOCATOR);
   npt_context_register_object(ctx, ID_ALLOCATOR2, second,
                               NPT_OBJECT_TYPE_ID3D12COMMANDALLOCATOR);
   npt_context_register_object(ctx, ID_QUEUE, queue,
                               NPT_OBJECT_TYPE_ID3D12COMMANDQUEUE);

   struct ring a, b;
   ring_init(&a, ctx);
   ring_init(&b, ctx);
   call_list_reset(&a.stream, ID_LIST, ID_ALLOCATOR);
   call_list_close(&a.stream, ID_LIST);
   call_list_reset(&a.stream, ID_LIST, ID_ALLOCATOR2);
   call_list_close(&a.stream, ID_LIST);
   EXPECT(ring_submit(&a));
   EXPECT(list->allocator == second);

   a.stream.size = 0;
   call_execute(&a.stream, ID_QUEUE, ID_LIST);
   call_allocator_reset(&b.stream, ID_ALLOCATOR2);
   ring_start(&a, ROUNDS);
   ring_start(&b, ROUNDS);
   EXPECT(ring_join(&a));
   EXPECT(ring_join(&b));

   EXPECT(atomic_load(&second->overlaps) == 0);

   ring_fini(&a);
   ring_fini(&b);
   npt_context_destroy(ctx);
   free(list);
   free(first);
   free(second);
   free(queue);
   return 1;
}

struct release_job {
   struct npt_context *ctx;
   struct fake *obj;
   uint64_t id;
};

static void *
release_main(void *arg)
{
   struct release_job *job = arg;
   while (!atomic_load(&job->obj->inside))
      ;
   npt_context_release_object(job->ctx, job->id);
   return NULL;
}

/* The host's last Release waits for a call another ring looked the object
 * up for. */
static int
test_release_waits_for_call(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx);
   struct fake *list = fake_new(list_vtbl);
   npt_context_register_object(ctx, ID_LIST, list,
                               NPT_OBJECT_TYPE_ID3D12GRAPHICSCOMMANDLIST);

   struct ring a;
   ring_init(&a, ctx);
   for (int i = 0; i < 64; i++)
      call_list_close(&a.stream, ID_LIST);
   struct release_job job = { ctx, list, ID_LIST };
   pthread_t releaser;
   pthread_create(&releaser, NULL, release_main, &job);
   ring_start(&a, 1);
   pthread_join(releaser, NULL);
   EXPECT(ring_join(&a));

   EXPECT(atomic_load(&list->freed_inside) == 0);
   EXPECT(atomic_load(&list->refs) == 0);

   ring_fini(&a);
   npt_context_destroy(ctx);
   free(list);
   return 1;
}

/* A D3D11 context method on one ring against an UpdateSubresource the
 * transport makes on it from another. */
static int
test_ctx11_call_against_update(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx);
   struct fake *dc = fake_new(ctx11_vtbl);
   struct fake *tex = fake_new(tex11_vtbl);
   tex->dim11 = D3D11_RESOURCE_DIMENSION_TEXTURE2D;
   tex->tex11.Width = 4;
   tex->tex11.Height = 4;
   tex->tex11.MipLevels = 1;
   tex->tex11.ArraySize = 1;
   tex->tex11.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
   npt_context_register_object(ctx, ID_CTX11, dc,
                               NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
   npt_context_register_object(ctx, ID_TEX11, tex,
                               NPT_OBJECT_TYPE_ID3D11TEXTURE2D);

   struct ring a, b;
   ring_init(&a, ctx);
   ring_init(&b, ctx);
   call_ctx11_flush(&a.stream, ID_CTX11);
   call_resource_update(&b.stream, ID_CTX11, ID_TEX11);
   ring_start(&a, ROUNDS);
   ring_start(&b, ROUNDS);
   EXPECT(ring_join(&a));
   EXPECT(ring_join(&b));

   EXPECT(atomic_load(&dc->calls) == 2 * ROUNDS);
   EXPECT(atomic_load(&dc->overlaps) == 0);

   ring_fini(&a);
   ring_fini(&b);
   npt_context_destroy(ctx);
   free(dc);
   free(tex);
   return 1;
}

/* Ring A waits for a list's lock while ring B is in a long call on it; the
 * id is released and given to another list meanwhile.  A's call runs on
 * the list it locked, not on the id's new one, which ring C is inside. */
static int
test_self_id_reused_while_held(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx);
   struct fake *first = fake_new(list_vtbl), *second = fake_new(list_vtbl);
   first->hold_us = 200 * 1000;
   second->hold_us = 300 * 1000;
   npt_context_register_object(ctx, ID_LIST, first,
                               NPT_OBJECT_TYPE_ID3D12GRAPHICSCOMMANDLIST);
   npt_context_register_object(ctx, ID_LIST + 1, second,
                               NPT_OBJECT_TYPE_ID3D12GRAPHICSCOMMANDLIST);

   struct ring a, b, c;
   ring_init(&a, ctx);
   ring_init(&b, ctx);
   ring_init(&c, ctx);
   call_list_close(&b.stream, ID_LIST);
   ring_start(&b, 1);
   wait_inside(first);
   call_list_close(&a.stream, ID_LIST);
   ring_start(&a, 1);
   usleep(20 * 1000);
   call_list_close(&c.stream, ID_LIST + 1);
   ring_start(&c, 1);
   wait_inside(second);
   npt_context_release_object(ctx, ID_LIST);
   npt_context_register_object(ctx, ID_LIST, second,
                               NPT_OBJECT_TYPE_ID3D12GRAPHICSCOMMANDLIST);
   EXPECT(ring_join(&b));
   EXPECT(ring_join(&a));
   EXPECT(ring_join(&c));

   EXPECT(atomic_load(&first->calls) == 2);
   EXPECT(atomic_load(&second->calls) == 1);
   EXPECT(atomic_load(&second->overlaps) == 0);
   EXPECT(atomic_load(&first->freed_inside) == 0);

   ring_fini(&a);
   ring_fini(&b);
   ring_fini(&c);
   npt_context_destroy(ctx);
   free(first);
   free(second);
   return 1;
}

/* Ring A executes lists M and L and waits for M, which ring C is in; L's
 * id is released meanwhile.  The queue still walks L holding L and its
 * allocator, which ring B resets. */
static int
test_released_list_in_execute(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx);
   struct fake *busy = fake_new(list_vtbl), *list = fake_new(list_vtbl);
   struct fake *busy_allocator = fake_new(allocator_vtbl);
   struct fake *allocator = fake_new(allocator_vtbl);
   struct fake *queue = fake_new(queue_vtbl);
   npt_context_register_object(ctx, ID_QUEUE, queue,
                               NPT_OBJECT_TYPE_ID3D12COMMANDQUEUE);
   add_allocator(ctx, ID_ALLOCATOR, busy_allocator);
   add_allocator(ctx, ID_ALLOCATOR2, allocator);

   struct ring a, b, c;
   ring_init(&a, ctx);
   ring_init(&b, ctx);
   ring_init(&c, ctx);
   add_list(ctx, &a, ID_LIST, busy, ID_ALLOCATOR);
   add_list(ctx, &a, ID_LIST + 1, list, ID_ALLOCATOR2);
   busy->hold_us = 80 * 1000;
   list->hold_us = 40 * 1000;

   call_list_close(&c.stream, ID_LIST);
   ring_start(&c, 1);
   wait_inside(busy);
   call_execute_two(&a.stream, ID_QUEUE, ID_LIST, ID_LIST + 1);
   ring_start(&a, 1);
   usleep(20 * 1000);
   npt_context_release_object(ctx, ID_LIST + 1);
   atomic_bool done = false;
   call_allocator_reset(&b.stream, ID_ALLOCATOR2);
   ring_start_until(&b, &done);
   EXPECT(ring_join(&c));
   EXPECT(ring_join(&a));
   atomic_store(&done, true);
   EXPECT(ring_join(&b));

   EXPECT(atomic_load(&queue->calls) == 1);
   /* Its Reset and Close, then the walk. */
   EXPECT(atomic_load(&list->calls) == 3);
   EXPECT(atomic_load(&allocator->overlaps) == 0);
   EXPECT(atomic_load(&list->freed_inside) == 0);

   ring_fini(&a);
   ring_fini(&b);
   ring_fini(&c);
   npt_context_destroy(ctx);
   free(busy);
   free(list);
   free(busy_allocator);
   free(allocator);
   free(queue);
   return 1;
}

#define POOL 8

static struct npt_object_lock *
lock_of(struct npt_context *ctx, struct fake *f)
{
   return npt_context_object_lock(ctx, f, false);
}

/* Ring A executes lists M and B, finds B taken and drops M to wait for B
 * first, in lock order; ring R moves M to allocator Y meanwhile.  A walks
 * M in Y holding Y, which ring D resets. */
static int
test_list_moved_during_retake(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx);
   struct fake *queue = fake_new(queue_vtbl);
   npt_context_register_object(ctx, ID_QUEUE, queue,
                               NPT_OBJECT_TYPE_ID3D12COMMANDQUEUE);
   struct ring a, r, c, d;
   ring_init(&a, ctx);
   ring_init(&r, ctx);
   ring_init(&c, ctx);
   ring_init(&d, ctx);

   struct fake *lists[POOL], *allocators[POOL];
   for (int i = 0; i < POOL; i++) {
      allocators[i] = fake_new(allocator_vtbl);
      add_allocator(ctx, ID_ALLOCATOR + i, allocators[i]);
      lists[i] = fake_new(list_vtbl);
      add_list(ctx, &a, ID_LIST + i, lists[i], ID_ALLOCATOR + i);
   }
   /* A takes locks in address order when it retakes: B's must come before
    * M's and M's allocator's, so A waits for B holding neither. */
   int busy = 0;
   for (int i = 1; i < POOL; i++) {
      if (lock_of(ctx, lists[i]) < lock_of(ctx, lists[busy]))
         busy = i;
   }
   int moving = -1;
   for (int i = 0; i < POOL && moving < 0; i++) {
      if (i != busy && lock_of(ctx, allocators[i]) > lock_of(ctx, lists[busy]))
         moving = i;
   }
   EXPECT(moving >= 0);
   const int target = moving == 0 ? (busy == 1 ? 2 : 1)
                                  : (busy == 0 ? (moving == 1 ? 2 : 1) : 0);
   struct fake *moved_to = allocators[target];
   lists[busy]->hold_us = 100 * 1000;

   call_list_close(&c.stream, ID_LIST + busy);
   ring_start(&c, 1);
   wait_inside(lists[busy]);
   call_execute_two(&a.stream, ID_QUEUE, ID_LIST + moving, ID_LIST + busy);
   ring_start(&a, 1);
   usleep(20 * 1000);
   call_list_reset(&r.stream, ID_LIST + moving, ID_ALLOCATOR + target);
   EXPECT(ring_submit(&r));
   EXPECT(lists[moving]->allocator == moved_to);
   EXPECT(atomic_load(&queue->calls) == 0);
   lists[moving]->hold_us = 40 * 1000;
   atomic_bool done = false;
   call_allocator_reset(&d.stream, ID_ALLOCATOR + target);
   ring_start_until(&d, &done);
   EXPECT(ring_join(&c));
   EXPECT(ring_join(&a));
   atomic_store(&done, true);
   EXPECT(ring_join(&d));

   EXPECT(atomic_load(&queue->calls) == 1);
   /* Setup Reset and Close, R's Reset, A's walk. */
   EXPECT(atomic_load(&lists[moving]->calls) == 4);
   /* Setup Reset and Close, C's Close, A's walk. */
   EXPECT(atomic_load(&lists[busy]->calls) == 4);
   EXPECT(atomic_load(&moved_to->overlaps) == 0);

   ring_fini(&a);
   ring_fini(&r);
   ring_fini(&c);
   ring_fini(&d);
   npt_context_destroy(ctx);
   for (int i = 0; i < POOL; i++) {
      free(lists[i]);
      free(allocators[i]);
   }
   free(queue);
   return 1;
}

/* A bundle runs in the allocator it recorded into, which ring B resets. */
static int
test_execute_bundle_holds_bundle(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx);
   struct fake *list = fake_new(list_vtbl), *bundle = fake_new(list_vtbl);
   struct fake *allocator = fake_new(allocator_vtbl);
   struct fake *bundle_allocator = fake_new(allocator_vtbl);
   add_allocator(ctx, ID_ALLOCATOR, allocator);
   add_allocator(ctx, ID_ALLOCATOR2, bundle_allocator);

   struct ring a, b;
   ring_init(&a, ctx);
   ring_init(&b, ctx);
   add_list(ctx, &a, ID_LIST, list, ID_ALLOCATOR);
   add_list(ctx, &a, ID_LIST + 1, bundle, ID_ALLOCATOR2);
   call_list_reset(&a.stream, ID_LIST, ID_ALLOCATOR);
   EXPECT(ring_submit(&a));
   a.stream.size = 0;
   call_execute_bundle(&a.stream, ID_LIST, ID_LIST + 1);
   call_allocator_reset(&b.stream, ID_ALLOCATOR2);
   ring_start(&a, ROUNDS);
   ring_start(&b, ROUNDS);
   EXPECT(ring_join(&a));
   EXPECT(ring_join(&b));

   EXPECT(atomic_load(&bundle->calls) == 2 + ROUNDS);
   EXPECT(atomic_load(&bundle_allocator->overlaps) == 0);

   ring_fini(&a);
   ring_fini(&b);
   npt_context_destroy(ctx);
   free(list);
   free(bundle);
   free(allocator);
   free(bundle_allocator);
   return 1;
}

/* A list CreateCommandList makes records into its allocator from its first
 * call, against a Reset of that allocator on another ring. */
static int
test_created_list_holds_allocator(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx);
   struct fake *device = fake_new(device_vtbl);
   struct fake *allocator = fake_new(allocator_vtbl);
   allocator->device = device;
   npt_context_register_object(ctx, ID_DEVICE, device,
                               NPT_OBJECT_TYPE_ID3D12DEVICE);
   add_allocator(ctx, ID_ALLOCATOR, allocator);

   struct ring a, b;
   ring_init(&a, ctx);
   ring_init(&b, ctx);
   call_create_list(&a.stream, ID_DEVICE, ID_ALLOCATOR, ID_LIST);
   EXPECT(ring_submit(&a));
   EXPECT(device->created && device->created->allocator == allocator);

   a.stream.size = 0;
   call_list_close(&a.stream, ID_LIST);
   call_allocator_reset(&b.stream, ID_ALLOCATOR);
   ring_start(&a, ROUNDS);
   ring_start(&b, ROUNDS);
   EXPECT(ring_join(&a));
   EXPECT(ring_join(&b));

   EXPECT(atomic_load(&device->created->calls) == ROUNDS);
   EXPECT(atomic_load(&allocator->overlaps) == 0);

   ring_fini(&a);
   ring_fini(&b);
   npt_context_destroy(ctx);
   free(device->created);
   free(device);
   free(allocator);
   return 1;
}

/* A D3D11 device with its immediate context, which no id names. */
static struct fake *
add_device11(struct npt_context *ctx, uint64_t multithread_id)
{
   struct fake *device = fake_new(device11_vtbl);
   device->immediate = fake_new(ctx11_vtbl);
   device->immediate->device = device;
   npt_context_register_object(ctx, multithread_id, &device->mt,
                               NPT_OBJECT_TYPE_ID3D11MULTITHREAD);
   return device;
}

static void
free_device11(struct fake *device)
{
   free(device->immediate);
   free(device);
}

/* Ring A enters a device's ID3D11Multithread; the ids of the context and
 * of the Multithread are released and others given meanwhile.  Ring B's
 * call on the context's new id still waits for A's Leave. */
static int
test_enter_outlives_ids(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx);
   struct fake *device = add_device11(ctx, ID_MT);
   struct fake *dc = device->immediate;
   atomic_fetch_add(&dc->refs, 1);
   npt_context_register_object(ctx, ID_CTX11, dc,
                               NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);

   struct ring a, b;
   ring_init(&a, ctx);
   ring_init(&b, ctx);
   call_mt(&a.stream, ID_MT, METHOD_MT_ENTER);
   EXPECT(ring_submit(&a));

   npt_context_release_object(ctx, ID_CTX11);
   /* The device's ref, and the Enter's. */
   EXPECT(atomic_load(&dc->refs) == 2);
   atomic_fetch_add(&device->refs, 1);
   npt_context_release_object(ctx, ID_MT);
   atomic_fetch_add(&dc->refs, 1);
   npt_context_register_object(ctx, ID_CTX11 + 1, dc,
                               NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
   npt_context_register_object(ctx, ID_MT + 1, &device->mt,
                               NPT_OBJECT_TYPE_ID3D11MULTITHREAD);

   call_ctx11_flush(&b.stream, ID_CTX11 + 1);
   ring_start(&b, 1);
   usleep(100 * 1000);
   EXPECT(atomic_load(&dc->calls) == 0);
   a.stream.size = 0;
   call_ctx11_flush(&a.stream, ID_CTX11 + 1);
   call_mt(&a.stream, ID_MT + 1, METHOD_MT_LEAVE);
   EXPECT(ring_submit(&a));
   EXPECT(ring_join(&b));
   EXPECT(atomic_load(&dc->calls) == 2);
   EXPECT(dc->callers[0] == (uintptr_t)pthread_self());
   EXPECT(atomic_load(&dc->refs) == 2);
   EXPECT(atomic_load(&device->host_enters) == 0);

   ring_fini(&a);
   ring_fini(&b);
   npt_context_destroy(ctx);
   free_device11(device);
   return 1;
}

/* Enter on a device that is not multithread protected keeps nothing. */
static int
test_enter_unprotected(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx);
   struct fake *device = add_device11(ctx, ID_MT);
   struct fake *dc = device->immediate;
   device->unprotected = true;
   atomic_fetch_add(&dc->refs, 1);
   npt_context_register_object(ctx, ID_CTX11, dc,
                               NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
   struct ring a, b;
   ring_init(&a, ctx);
   ring_init(&b, ctx);
   call_mt(&a.stream, ID_MT, METHOD_MT_ENTER);
   EXPECT(ring_submit(&a));
   call_ctx11_flush(&b.stream, ID_CTX11);
   EXPECT(ring_submit(&b));
   EXPECT(atomic_load(&dc->calls) == 1);
   ring_fini(&a);
   ring_fini(&b);
   npt_context_destroy(ctx);
   free_device11(device);
   return 1;
}

/* A ring that ends inside Enter lets the context go: a call waiting for it
 * on another ring runs. */
static int
test_ring_ends_inside_enter(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx);
   struct fake *device = add_device11(ctx, ID_MT);
   struct fake *dc = device->immediate;
   atomic_fetch_add(&dc->refs, 1);
   npt_context_register_object(ctx, ID_CTX11, dc,
                               NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);

   struct live_ring *a = live_new(ctx), *b = live_new(ctx);
   static struct stream s;
   s.size = 0;
   call_mt(&s, ID_MT, METHOD_MT_ENTER);
   call_mt(&s, ID_MT, METHOD_MT_ENTER);
   live_submit(a, &s);
   EXPECT(comes_true(is_drained, a, 1000));
   s.size = 0;
   call_ctx11_flush(&s, ID_CTX11);
   live_submit(b, &s);
   usleep(100 * 1000);
   EXPECT(atomic_load(&dc->calls) == 0);
   live_end(a);
   EXPECT(comes_true(is_drained, b, 1000));
   EXPECT(atomic_load(&dc->calls) == 1);
   /* The device's ref and the id's. */
   EXPECT(atomic_load(&dc->refs) == 2);
   /* The host library's lock, which only A's thread could have left. */
   EXPECT(atomic_load(&device->host_enters) == 0);

   live_end(b);
   npt_context_destroy(ctx);
   free_device11(device);
   return 1;
}

/* Two rings inside two devices' Enters, each entering the other's, wait
 * for each other, and either can still be stopped. */
static int
test_rings_enter_crosswise(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx);
   struct fake *first = add_device11(ctx, ID_MT);
   struct fake *second = add_device11(ctx, ID_MT2);
   struct live_ring *a = live_new(ctx), *b = live_new(ctx);
   static struct stream s;
   s.size = 0;
   call_mt(&s, ID_MT, METHOD_MT_ENTER);
   live_submit(a, &s);
   s.size = 0;
   call_mt(&s, ID_MT2, METHOD_MT_ENTER);
   live_submit(b, &s);
   EXPECT(comes_true(is_drained, a, 1000));
   EXPECT(comes_true(is_drained, b, 1000));
   s.size = 0;
   call_mt(&s, ID_MT2, METHOD_MT_ENTER);
   live_submit(a, &s);
   s.size = 0;
   call_mt(&s, ID_MT, METHOD_MT_ENTER);
   live_submit(b, &s);
   usleep(100 * 1000);
   EXPECT(!live_drained(a));
   EXPECT(!live_drained(b));
   live_end(a);
   EXPECT(comes_true(is_drained, b, 1000));
   live_end(b);
   EXPECT(atomic_load(&first->immediate->refs) == 1);
   EXPECT(atomic_load(&second->immediate->refs) == 1);

   npt_context_destroy(ctx);
   free_device11(first);
   free_device11(second);
   return 1;
}

/* Ring A enters the context's ID3D11Multithread, makes context calls and
 * leaves; ring B's context calls wait outside, and its Leave without an
 * Enter is refused. */
static int
test_multithread_enter_holds_context(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx);
   struct fake *dc = fake_new(ctx11_vtbl);
   npt_context_register_object(ctx, ID_CTX11, dc,
                               NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
   npt_context_register_object(ctx, ID_MT, &dc->mt,
                               NPT_OBJECT_TYPE_ID3D11MULTITHREAD);

   struct ring a, b;
   ring_init(&a, ctx);
   ring_init(&b, ctx);
   call_mt(&a.stream, ID_MT, METHOD_MT_ENTER);
   call_ctx11_flush(&a.stream, ID_CTX11);
   call_mt(&a.stream, ID_MT, METHOD_MT_ENTER);
   call_ctx11_flush(&a.stream, ID_CTX11);
   call_mt(&a.stream, ID_MT, METHOD_MT_LEAVE);
   call_mt(&a.stream, ID_MT, METHOD_MT_LEAVE);
   call_ctx11_flush(&b.stream, ID_CTX11);
   call_mt(&b.stream, ID_MT, METHOD_MT_LEAVE);
   ring_start(&a, ROUNDS);
   ring_start(&b, ROUNDS);
   EXPECT(ring_join(&a));
   EXPECT(ring_join(&b));

   EXPECT(atomic_load(&dc->calls) == 3 * ROUNDS);
   EXPECT(atomic_load(&dc->overlaps) == 0);
   EXPECT(atomic_load(&dc->host_enters) == 0);
   /* Nothing came between the two calls of an Enter. */
   const uintptr_t entering = (uintptr_t)a.thread;
   for (int i = 0; i < 3 * ROUNDS; i++) {
      if (dc->callers[i] != entering)
         continue;
      EXPECT(dc->callers[i + 1] == entering);
      i++;
   }

   ring_fini(&a);
   ring_fini(&b);
   npt_context_destroy(ctx);
   free(dc);
   return 1;
}

/* An event token with no event behind it is not the NULL event, which
 * would wait in the ring. */
static int
test_unknown_event_refused(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx);
   struct fake *fence = fake_new(fence_vtbl);
   npt_context_register_object(ctx, ID_FENCE, fence,
                               NPT_OBJECT_TYPE_ID3D12FENCE);
   struct ring a;
   ring_init(&a, ctx);
   call_fence_set_event(&a.stream, ID_FENCE, 0x1234);
   EXPECT(ring_submit(&a));
   EXPECT(atomic_load(&fence->calls) == 0);

   ring_fini(&a);
   npt_context_destroy(ctx);
   free(fence);
   return 1;
}


static double
now_s(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* SetEventOnCompletion without an event returns once the fence is there,
 * and a ring waiting in it for a value that never comes still stops. */
static int
test_fence_wait_without_event(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx);
   struct fake *fence = fake_new(fence_vtbl);
   npt_context_register_object(ctx, ID_FENCE, fence,
                               NPT_OBJECT_TYPE_ID3D12FENCE);
   struct live_ring *a = live_new(ctx);
   static struct stream s;
   s.size = 0;
   call_fence_set_event(&s, ID_FENCE, 0);
   live_submit(a, &s);
   usleep(50 * 1000);
   EXPECT(!live_drained(a));
   atomic_store(&fence->value, 1);
   EXPECT(comes_true(is_drained, a, 1000));
   atomic_store(&fence->value, 0);
   live_submit(a, &s);
   usleep(50 * 1000);
   EXPECT(!live_drained(a));
   const double t0 = now_s();
   live_end(a);
   EXPECT(now_s() - t0 < 1);
   /* The host library's own wait was never used. */
   EXPECT(atomic_load(&fence->calls) == 0);
   EXPECT(atomic_load(&fence->refs) == 1);

   npt_context_destroy(ctx);
   free(fence);
   return 1;
}

/* A use waits for its object's Create by the clock: other registrations,
 * each of which wakes it, do not use the wait up. */
static int
test_await_through_registrations(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx);
   struct fake *list = fake_new(list_vtbl), *other = fake_new(list_vtbl);
   struct live_ring *a = live_new(ctx);
   static struct stream s;
   s.size = 0;
   call_list_close(&s, ID_LIST);
   live_submit(a, &s);
   for (uint64_t i = 0; i < 1000; i++) {
      npt_context_register_object(ctx, 0x10000 + i, other,
                                  NPT_OBJECT_TYPE_ID3D12GRAPHICSCOMMANDLIST);
      usleep(100);
   }
   EXPECT(!live_drained(a));
   npt_context_register_object(ctx, ID_LIST, list,
                               NPT_OBJECT_TYPE_ID3D12GRAPHICSCOMMANDLIST);
   EXPECT(comes_true(is_drained, a, 1000));
   EXPECT(atomic_load(&list->calls) == 1);

   live_end(a);
   npt_context_destroy(ctx);
   free(list);
   free(other);
   return 1;
}

/* An interface kept as private data would come back from GetPrivateData as
 * a host address, so none is kept. */
static int
test_private_interface_refused(void)
{
   static const struct {
      npt_object_type type;
      uint16_t iface;
      uint8_t method;
   } cases[] = {
      { NPT_OBJECT_TYPE_IDXGIOBJECT, NPT_IFACE_ID_IDXGIObject,
        NPT_METHOD_IDXGIObject_SetPrivateDataInterface },
      { NPT_OBJECT_TYPE_ID3D11DEVICECHILD, NPT_IFACE_ID_ID3D11DeviceChild,
        NPT_METHOD_ID3D11DeviceChild_SetPrivateDataInterface },
      { NPT_OBJECT_TYPE_ID3D11VIDEODEVICE, NPT_IFACE_ID_ID3D11VideoDevice,
        NPT_METHOD_ID3D11VideoDevice_SetPrivateDataInterface },
      { NPT_OBJECT_TYPE_ID3D11DEVICE, NPT_IFACE_ID_ID3D11Device,
        NPT_METHOD_ID3D11Device_SetPrivateDataInterface },
      { NPT_OBJECT_TYPE_ID3D12OBJECT, NPT_IFACE_ID_ID3D12Object,
        NPT_METHOD_ID3D12Object_SetPrivateDataInterface },
   };
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx);
   struct ring a;
   ring_init(&a, ctx);
   struct fake *objects[sizeof(cases) / sizeof(cases[0])];
   for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
      objects[i] = fake_new(private_vtbl);
      npt_context_register_object(ctx, ID_PRIVATE + i, objects[i],
                                  cases[i].type);
      call_set_private_interface(&a.stream, cases[i].iface, cases[i].method,
                                 ID_PRIVATE + i, ID_PRIVATE);
   }
   EXPECT(ring_submit(&a));
   for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
      EXPECT(atomic_load(&objects[i]->private_interfaces) == 0);

   ring_fini(&a);
   npt_context_destroy(ctx);
   for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
      free(objects[i]);
   return 1;
}

#define BENCH_CALLS 64
#define BENCH_ROUNDS 4000

/* Calls a second across two rings, each ring on its own list and allocator
 * or both on one, closing it or executing it. */
static void
bench(void)
{
   call_us = 0;
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "bench");
   struct fake *lists[2], *allocators[2];
   struct fake *queue = fake_new(queue_vtbl);
   npt_context_register_object(ctx, ID_QUEUE, queue,
                               NPT_OBJECT_TYPE_ID3D12COMMANDQUEUE);
   struct ring setup;
   ring_init(&setup, ctx);
   for (int i = 0; i < 2; i++) {
      lists[i] = fake_new(list_vtbl);
      allocators[i] = fake_new(allocator_vtbl);
      npt_context_register_object(ctx, ID_LIST + i, lists[i],
                                  NPT_OBJECT_TYPE_ID3D12GRAPHICSCOMMANDLIST);
      npt_context_register_object(ctx, ID_ALLOCATOR + i, allocators[i],
                                  NPT_OBJECT_TYPE_ID3D12COMMANDALLOCATOR);
      call_list_reset(&setup.stream, ID_LIST + i, ID_ALLOCATOR + i);
      call_list_close(&setup.stream, ID_LIST + i);
   }
   ring_submit(&setup);
   ring_fini(&setup);

   static const struct {
      const char *name;
      bool shared;
      bool execute;
   } cases[] = {
      { "close, a list each", false, false },
      { "close, one list", true, false },
      { "execute, a list each", false, true },
   };
   /* The best of several runs, the rings on lines of their own. */
   for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
      double best = 0;
      for (int run = 0; run < 7; run++) {
         struct ring *r[2];
         for (int i = 0; i < 2; i++) {
            r[i] = aligned_alloc(128, (sizeof(struct ring) + 127) / 128 * 128);
            ring_init(r[i], ctx);
            const uint64_t list = ID_LIST + (cases[c].shared ? 0 : i);
            for (int k = 0; k < BENCH_CALLS; k++) {
               if (cases[c].execute)
                  call_execute(&r[i]->stream, ID_QUEUE, list);
               else
                  call_list_close(&r[i]->stream, list);
            }
         }
         const double t0 = now_s();
         ring_start(r[0], BENCH_ROUNDS);
         ring_start(r[1], BENCH_ROUNDS);
         ring_join(r[0]);
         ring_join(r[1]);
         const double t = now_s() - t0;
         if (!run || t < best)
            best = t;
         for (int i = 0; i < 2; i++) {
            ring_fini(r[i]);
            free(r[i]);
         }
      }
      const double calls = 2.0 * BENCH_CALLS * BENCH_ROUNDS;
      printf("  %-24s %8.0f k calls/s, %6.1f ns a call a ring\n",
             cases[c].name, calls / best / 1000, best / calls * 1e9 * 2);
   }
   npt_context_destroy(ctx);
}

int
main(int argc, char **argv)
{
   if (argc > 1 && !strcmp(argv[1], "--bench")) {
      printf("neptune serialised dispatch bench:\n");
      bench();
      return 0;
   }
   printf("neptune serialised dispatch tests:\n");
   npt_profile_init();

   RUN_TEST(test_two_rings_close_one_list);
   RUN_TEST(test_execute_against_allocator_reset);
   RUN_TEST(test_reset_moves_list_to_new_allocator);
   RUN_TEST(test_closed_list_refuses_record_calls);
   RUN_TEST(test_release_waits_for_call);
   RUN_TEST(test_ctx11_call_against_update);
   RUN_TEST(test_self_id_reused_while_held);
   RUN_TEST(test_released_list_in_execute);
   RUN_TEST(test_list_moved_during_retake);
   RUN_TEST(test_execute_bundle_holds_bundle);
   RUN_TEST(test_created_list_holds_allocator);
   RUN_TEST(test_multithread_enter_holds_context);
   RUN_TEST(test_enter_outlives_ids);
   RUN_TEST(test_enter_unprotected);
   RUN_TEST(test_ring_ends_inside_enter);
   RUN_TEST(test_rings_enter_crosswise);
   RUN_TEST(test_unknown_event_refused);
   RUN_TEST(test_fence_wait_without_event);
   RUN_TEST(test_await_through_registrations);
   RUN_TEST(test_private_interface_refused);

   printf("\n%d/%d tests passed\n", tests_run - tests_failed, tests_run);
   return tests_failed ? 1 : 0;
}
