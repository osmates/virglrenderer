/*
 * Copyright 2021 Google LLC
 * SPDX-License-Identifier: MIT
 */

#include "proxy_context.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "virtgpu_drm.h"

#include "server/render_protocol.h"
#include "util/anon_file.h"
#include "util/bitscan.h"

#include "proxy_client.h"

struct proxy_fence {
   uint32_t flags;
   uint32_t seqno;
   uint64_t fence_id;
   struct list_head head;
};

static inline void
proxy_context_resource_add(struct proxy_context *ctx, uint32_t res_id)
{
   assert(!_mesa_hash_table_search(ctx->resource_table, (void *)(uintptr_t)res_id));
   _mesa_hash_table_insert(ctx->resource_table, (void *)(uintptr_t)res_id, NULL);
}

static inline bool
proxy_context_resource_find(struct proxy_context *ctx, uint32_t res_id)
{
   return _mesa_hash_table_search(ctx->resource_table, (void *)(uintptr_t)res_id);
}

static inline void
proxy_context_resource_remove(struct proxy_context *ctx, uint32_t res_id)
{
   _mesa_hash_table_remove_key(ctx->resource_table, (void *)(uintptr_t)res_id);
}

static inline bool
proxy_context_resource_table_init(struct proxy_context *ctx)
{
   ctx->resource_table = _mesa_hash_table_create_u32_keys(NULL);
   return ctx->resource_table;
}

static inline void
proxy_context_resource_table_fini(struct proxy_context *ctx)
{
   _mesa_hash_table_destroy(ctx->resource_table, NULL);
}

static bool
proxy_fence_is_signaled(const struct proxy_fence *fence, uint32_t cur_seqno)
{
   /* takes wrapping into account */
   const uint32_t d = cur_seqno - fence->seqno;
   return d < INT32_MAX;
}

static struct proxy_fence *
proxy_context_alloc_fence(struct proxy_context *ctx)
{
   struct proxy_fence *fence = NULL;

   if (proxy_renderer.flags & VIRGL_RENDERER_ASYNC_FENCE_CB)
      mtx_lock(&ctx->free_fences_mutex);

   if (!list_is_empty(&ctx->free_fences)) {
      fence = list_first_entry(&ctx->free_fences, struct proxy_fence, head);
      list_del(&fence->head);
   }

   if (proxy_renderer.flags & VIRGL_RENDERER_ASYNC_FENCE_CB)
      mtx_unlock(&ctx->free_fences_mutex);

   return fence ? fence : malloc(sizeof(*fence));
}

static void
proxy_context_free_fence(struct proxy_context *ctx, struct proxy_fence *fence)
{
   if (proxy_renderer.flags & VIRGL_RENDERER_ASYNC_FENCE_CB)
      mtx_lock(&ctx->free_fences_mutex);

   list_add(&fence->head, &ctx->free_fences);

   if (proxy_renderer.flags & VIRGL_RENDERER_ASYNC_FENCE_CB)
      mtx_unlock(&ctx->free_fences_mutex);
}

static uint32_t
proxy_context_load_timeline_seqno(struct proxy_context *ctx, uint32_t ring_idx)
{
   return atomic_load(&ctx->timeline_seqnos[ring_idx]);
}

static bool
proxy_context_retire_timeline_fences_locked(struct proxy_context *ctx,
                                            uint32_t ring_idx,
                                            uint32_t cur_seqno)
{
   struct proxy_timeline *timeline = &ctx->timelines[ring_idx];
   bool force_retire_all = false;

   /* check if the socket has been disconnected (i.e., the other end has
    * crashed) if no progress is made after a while
    */
   if (timeline->cur_seqno == cur_seqno && !list_is_empty(&timeline->fences)) {
      timeline->cur_seqno_stall_count++;
      if (timeline->cur_seqno_stall_count < 100 ||
          proxy_socket_is_connected(&ctx->socket))
         return false;

      /* socket has been disconnected */
      force_retire_all = true;
   }

   timeline->cur_seqno = cur_seqno;
   timeline->cur_seqno_stall_count = 0;

   list_for_each_entry_safe (struct proxy_fence, fence, &timeline->fences, head) {
      if (!proxy_fence_is_signaled(fence, timeline->cur_seqno) && !force_retire_all)
         return false;

      ctx->base.fence_retire(&ctx->base, ring_idx, fence->fence_id);

      list_del(&fence->head);
      proxy_context_free_fence(ctx, fence);
   }

   return true;
}

