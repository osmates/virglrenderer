/*
 * Copyright 2021 Google LLC
 * SPDX-License-Identifier: MIT
 */

#include "proxy_common.h"

#include "virtgpu_drm.h"

#include "proxy_client.h"
#include "proxy_memory.h"
#include "proxy_renderer.h"
#include "proxy_server.h"

#ifdef ENABLE_VENUS
#include "vkr_renderer.h"
#endif

#ifdef ENABLE_NEPTUNE
#include "npt_renderer.h"
#endif

int
proxy_renderer_init(const struct proxy_renderer_cbs *cbs, uint32_t flags)
{
   assert(flags & VIRGL_RENDERER_NO_VIRGL);

   proxy_renderer.cbs = cbs;
   proxy_renderer.flags = flags;

   proxy_renderer.server = proxy_server_create();
   if (!proxy_renderer.server)
      goto fail;

   proxy_renderer.client =
      proxy_client_create(proxy_renderer.server, proxy_renderer.flags);
   if (!proxy_renderer.client)
      goto fail;

   return 0;

fail:
   proxy_renderer_fini();
   return -1;
}

void
proxy_renderer_fini(void)
{
   if (proxy_renderer.client)
      proxy_client_destroy(proxy_renderer.client);

   if (proxy_renderer.server)
      proxy_server_destroy(proxy_renderer.server);

   proxy_memory_set_limit(0);
   proxy_memory_count(NULL, 0);
   memset(&proxy_renderer, 0, sizeof(struct proxy_renderer));
}

void
proxy_renderer_reset(void)
{
   proxy_client_reset(proxy_renderer.client);
}

void
proxy_renderer_set_memory_limit(uint64_t limit)
{
   proxy_memory_set_limit(limit);
}

uint64_t
proxy_renderer_count_memory(struct virgl_renderer_context_memory *contexts, uint32_t count)
{
   return proxy_memory_count(contexts, count);
}

size_t
proxy_get_capset(uint32_t set, void *caps)
{
   switch (set) {
#ifdef ENABLE_VENUS
   case VIRTGPU_DRM_CAPSET_VENUS:
      return vkr_get_capset(caps, proxy_renderer.flags);
#endif
#ifdef ENABLE_NEPTUNE
   case VIRTGPU_DRM_CAPSET_NEPTUNE:
      return npt_get_capset(caps, proxy_renderer.flags);
#endif
   default:
      break;
   }

   return 0;
}
