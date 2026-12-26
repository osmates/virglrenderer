/*
 * Copyright 2026 Ngo Quoc Dat
 * SPDX-License-Identifier: MIT
 *
 * Events, rings and shared memory the guest gives up on one thread while
 * another thread of the host still uses them.  A mistake is a use of freed
 * memory, so run this with AddressSanitizer.
 */

#include "config.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <directx-native/dxn_shared.h>

#include "virgl_context.h"

#include "neptune/npt_context.h"
#include "neptune/npt_event.h"
#include "neptune/npt_feedback.h"
#include "neptune/npt_library.h"
#include "neptune/npt_renderer.h"
#include "neptune/npt_resource.h"
#include "neptune/npt_ring.h"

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

#define TRANSPORT(subgroup, method)                      \
   NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_##subgroup, \
                          NPT_TRANSPORT_##subgroup##_##method)
#define FLUSH                                            \
   NPT_CMD_TYPE(255, NPT_IFACE_ID_ID3D11DeviceContext,   \
                NPT_METHOD_ID3D11DeviceContext_Flush)

#define RING_BUFFER 4096
#define RING_SHM 65536
#define DATA_SHM_ID 1000
#define FAR 0x1000u

/* Rings here are named by the resource they live in. */
#define TARGET 1
#define WAITERS 8
#define ROUNDS 20

static void
retire_fence(uint32_t ctx_id, uint32_t ring_idx, uint64_t fence_id)
{
   (void)ctx_id;
   (void)ring_idx;
   (void)fence_id;
}

static bool
make_shm(struct npt_context *ctx, uint32_t res_id)
{
   struct virgl_context_blob blob;
   if (!npt_context_create_resource(ctx, res_id, 0, RING_SHM, 0, &blob))
      return false;
   close(blob.u.fd);
   return true;
}

static uint8_t *
shm(struct npt_context *ctx, uint32_t res_id)
{
   return npt_context_get_resource(ctx, res_id)->u.data;
}

static bool
make_ring(struct npt_context *ctx, uint32_t id)
{
   const struct npt_cmd_create_ring cmd = {
      .ring_id = id,
      .res_id = id,
      .head_offset = 0,
      .tail_offset = 64,
      .status_offset = 128,
      .extra_offset = 192,
      .extra_size = 64,
      .buffer_offset = RING_BUFFER,
      .buffer_size = RING_BUFFER,
   };
   return make_shm(ctx, id) && npt_ring_create_from_cmd(ctx, &cmd);
}

static void
send(struct npt_context *ctx, uint32_t ring_id, const void *cmd, size_t size)
{
   struct npt_ring *ring = npt_ring_find_by_id(ctx, ring_id);
   const uint32_t tail = npt_ring_load_tail(ring);
   memcpy(shm(ctx, ring_id) + RING_BUFFER + tail, cmd, size);
   atomic_store_explicit((_Atomic uint32_t *)(shm(ctx, ring_id) + 64),
                         tail + (uint32_t)size, memory_order_release);
   npt_ring_notify(ring);
}

#define SEND(ctx, ring_id, type, obj, ...)               \
   do {                                                  \
      type cmd_ = { __VA_ARGS__ };                       \
      cmd_.header.object_id = (obj);                     \
      cmd_.header.cmd_size = sizeof(cmd_);               \
      send(ctx, ring_id, &cmd_, sizeof(cmd_));           \
   } while (0)

/* An ID3D11DeviceContext and ID3D11Fence whose call the test holds open.
 * The last release frees it. */