/* Returns the timelines that still have fences. */
static uint64_t
proxy_context_retire_fences_internal(struct proxy_context *ctx)
{
   if (ctx->sync_thread.fence_eventfd.read_fd >= 0)
      flush_eventfd(ctx->sync_thread.fence_eventfd.read_fd);

   if (proxy_renderer.flags & VIRGL_RENDERER_ASYNC_FENCE_CB)
      mtx_lock(&ctx->timeline_mutex);

   uint64_t new_busy_mask = 0;
   uint64_t old_busy_mask = ctx->timeline_busy_mask;
   while (old_busy_mask) {
      const uint32_t ring_idx = u_bit_scan64(&old_busy_mask);
      const uint32_t cur_seqno = proxy_context_load_timeline_seqno(ctx, ring_idx);
      if (!proxy_context_retire_timeline_fences_locked(ctx, ring_idx, cur_seqno))
         new_busy_mask |= 1ull << ring_idx;
   }

   ctx->timeline_busy_mask = new_busy_mask;

   if (proxy_renderer.flags & VIRGL_RENDERER_ASYNC_FENCE_CB)
      mtx_unlock(&ctx->timeline_mutex);

   return new_busy_mask;
}

static int
proxy_context_sync_thread(void *arg)
{
   struct proxy_context *ctx = arg;
   struct pollfd poll_fds[3] = {
      [0] = {
         .fd = ctx->sync_thread.fence_eventfd.read_fd,
         .events = POLLIN,
      },
      [1] = {
         .fd = ctx->socket.fd,
         /* macOS reports a hangup only when asked */
         .events = POLLHUP,
      },
      [2] = {
         .fd = ctx->sync_thread.stop_eventfd.read_fd,
         .events = POLLIN,
      },
   };

   assert(proxy_renderer.flags & VIRGL_RENDERER_ASYNC_FENCE_CB);

   while (true) {
      const int ret = poll(poll_fds, ARRAY_SIZE(poll_fds), -1);
      if (ret <= 0) {
         if (ret < 0 && (errno == EINTR || errno == EAGAIN))
            continue;

         proxy_log("failed to poll fence eventfd");
         break;
      }

      const uint64_t busy_mask = proxy_context_retire_fences_internal(ctx);
      if (poll_fds[2].revents)
         break;

      /* Nothing follows a hangup, which poll would report again at once. */
      if (poll_fds[1].revents && !busy_mask)
         poll_fds[1].fd = -1;
   }

   return 0;
}

/* Out-of-band fence routing.  Only Neptune event-ring fences qualify:
 * their retirement pairs with an ARM that travels independently (the host
 * parks whichever side arrives first), so registering them ahead of queued
 * submits is legal -- and registering them promptly is the point, since on
 * the main socket a fence queues behind the dispatch thread's in-flight
 * submits and every present-gate wake lags that backlog.  Low rings retire
 * in dispatch order ("everything before me was consumed") and have to stay
 * on the ordered main socket.  The ring split mirrors the host's
 * NPT_EVENT_RING_BASE convention: the upper half of the timeline range. */
static bool
proxy_context_fence_ring_is_oob(const struct proxy_context *ctx,
                                uint32_t ring_idx)
{
   return ctx->capset_id == VIRTGPU_DRM_CAPSET_NEPTUNE &&
          ring_idx >= PROXY_CONTEXT_TIMELINE_COUNT / 2;
}

static bool
proxy_context_fence_socket_attach(struct proxy_context *ctx)
{
   int fds[2];
   if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds)) {
      proxy_log("fence channel: socketpair failed");
      return false;
   }
   for (int i = 0; i < 2; i++) {
      const int flags = fcntl(fds[i], F_GETFD);
      if (flags >= 0)
         fcntl(fds[i], F_SETFD, flags | FD_CLOEXEC);
   }

   const struct render_context_op_attach_fence_socket_request req = {
      .header.op = RENDER_CONTEXT_OP_ATTACH_FENCE_SOCKET,
   };
   if (!proxy_socket_send_request_with_fds(&ctx->socket, &req, sizeof(req),
                                           &fds[1], 1)) {
      proxy_log("fence channel: attach failed");
      close(fds[0]);
      close(fds[1]);
      return false;
   }
   ctx->fence_context_fd = fds[1];
   proxy_socket_init(&ctx->fence_socket, fds[0]);
   return true;
}

