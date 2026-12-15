/*
 * Copyright 2026 Ngo Quoc Dat
 * SPDX-License-Identifier: MIT
 *
 * Two rings on one object: a command list, the allocator a list records
 * into, or a D3D11 context runs one method at a time, and a release on
 * one ring waits for a call on another.  Each thread stands in for a ring
 * with its own decoder; the objects are fakes that count overlapping
 * calls.
 */

#include "config.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "neptune/npt_context.h"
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
   D3D11_RESOURCE_DIMENSION dim11;
   D3D11_TEXTURE2D_DESC tex11;
};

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
   if (!left && atomic_load(&f->inside))
      atomic_fetch_add(&f->freed_inside, 1);
   return left;
}

static HRESULT NPT_STDMETHODCALLTYPE
list_close(void *self)
{
   struct fake *list = self;
   enter(list);
   usleep(CALL_US);
   leave(list);
   return 0;
}

static HRESULT NPT_STDMETHODCALLTYPE
list_reset(void *self, void *allocator, void *pso)
{
   (void)pso;
   struct fake *list = self;
   enter(list);
   enter(allocator);
   list->allocator = allocator;
   usleep(CALL_US);
   leave(allocator);
   leave(list);
   return 0;
}

static HRESULT NPT_STDMETHODCALLTYPE
allocator_reset(void *self)
{
   enter(self);
   usleep(CALL_US);
   leave(self);
   return 0;
}

/* Walks each list in the allocator it recorded into. */
static void NPT_STDMETHODCALLTYPE
queue_execute(void *self, UINT count, void *const *lists)
{
   (void)self;
   for (UINT i = 0; i < count; i++) {
      struct fake *list = lists[i];
      enter(list);
      enter(list->allocator);
      usleep(CALL_US);
      leave(list->allocator);
      leave(list);
   }
}

static void NPT_STDMETHODCALLTYPE
ctx11_flush(void *self)
{
   enter(self);
   usleep(CALL_US);
   leave(self);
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
   usleep(CALL_US);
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
   [NPT_VTBL_ID3D12GraphicsCommandList_Close] = (void *)list_close,
   [NPT_VTBL_ID3D12GraphicsCommandList_Reset] = (void *)list_reset,
};

static void *const allocator_vtbl[] = {
   [0] = (void *)fake_qi, [1] = (void *)fake_add_ref,
   [2] = (void *)fake_release,
   [NPT_VTBL_ID3D12CommandAllocator_Reset] = (void *)allocator_reset,
};

static void *const queue_vtbl[] = {
   [0] = (void *)fake_qi, [1] = (void *)fake_add_ref,
   [2] = (void *)fake_release,
   [NPT_VTBL_ID3D12CommandQueue_ExecuteCommandLists] = (void *)queue_execute,
};

static void *const ctx11_vtbl[] = {
   [0] = (void *)fake_qi, [1] = (void *)fake_add_ref,
   [2] = (void *)fake_release,
   [NPT_VTBL_ID3D11DeviceContext_UpdateSubresource] = (void *)ctx11_update,
   [NPT_VTBL_ID3D11DeviceContext_Flush] = (void *)ctx11_flush,
};

static void *const tex11_vtbl[] = {
   [0] = (void *)fake_qi, [1] = (void *)fake_add_ref,
   [2] = (void *)fake_release,
   [NPT_VTBL_ID3D11Resource_GetType] = (void *)res11_get_type,
   [NPT_VTBL_ID3D11Texture2D_GetDesc] = (void *)tex11_get_desc,
};

/* Owned by the object table, as a Create leaves it. */
static struct fake *
fake_new(void *const *vtbl)
{
   struct fake *f = calloc(1, sizeof(*f));
   f->vtbl = vtbl;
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
#define METHOD_ALLOCATOR_RESET 0
#define METHOD_QUEUE_EXECUTE 2
#define METHOD_CTX11_FLUSH 104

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
call_ctx11_flush(struct stream *s, uint64_t context)
{
   end_call(s, begin_call(s, NPT_IFACE_ID_ID3D11DeviceContext,
                          METHOD_CTX11_FLUSH, context));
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
   bool fatal;
   struct npt_cs_decoder dec;
   struct npt_cs_encoder enc;
   struct npt_dispatch_context dispatch;
   struct stream stream;
   int rounds;
   bool ok;
   pthread_t thread;
};

static void
ring_init(struct ring *r, struct npt_context *ctx)
{
   memset(r, 0, sizeof(*r));
   r->ctx = ctx;
   npt_cs_decoder_init(&r->dec, &r->fatal);
   npt_cs_encoder_init(&r->enc, &r->fatal);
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
   for (int i = 0; i < r->rounds && r->ok; i++)
      r->ok = ring_submit(r);
   return NULL;
}

static void
ring_start(struct ring *r, int rounds)
{
   r->rounds = rounds;
   pthread_create(&r->thread, NULL, ring_main, r);
}

static bool
ring_join(struct ring *r)
{
   pthread_join(r->thread, NULL);
   return r->ok;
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

   EXPECT(atomic_load(&allocator->calls) == 1 + 2 * ROUNDS);
   EXPECT(atomic_load(&allocator->overlaps) == 0);

   ring_fini(&a);
   ring_fini(&b);
   npt_context_destroy(ctx);
   free(list);
   free(allocator);
   free(queue);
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

int
main(void)
{
   printf("neptune serialised dispatch tests:\n");

   RUN_TEST(test_two_rings_close_one_list);
   RUN_TEST(test_execute_against_allocator_reset);
   RUN_TEST(test_reset_moves_list_to_new_allocator);
   RUN_TEST(test_release_waits_for_call);
   RUN_TEST(test_ctx11_call_against_update);

   printf("\n%d/%d tests passed\n", tests_run - tests_failed, tests_run);
   return tests_failed ? 1 : 0;
}