struct fake {
   void *const *vtbl;
   atomic_int refs;
   atomic_int calls;
   atomic_int *entered;
   atomic_int *open;
   atomic_int *left;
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

static atomic_int entered, open_gate, left, freed;

static uint32_t NPT_STDMETHODCALLTYPE
fake_release(void *self)
{
   const int refs = atomic_fetch_sub(&((struct fake *)self)->refs, 1) - 1;
   if (!refs) {
      free(self);
      atomic_store(&freed, 1);
   }
   return refs;
}

static void
fake_hold(struct fake *f)
{
   atomic_int *left = f->left;
   if (f->entered) {
      atomic_store(f->entered, 1);
      while (!atomic_load(f->open))
         usleep(100);
   }
   atomic_fetch_add(&f->calls, 1);
   if (left)
      atomic_store(left, 1);
}

static void NPT_STDMETHODCALLTYPE
fake_flush(void *self)
{
   fake_hold(self);
}

static UINT64 NPT_STDMETHODCALLTYPE
fake_get_completed_value(void *self)
{
   fake_hold(self);
   return 7;
}

static D3D11_DEVICE_CONTEXT_TYPE NPT_STDMETHODCALLTYPE
fake_get_type(void *self)
{
   (void)self;
   return D3D11_DEVICE_CONTEXT_IMMEDIATE;
}

static HRESULT NPT_STDMETHODCALLTYPE
fake_get_data(void *self, void *query, void *data, UINT size, UINT flags)
{
   (void)query;
   (void)flags;
   fake_hold(self);
   memset(data, 1, size);
   return 0;
}

static void NPT_STDMETHODCALLTYPE
fake_get_device(void *self, void **out)
{
   (void)self;
   *out = NULL;
}

static void *const context_vtbl[] = {
   [0] = (void *)fake_qi, [1] = (void *)fake_add_ref,
   [2] = (void *)fake_release,
   [NPT_VTBL_ID3D11DeviceChild_GetDevice] = (void *)fake_get_device,
   [NPT_VTBL_ID3D11DeviceContext_GetType] = (void *)fake_get_type,
   [NPT_VTBL_ID3D11DeviceContext_GetData] = (void *)fake_get_data,
   [NPT_VTBL_ID3D11DeviceContext_Flush] = (void *)fake_flush,
};

static void *const fence_vtbl[] = {
   [0] = (void *)fake_qi, [1] = (void *)fake_add_ref,
   [2] = (void *)fake_release,
   [NPT_VTBL_ID3D11DeviceChild_GetDevice] = (void *)fake_get_device,
   [NPT_VTBL_ID3D11Fence_GetCompletedValue] =
      (void *)fake_get_completed_value,
};

static struct fake *
new_fake(void *const *vtbl, bool held)
{
   struct fake *f = calloc(1, sizeof(*f));
   f->vtbl = vtbl;
   atomic_init(&f->refs, 1);
   if (held) {
      atomic_store(&entered, 0);
      atomic_store(&open_gate, 0);
      f->entered = &entered;
      f->open = &open_gate;
   }
   atomic_store(&left, 0);
   f->left = &left;
   return f;
}

static bool
wait_for(atomic_int *flag)
{
   for (int i = 0; i < 50000 && !atomic_load(flag); i++)
      usleep(100);
   return atomic_load(flag);
}

struct fake_event {
   int fds[2];
};

static void *
event_create(int manual_reset, int initial_state)
{
   (void)manual_reset;
   (void)initial_state;
   struct fake_event *e = malloc(sizeof(*e));
   return pipe(e->fds) ? NULL : e;
}

static void
event_close(void *handle)
{
   struct fake_event *e = handle;
   close(e->fds[0]);
   close(e->fds[1]);
   free(e);
}

static int
event_dup_fd(void *handle)
{
   return dup(((struct fake_event *)handle)->fds[0]);
}

static int
test_event_released_more_than_registered(void)
{
   const uint64_t token = 0x44;
   const uint32_t timeline = NPT_EVENT_RING_BASE;
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx);

   npt_event_register(ctx, token);
   EXPECT(npt_event_arm(ctx, token, timeline));
   npt_event_release(ctx, token);
   npt_event_release(ctx, token);
   npt_event_release(ctx, token);

   struct npt_event_paired paired;
   const int fd = npt_event_pop_arm_or_park_fence(ctx, timeline, 1, &paired);
   EXPECT(fd >= 0);
   close(fd);
   EXPECT(paired.release_proxy && paired.release_proxy->token == token);
   npt_event_release_proxy(ctx, paired.release_proxy);