static bool
proxy_context_fence_oob_submit(struct proxy_context *ctx,
                               uint32_t flags,
                               uint32_t ring_idx,
                               uint32_t seqno)
{
   if (ctx->fence_socket.fd == -1 && !proxy_context_fence_socket_attach(ctx))
      ctx->fence_socket.fd = -2;
   if (ctx->fence_socket.fd < 0)
      return false;

   if (ctx->fence_context_fd >= 0) {
      char taken;
      if (recv(ctx->fence_socket.fd, &taken, sizeof(taken), MSG_DONTWAIT) > 0 ||
          !proxy_socket_is_connected(&ctx->socket)) {
         close(ctx->fence_context_fd);
         ctx->fence_context_fd = -1;
      }
   }

   const struct render_context_op_submit_fence_request req = {
      .header.op = RENDER_CONTEXT_OP_SUBMIT_FENCE,
      .flags = flags,
      .ring_index = ring_idx,
      .seqno = seqno,
   };
   if (proxy_socket_send_record(&ctx->fence_socket, &req, sizeof(req)))
      return true;

   proxy_log("fence channel: send failed; falling back to the main socket");
   proxy_socket_fini(&ctx->fence_socket);
   ctx->fence_socket.fd = -2;
   return false;
}

static int
proxy_context_submit_fence(struct virgl_context *base,
                           uint32_t flags,
                           uint32_t ring_idx,
                           uint64_t fence_id)
{
   struct proxy_context *ctx = (struct proxy_context *)base;

   if (ring_idx >= PROXY_CONTEXT_TIMELINE_COUNT)
      return -EINVAL;

   struct proxy_timeline *timeline = &ctx->timelines[ring_idx];
   struct proxy_fence *fence = proxy_context_alloc_fence(ctx);
   if (!fence)
      return -ENOMEM;

   fence->flags = flags;
   fence->seqno = timeline->next_seqno++;
   fence->fence_id = fence_id;

   if (proxy_renderer.flags & VIRGL_RENDERER_ASYNC_FENCE_CB)
      mtx_lock(&ctx->timeline_mutex);

   list_addtail(&fence->head, &timeline->fences);
   const uint64_t old_busy_mask = ctx->timeline_busy_mask;
   ctx->timeline_busy_mask |= 1ull << ring_idx;

   if (proxy_renderer.flags & VIRGL_RENDERER_ASYNC_FENCE_CB)
      mtx_unlock(&ctx->timeline_mutex);

   /* Event-ring fences take the out-of-band channel: registered by the
    * server's dedicated fence thread instead of queueing behind the
    * dispatch thread's in-flight submits.  Any channel failure falls
    * through to the ordered synchronous path below. */
   if (proxy_context_fence_ring_is_oob(ctx, ring_idx) &&
       proxy_context_fence_oob_submit(ctx, flags, ring_idx, fence->seqno))
      return 0;

   const struct render_context_op_submit_fence_request req = {
      .header.op = RENDER_CONTEXT_OP_SUBMIT_FENCE,
      .flags = flags,
      .ring_index = ring_idx,
      .seqno = fence->seqno,
   };
   if (proxy_socket_send_request(&ctx->socket, &req, sizeof(req)))
      return 0;

   /* recover timeline fences and busy_mask on submit_fence request failure */
   if (proxy_renderer.flags & VIRGL_RENDERER_ASYNC_FENCE_CB)
      mtx_lock(&ctx->timeline_mutex);

   /* the context moves the seqnos, so its fence may have retired before this */
   bool pending = false;
   list_for_each_entry (struct proxy_fence, other, &timeline->fences, head)
      pending |= other == fence;
   if (pending) {
      list_del(&fence->head);
      ctx->timeline_busy_mask = old_busy_mask;
   }

   if (proxy_renderer.flags & VIRGL_RENDERER_ASYNC_FENCE_CB)
      mtx_unlock(&ctx->timeline_mutex);

   if (!pending)
      return 0;

   proxy_context_free_fence(ctx, fence);
   proxy_log("failed to submit fence");
   return -1;
}

