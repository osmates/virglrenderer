/*
 * Copyright 2021 Google LLC
 * SPDX-License-Identifier: MIT
 */

#include "render_state.h"

#include <inttypes.h>

#ifdef ENABLE_RENDER_SERVER_WORKER_THREAD
#include "c11/threads.h"
#endif

#include "render_context.h"
#include "virtgpu_drm.h"

#ifdef ENABLE_VENUS
#include "vkr_renderer.h"
#endif

#ifdef ENABLE_NEPTUNE
#include "npt_renderer.h"
#endif

/* Workers call into the renderer backend.  When they are processes, not much
 * care is required. But when workers are threads, we need to grab a lock to
 * protect the renderer.
 */
struct render_state {
#ifdef ENABLE_RENDER_SERVER_WORKER_THREAD
   /* protect renderer interface */
   mtx_t renderer_mutex;
   /* protect the below global states */
   mtx_t state_mutex;
#endif

   /* track and init/fini just once */
   int init_count;

   /* which renderers init brought up, as fini must match */
   bool venus_inited;
   bool neptune_inited;

   /* track the render_context */
   struct list_head contexts;
};

struct render_state state = {
#ifdef ENABLE_RENDER_SERVER_WORKER_THREAD
   .renderer_mutex = _MTX_INITIALIZER_NP,
   .state_mutex = _MTX_INITIALIZER_NP,
#endif
   .init_count = 0,
};

#ifdef ENABLE_RENDER_SERVER_WORKER_THREAD
static inline mtx_t *
render_state_lock(mtx_t *mtx)
{
   mtx_lock(mtx);
   return mtx;
}

static void
render_state_unlock(mtx_t **mtx)
{
   mtx_unlock(*mtx);
}

#define SCOPE_LOCK_STATE()                                                               \
   mtx_t *_state_mtx __attribute__((cleanup(render_state_unlock), unused)) =             \
      render_state_lock(&state.state_mutex)

#define SCOPE_LOCK_RENDERER()                                                            \
   mtx_t *_renderer_mtx __attribute__((cleanup(render_state_unlock), unused)) =          \
      render_state_lock(&state.renderer_mutex)

#else

#define SCOPE_LOCK_STATE()
#define SCOPE_LOCK_RENDERER()

#endif /* ENABLE_RENDER_SERVER_WORKER_THREAD */

static struct render_context *
render_state_lookup_context(uint32_t ctx_id)
{
   struct render_context *ctx = NULL;

   SCOPE_LOCK_STATE();
#ifdef ENABLE_RENDER_SERVER_WORKER_THREAD
   list_for_each_entry (struct render_context, iter, &state.contexts, head) {
      if (iter->ctx_id == ctx_id) {
         ctx = iter;
         break;
      }
   }
#else
   assert(list_is_singular(&state.contexts));
   ctx = list_first_entry(&state.contexts, struct render_context, head);
   assert(ctx->ctx_id == ctx_id);
   (void)ctx_id;
#endif

   return ctx;
}

#ifndef ENABLE_SAME_PROCESS_RENDER_SERVER
static void
render_state_cb_debug_logger(enum virgl_log_level_flags log_level,
                             const char *message,
                             UNUSED void* user_data)
{
   if (log_level >= VIRGL_LOG_LEVEL_WARNING)
      render_warn("%s", message);
   else
      render_log("%s", message);
}
#endif

static void
render_state_cb_retire_fence(uint32_t ctx_id, uint32_t ring_idx, uint64_t fence_id)
{
   struct render_context *ctx = render_state_lookup_context(ctx_id);
   assert(ctx);

   const uint32_t seqno = (uint32_t)fence_id;
   render_context_update_timeline(ctx, ring_idx, seqno);
}

#ifdef ENABLE_VENUS
static const struct vkr_renderer_callbacks render_state_vkr_cbs = {
#ifndef ENABLE_SAME_PROCESS_RENDER_SERVER
   .debug_logger = render_state_cb_debug_logger,
#endif
   .retire_fence = render_state_cb_retire_fence,
};
#endif

#ifdef ENABLE_NEPTUNE
static const struct npt_renderer_callbacks render_state_npt_cbs = {
#ifndef ENABLE_SAME_PROCESS_RENDER_SERVER
   .debug_logger = render_state_cb_debug_logger,
#endif
   .retire_fence = render_state_cb_retire_fence,
};
#endif

static void
render_state_add_context(struct render_context *ctx)
{
   SCOPE_LOCK_STATE();
   list_addtail(&ctx->head, &state.contexts);
}

