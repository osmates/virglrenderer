/*
 * Copyright 2026 Ngo Quoc Dat
 * SPDX-License-Identifier: MIT
 *
 * The object table against fake COM objects: a command reaches an object
 * only through an interface the object has at the registered pointer.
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

static void *vtbl[SLOTS];

static void
init_vtbl(void)
{
   for (int i = 0; i < SLOTS; i++)
      vtbl[i] = (void *)fake_call;
   vtbl[0] = (void *)fake_qi;
   vtbl[1] = (void *)fake_add_ref;
   vtbl[2] = (void *)fake_release;
}

#define FAKE(...) { .vtbl = vtbl, .refs = 1, .iids = { __VA_ARGS__ } }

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
   printf("%d/%d passed\n", tests_run - tests_failed, tests_run);
   return tests_failed ? 1 : 0;
}