static void
proxy_context_retire_fences(struct virgl_context *base)
{
   struct proxy_context *ctx = (struct proxy_context *)base;

   assert(!(proxy_renderer.flags & VIRGL_RENDERER_ASYNC_FENCE_CB));
   proxy_context_retire_fences_internal(ctx);
}

static int
proxy_context_get_fencing_fd(struct virgl_context *base)
{
   struct proxy_context *ctx = (struct proxy_context *)base;

   assert(!(proxy_renderer.flags & VIRGL_RENDERER_ASYNC_FENCE_CB));
   return ctx->sync_thread.fence_eventfd.read_fd;
}

static int
proxy_context_submit_cmd(struct virgl_context *base, const void *buffer, size_t size)
{
   struct proxy_context *ctx = (struct proxy_context *)base;

   if (!size)
      return 0;

   struct render_context_op_submit_cmd_request req = {
      .header.op = RENDER_CONTEXT_OP_SUBMIT_CMD,
      .size = size,
   };

   const size_t inlined = MIN2(size, sizeof(req.cmd));
   memcpy(req.cmd, buffer, inlined);

   if (!proxy_socket_send_request(&ctx->socket, &req, sizeof(req))) {
      proxy_log("failed to submit cmd");
      return -1;
   }

   if (size > inlined) {
      if (!proxy_socket_send_request(&ctx->socket, (const char *)buffer + inlined,
                                     size - inlined)) {
         proxy_socket_shutdown(&ctx->socket);
         proxy_log("failed to submit large cmd buffer");
         return -1;
      }
   }

   return 0;
}

static bool
validate_resource_fd_shm(int fd, uint64_t expected_size)
{
#if defined(HAVE_MEMFD_CREATE)
   static const int blocked_seals = F_SEAL_WRITE;

   const int seals = fcntl(fd, F_GET_SEALS);
   if (seals & blocked_seals) {
      proxy_log("failed to validate shm seals(%d): blocked(%d)", seals, blocked_seals);
      return false;
   }
#endif

   struct stat st;
   if (fstat(fd, &st) < 0) {
      proxy_log("failed to fstat shm fd");
      return false;
   }
#ifdef __APPLE__
   /* Alone among descriptors a POSIX shm has no file type, and it never
    * shrinks, where a file could under the mappings made of it. */
   if (st.st_mode & S_IFMT) {
      proxy_log("fd of type 0%o is no shm", st.st_mode & S_IFMT);
      return false;
   }
#endif
   if ((uint64_t)st.st_size < expected_size) {
      proxy_log("shm size(%" PRIu64 ") smaller than expected(%" PRIu64 ")",
                (uint64_t)st.st_size, expected_size);
      return false;
   }

   return true;
}

static inline int
add_required_seals_to_fd(int fd)
{
#if defined(HAVE_MEMFD_CREATE)
   return fcntl(fd, F_ADD_SEALS, F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW);
#else
   // if memfd_create is not available pretend file sealing worked
   (void)fd;
   return 0;
#endif
}

/* A context can write what it shares, so the count is the proxy's own. */
static void
proxy_context_count_resource_op(struct proxy_context *ctx)
{
   atomic_store(&ctx->resource_ops->sent, ++ctx->resource_ops_sent);
}

static void
proxy_context_destroy_resource(struct proxy_context *ctx, uint32_t res_id)
{
   const struct render_context_op_destroy_resource_request req = {
      .header.op = RENDER_CONTEXT_OP_DESTROY_RESOURCE,
      .res_id = res_id,
   };
   proxy_context_count_resource_op(ctx);
   if (!proxy_socket_send_request(&ctx->socket, &req, sizeof(req)))
      proxy_log("failed to destroy res %d", res_id);
}

static int
proxy_context_get_blob(struct virgl_context *base,
                       uint32_t res_id,
                       uint64_t blob_id,
                       uint64_t blob_size,
                       uint32_t blob_flags,
                       struct virgl_context_blob *blob)
{
   /* RENDER_CONTEXT_OP_CREATE_RESOURCE implies resource attach, thus proxy tracks
    * resources created here to avoid double attaching the same resource when proxy is on
    * attach_resource callback.
    */
   struct proxy_context *ctx = (struct proxy_context *)base;