static void
render_state_remove_context(struct render_context *ctx)
{
   SCOPE_LOCK_STATE();
   list_del(&ctx->head);
}

void
render_state_fini(void)
{
   SCOPE_LOCK_STATE();
   if (state.init_count) {
      state.init_count--;
      if (!state.init_count) {
#ifdef ENABLE_VENUS
         if (state.venus_inited)
            vkr_renderer_fini();
#endif
#ifdef ENABLE_NEPTUNE
         if (state.neptune_inited)
            npt_renderer_fini();
#endif
         state.venus_inited = false;
         state.neptune_inited = false;
      }
   }
}

bool
render_state_init(uint32_t init_flags)
{
   if (!(init_flags & VIRGL_RENDERER_NO_VIRGL))
      return false;

#ifdef ENABLE_VENUS
   const bool want_venus = init_flags & VIRGL_RENDERER_VENUS;
#else
   const bool want_venus = false;
#endif
#ifdef ENABLE_NEPTUNE
   const bool want_neptune = init_flags & VIRGL_RENDERER_NEPTUNE;
#else
   const bool want_neptune = false;
#endif
   if (!want_venus && !want_neptune)
      return false;

   SCOPE_LOCK_STATE();
   if (!state.init_count) {
#ifdef ENABLE_VENUS
      if (want_venus) {
         /* always use sync thread and async fence cb for low latency */
         const uint32_t vkr_flags =
            VKR_RENDERER_THREAD_SYNC | VKR_RENDERER_ASYNC_FENCE_CB |
            (init_flags & VIRGL_RENDERER_SHM_IMAGES ? VKR_RENDERER_SHM_IMAGES : 0);
         if (!vkr_renderer_init(vkr_flags, &render_state_vkr_cbs))
            return false;
      }
#endif
#ifdef ENABLE_NEPTUNE
      const uint32_t npt_flags =
         init_flags & VIRGL_RENDERER_D3D12 ? NPT_RENDERER_D3D12 : 0;
      if (want_neptune && !npt_renderer_init(npt_flags, &render_state_npt_cbs)) {
#ifdef ENABLE_VENUS
         if (want_venus)
            vkr_renderer_fini();
#endif
         return false;
      }
#endif

      list_inithead(&state.contexts);
      state.venus_inited = want_venus;
      state.neptune_inited = want_neptune;
   }

   state.init_count++;

   return true;
}

void
render_state_set_memory_limit(UNUSED uint64_t limit)
{
#ifdef ENABLE_VENUS
   SCOPE_LOCK_RENDERER();
   vkr_renderer_set_memory_limit(limit);
#endif
}

bool
render_state_create_context(struct render_context *ctx,
                            uint32_t flags,
                            uint32_t name_len,
                            const char *name)
{
   const uint32_t capset_id = flags & VIRGL_RENDERER_CONTEXT_FLAG_CAPSET_ID_MASK;

   {
      SCOPE_LOCK_RENDERER();
      switch (capset_id) {
#ifdef ENABLE_VENUS
      case VIRTGPU_DRM_CAPSET_VENUS:
         if (!state.venus_inited ||
             !vkr_renderer_create_context(ctx->ctx_id, flags, name_len, name))
            return false;
         ctx->backend = RENDER_BACKEND_VENUS;
         break;
#endif
#ifdef ENABLE_NEPTUNE
      case VIRTGPU_DRM_CAPSET_NEPTUNE:
         if (!state.neptune_inited ||
             !npt_renderer_create_context(ctx->ctx_id, flags, name_len, name))
            return false;
         ctx->backend = RENDER_BACKEND_NEPTUNE;
         break;
#endif
      default:
         render_log("unsupported capset_id %u", capset_id);
         return false;
      }
   }

   render_state_add_context(ctx);

   return true;
}

void
render_state_destroy_context(uint32_t ctx_id)
{
   struct render_context *ctx = render_state_lookup_context(ctx_id);
   if (!ctx)
      return;

   {
      SCOPE_LOCK_RENDERER();
      switch (ctx->backend) {
#ifdef ENABLE_VENUS
      case RENDER_BACKEND_VENUS:
         vkr_renderer_destroy_context(ctx_id);
         break;
#endif
#ifdef ENABLE_NEPTUNE
      case RENDER_BACKEND_NEPTUNE:
         npt_renderer_destroy_context(ctx_id);
         break;
#endif
      default:
         break;
      }
   }

   render_state_remove_context(ctx);
}