   /* As many releases as registrations still free it. */
   npt_event_register(ctx, token);
   npt_event_register(ctx, token);
   npt_event_release(ctx, token);
   EXPECT(_mesa_hash_table_num_entries(ctx->event_proxies) == 1);
   npt_event_release(ctx, token);
   EXPECT(_mesa_hash_table_num_entries(ctx->event_proxies) == 0);

   npt_context_destroy(ctx);
   return 1;
}

static struct npt_context *
make_waiters(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   for (uint32_t id = TARGET; ctx && id <= TARGET + WAITERS; id++)
      if (!make_ring(ctx, id))
         return NULL;
   return ctx;
}

static void
wait_for_peers(struct npt_context *ctx)
{
   for (uint32_t id = TARGET + 1; id <= TARGET + WAITERS; id++)
      SEND(ctx, id, struct npt_cmd_wait_peer_ring, 0,
           .header.cmd_type = TRANSPORT(RING, WAIT_PEER),
           .ring_id = TARGET, .seqno = FAR);
   usleep(3000);
}

static int
test_ring_destroyed_under_a_seqno_wait(void)
{
   for (int round = 0; round < ROUNDS; round++) {
      struct npt_context *ctx = make_waiters();
      EXPECT(ctx);
      for (uint32_t id = TARGET + 1; id <= TARGET + WAITERS; id++)
         SEND(ctx, id, struct npt_cmd_wait_virtqueue_seqno, 0,
              .header.cmd_type = TRANSPORT(RING, WAIT_VQ_SEQNO),
              .ring_id = TARGET, .seqno = FAR);
      usleep(3000);
      EXPECT(npt_ring_destroy_by_id(ctx, TARGET));
      usleep(1000);
      npt_context_destroy(ctx);
   }
   return 1;
}

static atomic_int ring_gone;

static int
destroy_waiter(void *arg)
{
   npt_ring_destroy_by_id(arg, TARGET + 1);
   atomic_store(&ring_gone, 1);
   return 0;
}

static int
test_ring_destroyed_during_its_own_seqno_wait(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx && make_ring(ctx, TARGET) && make_ring(ctx, TARGET + 1));
   SEND(ctx, TARGET + 1, struct npt_cmd_wait_virtqueue_seqno, 0,
        .header.cmd_type = TRANSPORT(RING, WAIT_VQ_SEQNO),
        .ring_id = TARGET, .seqno = FAR);
   usleep(3000);

   thrd_t thread;
   atomic_store(&ring_gone, 0);
   EXPECT(thrd_create(&thread, destroy_waiter, ctx) == thrd_success);
   EXPECT(wait_for(&ring_gone));
   thrd_join(thread, NULL);
   EXPECT(!ctx->cs_fatal_error);

   npt_context_destroy(ctx);
   return 1;
}

static int
test_ring_memory_destroyed_under_a_peer_wait(void)
{
   for (int round = 0; round < ROUNDS; round++) {
      struct npt_context *ctx = make_waiters();
      EXPECT(ctx);
      wait_for_peers(ctx);
      npt_context_destroy_resource(ctx, TARGET);
      usleep(1000);
      npt_context_destroy(ctx);
   }
   return 1;
}

static int
test_context_destroyed_under_a_peer_wait(void)
{
   for (int round = 0; round < ROUNDS; round++) {
      struct npt_context *ctx = make_waiters();
      EXPECT(ctx);
      wait_for_peers(ctx);
      npt_context_destroy(ctx);
   }
   return 1;
}