   const struct render_context_op_create_resource_request req = {
      .header.op = RENDER_CONTEXT_OP_CREATE_RESOURCE,
      .res_id = res_id,
      .blob_id = blob_id,
      .blob_size = blob_size,
      .blob_flags = blob_flags,
   };
   if (!proxy_socket_send_request(&ctx->socket, &req, sizeof(req))) {
      proxy_log("failed to get blob %" PRIu64, blob_id);
      return -1;
   }

   struct render_context_op_create_resource_reply reply;
   int reply_fd;
   int reply_fd_count;
   if (!proxy_socket_receive_reply_with_fds(&ctx->socket, &reply, sizeof(reply),
                                            &reply_fd, 1, &reply_fd_count)) {
      proxy_log("failed to get reply of blob %" PRIu64, blob_id);
      return -1;
   }

   if (reply.has_ahb) {
#ifdef __ANDROID__
      if (reply.fd_type != VIRGL_RESOURCE_FD_INVALID || reply_fd_count) {
         proxy_log("invalid AHB reply for blob %" PRIu64, blob_id);
         if (reply_fd_count)
            close(reply_fd);
         proxy_socket_shutdown(&ctx->socket);
         return -1;
      }
      if (AHardwareBuffer_recvHandleFromUnixSocket(ctx->socket.fd, &blob->ahb)) {
         proxy_log("failed to receive AHB for blob %" PRIu64, blob_id);
         proxy_socket_shutdown(&ctx->socket);
         return -1;
      }

      blob->type = VIRGL_RESOURCE_FD_INVALID;
      proxy_context_resource_add(ctx, res_id);
      return 0;
#else
      proxy_log("unexpected AHB reply for blob %" PRIu64, blob_id);
      if (reply_fd_count)
         close(reply_fd);
      proxy_socket_shutdown(&ctx->socket);
      return -1;
#endif
   }

   if (!reply_fd_count) {
      proxy_log("invalid reply for blob %" PRIu64, blob_id);
      return -1;
   }

   bool reply_fd_valid = false;
   switch (reply.fd_type) {
#ifndef __APPLE__
   case VIRGL_RESOURCE_FD_DMABUF:
      /* TODO validate the fd is dmabuf >= blob_size */
      reply_fd_valid = true;
      break;
   case VIRGL_RESOURCE_FD_OPAQUE:
      /* this will be validated when imported by the client */
      reply_fd_valid = true;
      break;
#endif
   case VIRGL_RESOURCE_FD_SHM:
      /* validate the seals and size here */
      reply_fd_valid = !add_required_seals_to_fd(reply_fd) &&
                       validate_resource_fd_shm(reply_fd, blob_size);
      break;
   default:
      break;
   }
   if (reply.map_info > VIRGL_RENDERER_MAP_CACHE_WC)
      reply_fd_valid = false;
   if (!reply_fd_valid) {
      proxy_log("invalid fd type %d for blob %" PRIu64, reply.fd_type, blob_id);
      close(reply_fd);
      proxy_context_destroy_resource(ctx, res_id);
      return -1;
   }

   blob->type = reply.fd_type;
   blob->u.fd = reply_fd;
   blob->map_info = reply.map_info;

   if (reply.fd_type == VIRGL_RESOURCE_FD_OPAQUE)
      blob->vulkan_info = reply.vulkan_info;

   blob->export_format = reply.export_format;

   proxy_context_resource_add(ctx, res_id);

   return 0;
}

static int
proxy_context_transfer_3d(struct virgl_context *base,
                          struct virgl_resource *res,
                          UNUSED const struct vrend_transfer_info *info,
                          UNUSED int transfer_mode)
{
   struct proxy_context *ctx = (struct proxy_context *)base;

   proxy_log("no transfer support for ctx %d and res %d", ctx->base.ctx_id, res->res_id);
   return -1;
}

static void
proxy_context_detach_resource(struct virgl_context *base, struct virgl_resource *res)
{
   struct proxy_context *ctx = (struct proxy_context *)base;
   const uint32_t res_id = res->res_id;

   /* avoid detaching resource not belonging to this context */
   if (!proxy_context_resource_find(ctx, res_id))
      return;

   proxy_context_destroy_resource(ctx, res_id);
   proxy_context_resource_remove(ctx, res_id);
}