bool
render_state_submit_cmd(uint32_t ctx_id, void *cmd, uint32_t size)
{
   struct render_context *ctx = render_state_lookup_context(ctx_id);
   if (!ctx)
      return false;

   SCOPE_LOCK_RENDERER();
   switch (ctx->backend) {
#ifdef ENABLE_VENUS
   case RENDER_BACKEND_VENUS:
      return vkr_renderer_submit_cmd(ctx_id, cmd, size);
#endif
#ifdef ENABLE_NEPTUNE
   case RENDER_BACKEND_NEPTUNE:
      return npt_renderer_submit_cmd(ctx_id, cmd, size);
#endif
   default:
      return false;
   }
}

bool
render_state_submit_fence(uint32_t ctx_id,
                          uint32_t flags,
                          uint64_t ring_idx,
                          uint64_t fence_id)
{
   struct render_context *ctx = render_state_lookup_context(ctx_id);
   if (!ctx)
      return false;

   SCOPE_LOCK_RENDERER();
   switch (ctx->backend) {
#ifdef ENABLE_VENUS
   case RENDER_BACKEND_VENUS:
      return vkr_renderer_submit_fence(ctx_id, flags, ring_idx, fence_id);
#endif
#ifdef ENABLE_NEPTUNE
   case RENDER_BACKEND_NEPTUNE:
      return npt_renderer_submit_fence(ctx_id, flags, ring_idx, fence_id);
#endif
   default:
      return false;
   }
}

bool
render_state_create_resource(uint32_t ctx_id,
                             uint32_t res_id,
                             uint64_t blob_id,
                             uint64_t blob_size,
                             uint32_t blob_flags,
                             enum virgl_resource_fd_type *out_fd_type,
                             int *out_res_fd,
                             struct AHardwareBuffer **out_ahb,
                             uint32_t *out_map_info,
                             struct virgl_resource_vulkan_info *out_vulkan_info,
                             uint32_t *out_export_format)
{
   struct render_context *ctx = render_state_lookup_context(ctx_id);
   if (!ctx)
      return false;

   SCOPE_LOCK_RENDERER();
   switch (ctx->backend) {
#ifdef ENABLE_VENUS
   case RENDER_BACKEND_VENUS:
      return vkr_renderer_create_resource(ctx_id, res_id, blob_id, blob_size, blob_flags,
                                          out_fd_type, out_res_fd, out_ahb, out_map_info,
                                          out_vulkan_info);
#endif
#ifdef ENABLE_NEPTUNE
   case RENDER_BACKEND_NEPTUNE:
      *out_ahb = NULL;
      return npt_renderer_create_resource(ctx_id, res_id, blob_id, blob_size, blob_flags,
                                          out_fd_type, out_res_fd, out_map_info,
                                          out_export_format);
#endif
   default:
      return false;
   }
}

bool
render_state_import_resource(uint32_t ctx_id,
                             uint32_t res_id,
                             enum virgl_resource_fd_type fd_type,
                             int fd,
                             struct AHardwareBuffer *ahb,
                             uint64_t size)
{
   struct render_context *ctx = render_state_lookup_context(ctx_id);
   if (!ctx)
      return false;

   SCOPE_LOCK_RENDERER();
   switch (ctx->backend) {
#ifdef ENABLE_VENUS
   case RENDER_BACKEND_VENUS:
      return vkr_renderer_import_resource(ctx_id, res_id, fd_type, fd, ahb, size);
#endif
#ifdef ENABLE_NEPTUNE
   case RENDER_BACKEND_NEPTUNE:
      return !ahb && npt_renderer_import_resource(ctx_id, res_id, fd_type, fd, size);
#endif
   default:
      return false;
   }
}

void
render_state_destroy_resource(uint32_t ctx_id, uint32_t res_id)
{
   struct render_context *ctx = render_state_lookup_context(ctx_id);
   if (!ctx)
      return;

   SCOPE_LOCK_RENDERER();
   switch (ctx->backend) {
#ifdef ENABLE_VENUS
   case RENDER_BACKEND_VENUS:
      vkr_renderer_destroy_resource(ctx_id, res_id);
      break;
#endif
#ifdef ENABLE_NEPTUNE
   case RENDER_BACKEND_NEPTUNE:
      npt_renderer_destroy_resource(ctx_id, res_id);
      break;
#endif
   default:
      break;
   }
}

void
render_state_set_resource_ops(UNUSED struct render_context *ctx)
{
#ifdef ENABLE_NEPTUNE
   if (ctx->backend == RENDER_BACKEND_NEPTUNE)
      npt_renderer_set_resource_ops(ctx->ctx_id, &ctx->resource_ops->sent,
                                    &ctx->resource_ops->handled);
#endif
}