static int
test_command_stream_outlives_its_memory(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx && make_ring(ctx, TARGET) && make_shm(ctx, DATA_SHM_ID));
   struct fake *held = new_fake(context_vtbl, true);
   struct fake *next = new_fake(context_vtbl, false);
   held->left = NULL;
   npt_context_register_object(ctx, 20, held,
                               NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
   npt_context_register_object(ctx, 21, next,
                               NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);

   const struct npt_command_header nested[] = {
      { .cmd_type = FLUSH, .object_id = 20, .cmd_size = sizeof(nested[0]) },
      { .cmd_type = FLUSH, .object_id = 21, .cmd_size = sizeof(nested[0]) },
   };
   memcpy(shm(ctx, DATA_SHM_ID), nested, sizeof(nested));
   SEND(ctx, TARGET, struct npt_cmd_execute_command_stream, 0,
        .header.cmd_type = TRANSPORT(RESOURCE, EXECUTE_CMD_STREAM),
        .res_id = DATA_SHM_ID, .size = sizeof(nested));

   EXPECT(wait_for(&entered));
   npt_context_destroy_resource(ctx, DATA_SHM_ID);
   atomic_store(&open_gate, 1);
   EXPECT(wait_for(&left));
   EXPECT(next->calls == 1);

   npt_context_destroy(ctx);
   return 1;
}

static int
test_feedback_poll_outlives_its_slot(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx && make_ring(ctx, TARGET) && make_shm(ctx, DATA_SHM_ID));
   struct fake *fence = new_fake(fence_vtbl, true);
   npt_context_register_object(ctx, 20, fence, NPT_OBJECT_TYPE_ID3D11FENCE);
   npt_feedback_fence_register(ctx, 20, DATA_SHM_ID, 0,
                               NPT_FENCE_FEEDBACK_API_D3D11);
   npt_feedback_fence_mark_signal(ctx, fence, 7);

   EXPECT(wait_for(&entered));
   npt_context_destroy_resource(ctx, DATA_SHM_ID);
   atomic_store(&open_gate, 1);
   EXPECT(wait_for(&left));

   npt_context_destroy(ctx);
   return 1;
}