static void
proxy_context_attach_resource(struct virgl_context *base, struct virgl_resource *res)
{
   struct proxy_context *ctx = (struct proxy_context *)base;
   const uint32_t res_id = res->res_id;

   /* avoid importing resources created from RENDER_CONTEXT_OP_CREATE_RESOURCE */
   if (proxy_context_resource_find(ctx, res_id))
      return;

   if (res->ahb) {
#ifdef __ANDROID__
      assert(res->fd_type == VIRGL_RESOURCE_FD_INVALID);
      const struct render_context_op_import_resource_request req = {
         .header.op = RENDER_CONTEXT_OP_IMPORT_RESOURCE,
         .res_id = res_id,
         .fd_type = VIRGL_RESOURCE_FD_INVALID,
         .size = res->map_size,
         .has_ahb = true,
      };
      proxy_context_count_resource_op(ctx);
      if (!proxy_socket_send_request(&ctx->socket, &req, sizeof(req))) {
         proxy_log("failed to attach AHB res %d", res_id);
         return;
      }
      if (AHardwareBuffer_sendHandleToUnixSocket(res->ahb, ctx->socket.fd)) {
         proxy_socket_shutdown(&ctx->socket);
         proxy_log("failed to send AHB for res %d", res_id);
         return;
      }

      proxy_context_resource_add(ctx, res_id);
#endif
      return;
   }

   /* The current render protocol only supports importing dma-buf, shm or pipe resource
    * that can be exported to dma-buf. A protocol change is needed when there exists use
    * case for importing external Vulkan opaque resource.
    */
   if (res->fd_type != VIRGL_RESOURCE_FD_INVALID &&
       res->fd_type != VIRGL_RESOURCE_FD_DMABUF &&
       res->fd_type != VIRGL_RESOURCE_FD_SHM) {
      proxy_log("failed to attach res %d with fd_type %d", res_id, res->fd_type);
      return;
   }

   enum virgl_resource_fd_type res_fd_type = res->fd_type;
   int res_fd = res->fd;
   uint64_t res_size = res->map_size;
   bool close_res_fd = false;
   if (res_fd_type == VIRGL_RESOURCE_FD_INVALID) {
      /* importable pipe resouce can only export as dma-buf, or as shm where
       * vrend keeps shareable textures in shm */
      res_fd_type = virgl_resource_export_fd(res, &res_fd);
      if (res_fd_type != VIRGL_RESOURCE_FD_DMABUF && res_fd_type != VIRGL_RESOURCE_FD_SHM) {
         /* close fd for unexpected fd type from succeeded export */
         if (res_fd_type != VIRGL_RESOURCE_FD_INVALID)
            close(res_fd);
         proxy_log("exported res %d to unexpected fd_type %d", res_id, res_fd_type);
         return;
      }

      /* get the actual dma-buf size here because:
       * - pipe resource created by vrend has a zero map_size
       * - blob resource created by vrend can have non-zero fake map_size
       */
      if (res_fd_type == VIRGL_RESOURCE_FD_SHM) {
         struct stat st;
         res_size = fstat(res_fd, &st) ? 0 : (uint64_t)st.st_size;
      } else {
         res_size = lseek(res_fd, 0, SEEK_END);
      }

      close_res_fd = true;
   }

   /* the proxy ignores iovs since transfer_3d is not supported */
   const struct render_context_op_import_resource_request req = {
      .header.op = RENDER_CONTEXT_OP_IMPORT_RESOURCE,
      .res_id = res_id,
      .fd_type = res_fd_type,
      .size = res_size,
   };
   proxy_context_count_resource_op(ctx);
   if (proxy_socket_send_request_with_fds(&ctx->socket, &req, sizeof(req), &res_fd, 1))
      proxy_context_resource_add(ctx, res_id);
   else
      proxy_log("failed to attach res %d", res_id);

   if (res_fd >= 0 && close_res_fd)
      close(res_fd);
}