static int
test_query_poll_outlives_its_context(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx && make_shm(ctx, DATA_SHM_ID));
   struct fake *ended_on = new_fake(context_vtbl, false);
   struct fake *query = new_fake(fence_vtbl, false);
   npt_context_register_object(ctx, 20, ended_on,
                               NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
   npt_context_register_object(ctx, 21, query, NPT_OBJECT_TYPE_ID3D11QUERY);
   npt_feedback_query_register(ctx, 21, DATA_SHM_ID, 0, 4);
   npt_feedback_query_mark_end(ctx, ended_on, query);

   npt_context_release_object_ordered(ctx, 20, NULL, 0);
   npt_feedback_poll_interval(ctx, 0);
   EXPECT(atomic_load(&left));

   atomic_store(&freed, 0);
   npt_feedback_query_register(ctx, 21, DATA_SHM_ID, 0, 4);
   EXPECT(atomic_load(&freed));

   for (int unregister = 0; unregister < 2; unregister++) {
      ended_on = new_fake(context_vtbl, false);
      npt_context_register_object(ctx, 20, ended_on,
                                  NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
      npt_feedback_query_mark_end(ctx, ended_on, query);
      npt_context_release_object_ordered(ctx, 20, NULL, 0);
      atomic_store(&freed, 0);
      if (!unregister) {
         npt_feedback_unregister(ctx, 21);
         npt_feedback_query_register(ctx, 21, DATA_SHM_ID, 0, 4);
      } else {
         npt_context_destroy(ctx);
      }
      EXPECT(atomic_load(&freed));
   }
   return 1;
}

static int
test_object_released_under_a_call(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx && make_ring(ctx, TARGET) && make_ring(ctx, TARGET + 1));
   for (int cached = 0; cached < 2; cached++) {
      struct fake *held = new_fake(context_vtbl, true);
      const struct npt_command_header flush = {
         .cmd_type = FLUSH, .object_id = 20, .cmd_size = sizeof(flush),
      };
      npt_context_register_object(ctx, 20, held,
                                  NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
      if (cached) {
         atomic_store(&open_gate, 1);
         send(ctx, TARGET, &flush, sizeof(flush));
         EXPECT(wait_for(&left));
         usleep(1000);
         atomic_store(&entered, 0);
         atomic_store(&open_gate, 0);
         atomic_store(&left, 0);
      }
      send(ctx, TARGET, &flush, sizeof(flush));
      EXPECT(wait_for(&entered));

      SEND(ctx, TARGET + 1, struct npt_cmd_com_release, 20,
           .header.cmd_type = TRANSPORT(COM, RELEASE));
      struct npt_ring *peer = npt_ring_find_by_id(ctx, TARGET + 1);
      for (int i = 0; i < 5000 &&
           npt_ring_load_head(peer) != npt_ring_load_tail(peer); i++)
         usleep(100);
      EXPECT(!npt_context_lookup_object(ctx, NULL, 20,
                                        NPT_OBJECT_TYPE_IUNKNOWN));

      atomic_store(&freed, 0);
      atomic_store(&open_gate, 1);
      EXPECT(wait_for(&left));
      EXPECT(wait_for(&freed));
   }
   npt_context_destroy(ctx);
   return 1;
}

/* A dynamic buffer whose every discard frees its memory for other memory,
 * and the device whose lock its context takes for each call. */
#define MAP_SIZE 4096

static mtx_t device_lock;
static uint8_t *buffer_mem;
static atomic_int discards, pause_map, paused, copies;
static uint8_t copied[8];

static HRESULT NPT_STDMETHODCALLTYPE
same_qi(void *self, const GUID *riid, void **out)
{
   (void)riid;
   *out = self;
   return 0;
}

static uint32_t NPT_STDMETHODCALLTYPE
same_ref(void *self)
{
   (void)self;
   return 1;
}

static void NPT_STDMETHODCALLTYPE
device_enter(void *self)
{
   (void)self;
   mtx_lock(&device_lock);
}

static void NPT_STDMETHODCALLTYPE
device_leave(void *self)
{
   (void)self;
   mtx_unlock(&device_lock);
}

static void *const device_vtbl[] = {
   [0] = (void *)same_qi, [1] = (void *)same_ref, [2] = (void *)same_ref,
   [NPT_VTBL_ID3D11Multithread_Enter] = (void *)device_enter,
   [NPT_VTBL_ID3D11Multithread_Leave] = (void *)device_leave,
};

static void *const *map_device = device_vtbl;

static void NPT_STDMETHODCALLTYPE
child_get_device(void *self, ID3D11Device **out)
{
   (void)self;
   *out = (ID3D11Device *)&map_device;
}

static void NPT_STDMETHODCALLTYPE
buffer_get_type(void *self, D3D11_RESOURCE_DIMENSION *out)
{
   (void)self;
   *out = D3D11_RESOURCE_DIMENSION_BUFFER;
}

static void NPT_STDMETHODCALLTYPE
buffer_get_desc(void *self, D3D11_BUFFER_DESC *out)
{
   (void)self;
   *out = (D3D11_BUFFER_DESC){ .ByteWidth = MAP_SIZE };
}

static HRESULT NPT_STDMETHODCALLTYPE
buffer_map(void *self, void *res, UINT sub, D3D11_MAP type, UINT flags,
           D3D11_MAPPED_SUBRESOURCE *out)
{
   (void)self;
   (void)res;
   (void)sub;
   (void)flags;
   mtx_lock(&device_lock);
   if (type == D3D11_MAP_WRITE_DISCARD) {
      free(buffer_mem);
      buffer_mem = malloc(MAP_SIZE);
      atomic_fetch_add(&discards, 1);
   }
   out->pData = buffer_mem;
   out->RowPitch = out->DepthPitch = MAP_SIZE;
   mtx_unlock(&device_lock);

   /* Another ring gets 50 ms to discard before the copy into this. */
   const int seen = atomic_load(&discards);
   if (atomic_exchange(&pause_map, 0)) {
      atomic_store(&paused, 1);
      for (int i = 0; i < 500 && atomic_load(&discards) == seen; i++)
         usleep(100);
   }
   return 0;
}

static void NPT_STDMETHODCALLTYPE
buffer_unmap(void *self, void *res, UINT sub)
{
   (void)self;
   (void)res;
   (void)sub;
   copied[atomic_fetch_add(&copies, 1) % 8] = buffer_mem[MAP_SIZE - 1];
}

static void *const map_buffer_vtbl[] = {
   [0] = (void *)same_qi, [1] = (void *)same_ref, [2] = (void *)same_ref,
   [NPT_VTBL_ID3D11DeviceChild_GetDevice] = (void *)child_get_device,
   [NPT_VTBL_ID3D11Resource_GetType] = (void *)buffer_get_type,
   [NPT_VTBL_ID3D11Buffer_GetDesc] = (void *)buffer_get_desc,
};

static void *const map_context_vtbl[] = {
   [0] = (void *)same_qi, [1] = (void *)same_ref, [2] = (void *)same_ref,
   [NPT_VTBL_ID3D11DeviceChild_GetDevice] = (void *)child_get_device,
   [NPT_VTBL_ID3D11DeviceContext_Map] = (void *)buffer_map,
   [NPT_VTBL_ID3D11DeviceContext_Unmap] = (void *)buffer_unmap,
};

static bool
wait_drained(struct npt_context *ctx, uint32_t ring_id)
{
   const struct npt_ring *ring = npt_ring_find_by_id(ctx, ring_id);
   for (int i = 0; i < 50000 &&
        npt_ring_load_head(ring) != npt_ring_load_tail(ring); i++)
      usleep(100);
   return npt_ring_load_head(ring) == npt_ring_load_tail(ring);
}

#define SEND_UNMAP(ctx, ring_id, access)                 \
   SEND(ctx, ring_id, struct npt_cmd_unmap_resource, 0,  \
        .header.cmd_type = TRANSPORT(RESOURCE, UNMAP),   \
        .context_id = 20, .resource_id = 21,             \
        .shmem_res_id = DATA_SHM_ID, .byte_size = MAP_SIZE, \
        .access_flags = (access))

static int
test_unmap_while_another_ring_discards(void)
{
   const uint32_t discard = NPT_MAP_ACCESS_WRITE | NPT_MAP_ACCESS_DISCARD;
   static void *const *context = map_context_vtbl;
   static void *const *buffer = map_buffer_vtbl;
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx && make_ring(ctx, TARGET) && make_ring(ctx, TARGET + 1) &&
          make_shm(ctx, DATA_SHM_ID));
   mtx_init(&device_lock, mtx_plain | mtx_recursive);
   buffer_mem = malloc(MAP_SIZE);
   npt_context_register_object(ctx, 20, &context,
                               NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
   npt_context_register_object(ctx, 21, &buffer,
                               NPT_OBJECT_TYPE_ID3D11BUFFER);

   for (int paired = 0; paired < 2; paired++) {
      uint32_t row_pitch, depth_pitch, mapped_size, cookie;
      if (paired)
         EXPECT(npt_resource_map(ctx, 20, 21, 0, discard, 0, DATA_SHM_ID,
                                 NPT_MAP_RANGE_NULL, NPT_MAP_RANGE_NULL,
                                 MAP_SIZE, 0, 0, 0, &row_pitch, &depth_pitch,
                                 &mapped_size, &cookie) == NPT_S_OK);
      atomic_store(&paused, 0);
      atomic_store(&pause_map, 1);
      SEND_UNMAP(ctx, TARGET, paired ? 0 : discard);
      EXPECT(wait_for(&paused));
      SEND_UNMAP(ctx, TARGET + 1, discard);
      EXPECT(wait_drained(ctx, TARGET) && wait_drained(ctx, TARGET + 1));
   }
   EXPECT(atomic_load(&discards) == 4);

   npt_context_destroy(ctx);
   free(buffer_mem);
   mtx_destroy(&device_lock);
   return 1;
}

/* The Windows driver frees a texture's pool blob right behind the UNMAP that
 * copies out of it, and may give its id to the next blob at once. */
static int
test_unmap_behind_its_memorys_destroy(void)
{
   const uint32_t discard = NPT_MAP_ACCESS_WRITE | NPT_MAP_ACCESS_DISCARD;
   static void *const *context = map_context_vtbl;
   static void *const *buffer = map_buffer_vtbl;
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx && make_ring(ctx, TARGET) && make_ring(ctx, TARGET + 1));
   mtx_init(&device_lock, mtx_plain | mtx_recursive);
   buffer_mem = malloc(MAP_SIZE);
   npt_context_register_object(ctx, 20, &context,
                               NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
   npt_context_register_object(ctx, 21, &buffer,
                               NPT_OBJECT_TYPE_ID3D11BUFFER);
   npt_context_register_object(ctx, 22, new_fake(context_vtbl, true),
                               NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);

   struct npt_command_header flush = { .cmd_type = FLUSH,
                                       .cmd_size = sizeof(flush),
                                       .object_id = 22 };
   send(ctx, TARGET, &flush, sizeof(flush));
   EXPECT(wait_for(&entered));

   /* Three blobs by one id, the last still there, while the ring is held. */
   for (int i = 1; i <= 3; i++) {
      EXPECT(make_shm(ctx, DATA_SHM_ID));
      memset(shm(ctx, DATA_SHM_ID), i, MAP_SIZE);
      SEND_UNMAP(ctx, TARGET, discard);
      if (i == 3)
         break;
      npt_context_destroy_resource(ctx, DATA_SHM_ID);
      EXPECT(!npt_context_get_resource(ctx, DATA_SHM_ID));
   }

   /* A ring that was not behind takes the id as it is now. */
   atomic_store(&copies, 0);
   SEND_UNMAP(ctx, TARGET + 1, discard);
   EXPECT(wait_drained(ctx, TARGET + 1));
   EXPECT(atomic_load(&copies) == 1 && copied[0] == 3);

   atomic_store(&open_gate, 1);
   EXPECT(wait_drained(ctx, TARGET));
   EXPECT(atomic_load(&copies) == 4);
   EXPECT(copied[1] == 1 && copied[2] == 2 && copied[3] == 3);
   EXPECT(!ctx->cs_fatal_error);

   npt_context_destroy(ctx);
   free(buffer_mem);
   mtx_destroy(&device_lock);
   return 1;
}

static atomic_int opened;

static HRESULT NPT_STDMETHODCALLTYPE
device_open_shared(void *self, HANDLE handle, const GUID *riid, void **out)
{
   (void)self;
   (void)riid;
   const dxn_shared_texture *desc = (const void *)(uintptr_t)handle;
   uint8_t *bytes = mmap(NULL, RING_SHM, PROT_READ, MAP_SHARED, desc->fd, 0);
   if (bytes == MAP_FAILED)
      return NPT_E_FAIL;
   atomic_store(&opened, bytes[0]);
   munmap(bytes, RING_SHM);
   *out = new_fake(context_vtbl, true);
   return 0;
}

static void *const open_device_vtbl[] = {
   [0] = (void *)same_qi, [1] = (void *)same_ref, [2] = (void *)same_ref,
   [NPT_VTBL_ID3D11Device_OpenSharedResource] = (void *)device_open_shared,
};

/* Another context's texture takes the id of one this context has yet to let
 * go: the proxy sent the destroy and the import before the guest opened it. */
static int
test_open_ahead_of_its_import(void)
{
   static void *const *device = open_device_vtbl;
   atomic_uint sent, handled;
   atomic_init(&sent, 2);
   atomic_init(&handled, 0);
   atomic_store(&opened, 0);
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx && make_ring(ctx, TARGET) && make_shm(ctx, DATA_SHM_ID) &&
          make_shm(ctx, DATA_SHM_ID + 1));
   SEND(ctx, TARGET, struct npt_cmd_set_reply_stream, 0,
        .header.cmd_type = TRANSPORT(CORE, SET_REPLY_STREAM),
        .res_id = DATA_SHM_ID + 1, .size = RING_SHM);
   ctx->resource_ops_sent = &sent;
   ctx->resource_ops_handled = &handled;
   npt_context_register_object(ctx, 30, &device, NPT_OBJECT_TYPE_ID3D11DEVICE);
   memset(shm(ctx, DATA_SHM_ID), 1, RING_SHM);

   SEND(ctx, TARGET, struct npt_cmd_shared_open_res, 30,
        .header.cmd_type = TRANSPORT(SHARED, OPEN_RES),
        .res_id = DATA_SHM_ID, .mint_object_id = 31,
        .export_info.plane_count = 1,
        .export_info.allocation_size = RING_SHM);
   usleep(20000);
   EXPECT(atomic_load(&opened) == 0);

   npt_context_destroy_resource(ctx, DATA_SHM_ID);
   atomic_fetch_add(&handled, 1);
   EXPECT(make_shm(ctx, DATA_SHM_ID));
   memset(shm(ctx, DATA_SHM_ID), 2, RING_SHM);
   atomic_fetch_add(&handled, 1);

   EXPECT(wait_drained(ctx, TARGET));
   EXPECT(atomic_load(&opened) == 2);
   EXPECT(!ctx->cs_fatal_error);
   npt_context_destroy(ctx);
   return 1;
}