static void
proxy_context_destroy(struct virgl_context *base)
{
   struct proxy_context *ctx = (struct proxy_context *)base;

   /* ask the server process to terminate the context process */
   if (!proxy_client_destroy_context(ctx->client, ctx->base.ctx_id))
      proxy_log("failed to destroy ctx %d", ctx->base.ctx_id);

   if (ctx->fence_socket.fd >= 0)
      proxy_socket_fini(&ctx->fence_socket);
   if (ctx->fence_context_fd >= 0)
      close(ctx->fence_context_fd);

   proxy_memory_fini(&ctx->memory);

   if (ctx->sync_thread.fence_eventfd.read_fd >= 0) {
      if (ctx->sync_thread.created) {
         write_eventfd(ctx->sync_thread.stop_eventfd.write_fd, 1);
         thrd_join(ctx->sync_thread.thread, NULL);
      }

      close_eventfd(&ctx->sync_thread.fence_eventfd);
      close_eventfd(&ctx->sync_thread.stop_eventfd);
   }

   if (ctx->shmem.ptr)
      munmap(ctx->shmem.ptr, ctx->shmem.size);
   if (ctx->shmem.fd >= 0)
      close(ctx->shmem.fd);

   if (ctx->timeline_seqnos) {
      for (uint32_t i = 0; i < PROXY_CONTEXT_TIMELINE_COUNT; i++) {
         struct proxy_timeline *timeline = &ctx->timelines[i];
         list_for_each_entry_safe (struct proxy_fence, fence, &timeline->fences, head)
            free(fence);
      }
   }
   mtx_destroy(&ctx->timeline_mutex);

   list_for_each_entry_safe (struct proxy_fence, fence, &ctx->free_fences, head)
      free(fence);
   mtx_destroy(&ctx->free_fences_mutex);

   proxy_context_resource_table_fini(ctx);

   proxy_socket_fini(&ctx->socket);

   free(ctx);
}

static void
proxy_context_init_base(struct proxy_context *ctx)
{
   ctx->base.destroy = proxy_context_destroy;
   ctx->base.attach_resource = proxy_context_attach_resource;
   ctx->base.detach_resource = proxy_context_detach_resource;
   ctx->base.transfer_3d = proxy_context_transfer_3d;
   ctx->base.get_blob = proxy_context_get_blob;
   ctx->base.submit_cmd = proxy_context_submit_cmd;

   ctx->base.get_fencing_fd = proxy_context_get_fencing_fd;
   ctx->base.retire_fences = proxy_context_retire_fences;
   ctx->base.submit_fence = proxy_context_submit_fence;
}

static bool
proxy_context_init_fencing(struct proxy_context *ctx)
{
   /* The render server updates the shmem for the current seqnos and
    * optionally notifies using the eventfd.  That means, when only
    * VIRGL_RENDERER_THREAD_SYNC is set, we just need to set up the eventfd.
    * When VIRGL_RENDERER_ASYNC_FENCE_CB is also set, we need to create a sync
    * thread as well.
    *
    * Fence polling can always check the shmem directly.
    */
   if (!(proxy_renderer.flags & VIRGL_RENDERER_THREAD_SYNC))
      return true;

   if (create_eventfd(0, &ctx->sync_thread.fence_eventfd)) {
      proxy_log("failed to create fence eventfd");
      return false;
   }

   if (proxy_renderer.flags & VIRGL_RENDERER_ASYNC_FENCE_CB) {
      if (create_eventfd(0, &ctx->sync_thread.stop_eventfd)) {
         proxy_log("failed to create stop eventfd");
         return false;
      }

      int ret = thrd_create(&ctx->sync_thread.thread, proxy_context_sync_thread, ctx);
      if (ret != thrd_success) {
         proxy_log("failed to create sync thread");
         return false;
      }
      ctx->sync_thread.created = true;
   }

   return true;
}

static bool
proxy_context_init_timelines(struct proxy_context *ctx)
{
   atomic_uint *timeline_seqnos = ctx->shmem.ptr;
   for (uint32_t i = 0; i < ARRAY_SIZE(ctx->timelines); i++) {
      atomic_init(&timeline_seqnos[i], 0);

      struct proxy_timeline *timeline = &ctx->timelines[i];
      timeline->cur_seqno = 0;
      timeline->next_seqno = 1;
      list_inithead(&timeline->fences);
   }

   ctx->timeline_seqnos = timeline_seqnos;
   ctx->resource_ops = (void *)&timeline_seqnos[PROXY_CONTEXT_TIMELINE_COUNT];
   atomic_init(&ctx->resource_ops->sent, 0);
   atomic_init(&ctx->resource_ops->handled, 0);

   return true;
}

static int
alloc_memfd(const char *name, size_t size, void **out_ptr)
{
   int fd = os_create_anonymous_file(size, name);
   if (fd < 0)
      return -1;

   int ret = add_required_seals_to_fd(fd);
   if (ret)
      goto fail;

   if (!out_ptr)
      return fd;

   void *ptr = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
   if (ptr == MAP_FAILED)
      goto fail;

   *out_ptr = ptr;
   return fd;

fail:
   close(fd);
   return -1;
}

static bool
proxy_context_init_shmem(struct proxy_context *ctx)
{
   const size_t shmem_size = sizeof(*ctx->timeline_seqnos) * PROXY_CONTEXT_TIMELINE_COUNT +
                             sizeof(*ctx->resource_ops);
   ctx->shmem.fd = alloc_memfd("proxy-ctx", shmem_size, &ctx->shmem.ptr);
   if (ctx->shmem.fd < 0)
      return false;

   ctx->shmem.size = shmem_size;

   return true;
}

static bool
proxy_context_init(struct proxy_context *ctx, uint32_t ctx_flags, pid_t pid)
{
   if (!proxy_context_init_shmem(ctx) || !proxy_context_init_timelines(ctx) ||
       !proxy_context_init_fencing(ctx) || !proxy_context_resource_table_init(ctx)) {
      proxy_log("failed to pre-initialize context");
      return false;
   }

   struct render_context_op_init_request req = {
      .header.op = RENDER_CONTEXT_OP_INIT,
      .flags = ctx_flags,
      .shmem_size = ctx->shmem.size,
   };
   int req_fds[3] = { ctx->shmem.fd };
   int req_fd_count = 1;
   if (RENDER_CONTEXT_MEMORY_SOCKET) {
      if (!proxy_memory_init(&ctx->memory, pid, &req_fds[req_fd_count]))
         return false;
      req.memory_limit = proxy_memory_get_limit();
      req_fd_count++;
   }
   /* the render server only signals the eventfd; pass the write end */
   if (ctx->sync_thread.fence_eventfd.write_fd >= 0)
      req_fds[req_fd_count++] = ctx->sync_thread.fence_eventfd.write_fd;

   if (!proxy_socket_send_request_with_fds(&ctx->socket, &req, sizeof(req), req_fds,
                                           req_fd_count)) {
      proxy_log("failed to initialize context");
      return false;
   }

   return true;
}

struct virgl_context *
proxy_context_create(uint32_t ctx_id,
                     uint32_t ctx_flags,
                     size_t debug_len,
                     const char *debug_name)
{
   struct proxy_client *client = proxy_renderer.client;
   struct proxy_context *ctx;

   const uint32_t capset_id = ctx_flags & VIRGL_RENDERER_CONTEXT_FLAG_CAPSET_ID_MASK;

   int ctx_fd;
   pid_t pid;
   if (!proxy_client_create_context(client, ctx_id, capset_id, debug_len, debug_name,
                                    &ctx_fd, &pid)) {
      proxy_log("failed to create a context");
      return NULL;
   }

   ctx = calloc(1, sizeof(*ctx));
   if (!ctx) {
      close(ctx_fd);
      return NULL;
   }

   proxy_context_init_base(ctx);
   ctx->client = client;
   proxy_socket_init(&ctx->socket, ctx_fd);
   ctx->capset_id = capset_id;
   ctx->fence_socket.fd = -1;
   ctx->fence_context_fd = -1;
   ctx->memory.fd = -1;
   ctx->shmem.fd = -1;
   mtx_init(&ctx->timeline_mutex, mtx_plain);
   mtx_init(&ctx->free_fences_mutex, mtx_plain);
   list_inithead(&ctx->free_fences);
   ctx->sync_thread.fence_eventfd.read_fd = -1;
   ctx->sync_thread.fence_eventfd.write_fd = -1;
   ctx->sync_thread.stop_eventfd.read_fd = -1;
   ctx->sync_thread.stop_eventfd.write_fd = -1;

   if (!proxy_context_init(ctx, ctx_flags, pid)) {
      proxy_context_destroy(&ctx->base);
      return NULL;
   }

   return &ctx->base;
}