static int
test_reply_stream_set_while_its_memory_goes(void)
{
   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   EXPECT(ctx && make_ring(ctx, TARGET) && make_shm(ctx, DATA_SHM_ID));
   npt_context_register_object(ctx, 20, new_fake(context_vtbl, false),
                               NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
   struct npt_ring *ring = npt_ring_find_by_id(ctx, TARGET);

   /* The ring has looked the resource up and not yet made it its stream
    * when the destroy looks for streams on it. */
   mtx_lock(&ring->encoder.mutex);
   SEND(ctx, TARGET, struct npt_cmd_set_reply_stream, 0,
        .header.cmd_type = TRANSPORT(CORE, SET_REPLY_STREAM),
        .res_id = DATA_SHM_ID, .size = RING_SHM);
   usleep(20000);
   mtx_lock(&ctx->ring_mutex);
   list_del(&ring->head);
   mtx_unlock(&ctx->ring_mutex);
   npt_context_destroy_resource(ctx, DATA_SHM_ID);
   mtx_lock(&ctx->ring_mutex);
   list_addtail(&ring->head, &ctx->rings);
   mtx_unlock(&ctx->ring_mutex);
   mtx_unlock(&ring->encoder.mutex);

   SEND(ctx, TARGET, struct npt_cmd_com_query_interface, 20,
        .header.cmd_type = TRANSPORT(COM, QUERY_INTERFACE),
        .header.cmd_flags = NPT_CMD_FLAG_REPLY,
        .iid = NPT_IID_ID3D11DeviceContext, .guest_id = 21);
   for (int i = 0; i < 10000 &&
        npt_ring_load_head(ring) != npt_ring_load_tail(ring); i++)
      usleep(100);
   EXPECT(npt_ring_load_head(ring) == npt_ring_load_tail(ring));
   EXPECT(!ctx->cs_fatal_error);

   npt_context_destroy(ctx);
   return 1;
}

int
main(void)
{
   npt_renderer_init(0, NULL);
   struct npt_d3d_library *lib = npt_renderer_get_library();
   lib->pfn_event_create = event_create;
   lib->pfn_event_close = event_close;
   lib->pfn_event_dup_fd = event_dup_fd;

   printf("neptune lifetime tests:\n");
   RUN_TEST(test_event_released_more_than_registered);
   RUN_TEST(test_ring_destroyed_under_a_seqno_wait);
   RUN_TEST(test_ring_destroyed_during_its_own_seqno_wait);
   RUN_TEST(test_ring_memory_destroyed_under_a_peer_wait);
   RUN_TEST(test_context_destroyed_under_a_peer_wait);
   RUN_TEST(test_command_stream_outlives_its_memory);
   RUN_TEST(test_feedback_poll_outlives_its_slot);
   RUN_TEST(test_query_poll_outlives_its_context);
   RUN_TEST(test_unmap_while_another_ring_discards);
   RUN_TEST(test_unmap_behind_its_memorys_destroy);
   RUN_TEST(test_open_ahead_of_its_import);
   RUN_TEST(test_reply_stream_set_while_its_memory_goes);
   RUN_TEST(test_object_released_under_a_call);
   printf("%d/%d passed\n", tests_run - tests_failed, tests_run);
   return tests_failed ? 1 : 0;
}
