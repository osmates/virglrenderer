/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * D3D11 resource manipulation for the RESOURCE_{UPDATE, MAP, UNMAP}
 * transport commands.  Resolves host resources via the object table,
 * walks the COM vtable for D3D11 Map/Unmap/Update, and (for MAP)
 * stashes sync-map state per (resource, subresource) so the matching
 * UNMAP can write back.
 */

#include "npt_resource.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "npt_com.h"
#include "npt_context.h"
#include "npt_extent.h"
#include "npt_hostmem.h"
#include "npt_library.h"
#include "neptune-protocol/npt_protocol_transport.h"

#include "neptune-protocol/npt_protocol_host_dispatch_types.h"
#include "neptune-protocol/npt_protocol_host_id3d12resource.h"

/* MAP and UNMAP name their API family with context_id: zero means a
 * D3D12 resource the guest maps directly, non-zero the ID3D11DeviceContext
 * to map it through.  Each family keeps an unrelated method at the slots
 * the other's path calls (ID3D12Resource::Map is slot 8, SetEvictionPriority
 * on an ID3D11Resource), so the resource is looked up as that family's. */
static void *
npt_resource_lookup(struct npt_context *ctx, uint64_t resource_id, bool d3d11)
{
   return npt_context_lookup_object(ctx, NULL, resource_id,
                                    d3d11 ? NPT_OBJECT_TYPE_ID3D11RESOURCE
                                          : NPT_OBJECT_TYPE_ID3D12RESOURCE);
}

/* True on the 1st, 2nd, 4th, 8th... refusal, so a guest repeating one
 * every frame does not flood the log. */
static bool
npt_resource_log_refusal(void)
{
   static _Atomic uint32_t refused;
   const uint32_t n =
      atomic_fetch_add_explicit(&refused, 1, memory_order_relaxed) + 1;
   return !(n & (n - 1));
}

/* One subresource as the backend describes it: a buffer's byte width,
 * or a texture mip's texel extent and format. */
struct npt_subresource_shape {
   bool buffer;
   uint32_t format;
   uint64_t width;
   uint32_t height;
   uint32_t depth;
};

/* D3D's largest texture extent, and its largest depth or array. */
#define NPT_MAX_TEXTURE_EXTENT 16384u
#define NPT_MAX_TEXTURE_LAYERS 2048u

static bool
npt_texture_shape(struct npt_subresource_shape *out, uint32_t format,
                  uint64_t w, uint32_t h, uint32_t d, uint32_t mips,
                  uint32_t layers, uint32_t subresource)
{
   if (w > NPT_MAX_TEXTURE_EXTENT || h > NPT_MAX_TEXTURE_EXTENT ||
       d > NPT_MAX_TEXTURE_LAYERS || layers > NPT_MAX_TEXTURE_LAYERS)
      return false;
   if (!mips)
      mips = npt_full_mip_count(w, h, d);
   const uint32_t mip = subresource % mips;
   if (!layers || subresource / mips >= layers || mip >= 32)
      return false;
   *out = (struct npt_subresource_shape){
      .format = format,
      .width = w >> mip ? w >> mip : 1,
      .height = h >> mip ? h >> mip : 1,
      .depth = d >> mip ? d >> mip : 1,
   };
   return true;
}

static bool
npt_d3d11_subresource_shape(void *resource, uint32_t subresource,
                            struct npt_subresource_shape *out)
{
   D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
   NPT_COM_VTBL_FUNC(PFN_ID3D11Resource_GetType, npt_com_vtable(resource),
                     NPT_VTBL_ID3D11Resource_GetType)(resource, &dim);
   switch (dim) {
   case D3D11_RESOURCE_DIMENSION_BUFFER: {
      D3D11_BUFFER_DESC desc;
      memset(&desc, 0, sizeof(desc));
      NPT_COM_VTBL_FUNC(PFN_ID3D11Buffer_GetDesc, npt_com_vtable(resource),
                        NPT_VTBL_ID3D11Buffer_GetDesc)(resource, &desc);
      *out = (struct npt_subresource_shape){
         .buffer = true, .width = desc.ByteWidth, .height = 1, .depth = 1,
      };
      return subresource == 0;
   }
   case D3D11_RESOURCE_DIMENSION_TEXTURE1D: {
      D3D11_TEXTURE1D_DESC desc;
      memset(&desc, 0, sizeof(desc));
      NPT_COM_VTBL_FUNC(PFN_ID3D11Texture1D_GetDesc, npt_com_vtable(resource),
                        NPT_VTBL_ID3D11Texture1D_GetDesc)(resource, &desc);
      return npt_texture_shape(out, desc.Format, desc.Width, 1, 1,
                               desc.MipLevels, desc.ArraySize, subresource);
   }
   case D3D11_RESOURCE_DIMENSION_TEXTURE2D: {
      D3D11_TEXTURE2D_DESC desc;
      memset(&desc, 0, sizeof(desc));
      NPT_COM_VTBL_FUNC(PFN_ID3D11Texture2D_GetDesc, npt_com_vtable(resource),
                        NPT_VTBL_ID3D11Texture2D_GetDesc)(resource, &desc);
      return npt_texture_shape(out, desc.Format, desc.Width, desc.Height, 1,
                               desc.MipLevels, desc.ArraySize, subresource);
   }
   case D3D11_RESOURCE_DIMENSION_TEXTURE3D: {
      D3D11_TEXTURE3D_DESC desc;
      memset(&desc, 0, sizeof(desc));
      NPT_COM_VTBL_FUNC(PFN_ID3D11Texture3D_GetDesc, npt_com_vtable(resource),
                        NPT_VTBL_ID3D11Texture3D_GetDesc)(resource, &desc);
      return npt_texture_shape(out, desc.Format, desc.Width, desc.Height,
                               desc.Depth, desc.MipLevels, 1, subresource);
   }
   default:
      return false;
   }
}

static bool
npt_d3d12_subresource_shape(void *resource, uint32_t subresource,
                            struct npt_subresource_shape *out)
{
   D3D12_RESOURCE_DESC desc;
   memset(&desc, 0, sizeof(desc));
   NPT_COM_VTBL_FUNC(PFN_ID3D12Resource_GetDesc, npt_com_vtable(resource),
                     NPT_VTBL_ID3D12Resource_GetDesc)(resource, &desc);
   switch (desc.Dimension) {
   case D3D12_RESOURCE_DIMENSION_BUFFER:
      *out = (struct npt_subresource_shape){
         .buffer = true, .width = desc.Width, .height = 1, .depth = 1,
      };
      return subresource == 0;
   case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
   case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
      return npt_texture_shape(out, desc.Format, desc.Width, desc.Height, 1,
                               desc.MipLevels, desc.DepthOrArraySize,
                               subresource);
   case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
      return npt_texture_shape(out, desc.Format, desc.Width, desc.Height,
                               desc.DepthOrArraySize, desc.MipLevels, 1,
                               subresource);
   default:
      return false;
   }
}

/* The texel extent a box may cover: a buffer's bytes, or the mip rounded
 * up to whole blocks, as D3D lets a box run to a small mip's last block. */
static void
npt_update_box_limit(const struct npt_subresource_shape *shape,
                     const struct npt_block_layout *l, D3D11_BOX *limit)
{
   const uint64_t w = shape->buffer ? shape->width
                                    : (shape->width + l->width - 1) /
                                         l->width * l->width;
   const uint64_t h = shape->buffer ? 1
                                    : ((uint64_t)shape->height + l->height -
                                       1) / l->height * l->height;
   *limit = (D3D11_BOX){
      .right = w > UINT32_MAX ? UINT32_MAX : (UINT)w,
      .bottom = h > UINT32_MAX ? UINT32_MAX : (UINT)h,
      .back = shape->buffer ? 1 : shape->depth,
   };
}

/* How far past the payload's start the backend reads for this update, or
 * false when it cannot be bounded or the box leaves the subresource. */
static bool
npt_update_read_extent(const struct npt_subresource_shape *shape,
                       uint32_t row_pitch, uint32_t depth_pitch,
                       const D3D11_BOX *box, uint64_t *out)
{
   struct npt_block_layout l = { 1, 1, 1 };
   if (!shape->buffer && !npt_dxgi_block_layout(shape->format, &l))
      return false;
   D3D11_BOX limit;
   npt_update_box_limit(shape, &l, &limit);
   if (box && (box->right > limit.right || box->bottom > limit.bottom ||
               box->back > limit.back))
      return false;
   if (shape->buffer) {
      *out = box ? box->right - box->left : shape->width;
      return true;
   }
   const uint32_t bw = box ? box->right - box->left : limit.right;
   const uint32_t bh = box ? box->bottom - box->top : limit.bottom;
   const uint32_t bd = box ? box->back - box->front : limit.back;
   *out = npt_region_read_extent(&l, bw, bh, bd, row_pitch,
                                 shape->depth > 1 ? depth_pitch : 0);
   return true;
}

void
npt_resource_update(struct npt_context *ctx, uint64_t context_id,
                    uint64_t resource_id, uint32_t subresource,
                    uint32_t row_pitch, uint32_t depth_pitch,
                    uint32_t byte_size,
                    bool has_box,
                    uint32_t box_left, uint32_t box_top, uint32_t box_front,
                    uint32_t box_right, uint32_t box_bottom, uint32_t box_back,
                    const void *payload)
{
   const bool d3d12 =
      npt_context_object_is(ctx, resource_id, NPT_OBJECT_TYPE_ID3D12RESOURCE);
   void *resource = npt_resource_lookup(ctx, resource_id, !d3d12);
   if (!resource) {
      npt_log("resource_update: NULL resource");
      return;
   }

   /* D3D makes an empty box a no-op; an inverted one would wrap below. */
   const D3D11_BOX box = {
      box_left, box_top, box_front, box_right, box_bottom, box_back,
   };
   if (has_box && (box_left >= box_right || box_top >= box_bottom ||
                   box_front >= box_back))
      return;

   struct npt_subresource_shape shape;
   uint64_t extent = 0;
   const bool known =
      (d3d12 ? npt_d3d12_subresource_shape(resource, subresource, &shape)
             : npt_d3d11_subresource_shape(resource, subresource, &shape)) &&
      npt_update_read_extent(&shape, row_pitch, depth_pitch,
                             has_box ? &box : NULL, &extent);
   if (!known || extent > byte_size) {
      if (npt_resource_log_refusal())
         npt_log("resource_update: resource 0x%" PRIx64 " sub %u: box "
                 "[%u,%u)x[%u,%u)x[%u,%u) outside it, or %" PRIu64
                 " bytes read from a %u-byte payload (pitch %u/%u), ignored",
                 resource_id, subresource, box_left, box_right, box_top,
                 box_bottom, box_front, box_back, extent, byte_size,
                 row_pitch, depth_pitch);
      return;
   }

   /* A D3D12 resource is not an ID3D11DeviceChild: slot 3 of its vtable is
    * GetPrivateData, so the D3D11 path below would call the wrong method
    * entirely and the update would be lost with no error anywhere. Route it
    * through the D3D12 API, which takes the same (subresource, box, pitches)
    * shape. WriteToSubresource requires the resource to be mapped, and the
    * guest's no-pointer Map is local bookkeeping that never reaches the host,
    * so the bracket has to be applied here. */
   if (d3d12) {
      PFN_ID3D12Resource_WriteToSubresource wts12 =
         NPT_COM_VTBL_FUNC(PFN_ID3D12Resource_WriteToSubresource,
                           npt_com_vtable(resource),
                           NPT_VTBL_ID3D12Resource_WriteToSubresource);
      if (!wts12) {
         npt_log("resource_update: no D3D12 WriteToSubresource");
         return;
      }
      const D3D12_BOX box12 = {
         box_left, box_top, box_front, box_right, box_bottom, box_back,
      };
      const D3D12_BOX *box12_arg = has_box ? &box12 : NULL;
      PFN_ID3D12Resource_Map map12 =
         NPT_COM_VTBL_FUNC(PFN_ID3D12Resource_Map, npt_com_vtable(resource),
                           NPT_VTBL_ID3D12Resource_Map);
      PFN_ID3D12Resource_Unmap unmap12 =
         NPT_COM_VTBL_FUNC(PFN_ID3D12Resource_Unmap, npt_com_vtable(resource),
                           NPT_VTBL_ID3D12Resource_Unmap);
      const bool mapped = map12 && !NPT_FAILED(map12(resource, subresource,
                                                     NULL, NULL));
      HRESULT hr = wts12(resource, subresource, box12_arg, payload,
                         row_pitch, depth_pitch);
      if (mapped && unmap12)
         unmap12(resource, subresource, NULL);
      if (NPT_FAILED(hr))
         npt_log("resource_update: D3D12 WriteToSubresource sub %u failed "
                 "0x%08x (mapped=%d pitch=%u/%u)", subresource,
                 (unsigned)hr, (int)mapped, row_pitch, depth_pitch);
      return;
   }

   const D3D11_BOX *box_arg = has_box ? &box : NULL;

   if (context_id) {
      void *deferred = npt_context_lookup_object(
         ctx, NULL, context_id, NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
      if (!deferred) {
         npt_log("resource_update: no context 0x%" PRIx64, context_id);
         return;
      }
      if (!npt_context_hold_object(ctx, deferred))
         return;
      PFN_ID3D11DeviceContext_UpdateSubresource update =
         NPT_COM_VTBL_FUNC(PFN_ID3D11DeviceContext_UpdateSubresource,
                           npt_com_vtable(deferred),
                           NPT_VTBL_ID3D11DeviceContext_UpdateSubresource);
      update(deferred, resource, subresource, box_arg, payload, row_pitch,
             depth_pitch);
      return;
   }

   ID3D11Device *device = NULL;
   PFN_ID3D11DeviceChild_GetDevice get_dev =
      NPT_COM_VTBL_FUNC(PFN_ID3D11DeviceChild_GetDevice,
                        npt_com_vtable(resource),
                        NPT_VTBL_ID3D11DeviceChild_GetDevice);
   get_dev(resource, &device);
   if (!device) {
      npt_log("resource_update: GetDevice returned NULL");
      return;
   }

   ID3D11DeviceContext *imm_ctx = NULL;
   PFN_ID3D11Device_GetImmediateContext get_ctx =
      NPT_COM_VTBL_FUNC(PFN_ID3D11Device_GetImmediateContext,
                        npt_com_vtable(device),
                        NPT_VTBL_ID3D11Device_GetImmediateContext);
   get_ctx(device, &imm_ctx);
   if (!imm_ctx) {
      npt_log("resource_update: GetImmediateContext returned NULL");
      npt_com_release(device);
      return;
   }
   if (!npt_context_hold_object(ctx, imm_ctx)) {
      npt_com_release(imm_ctx);
      npt_com_release(device);
      return;
   }

   PFN_ID3D11DeviceContext_UpdateSubresource update =
      NPT_COM_VTBL_FUNC(PFN_ID3D11DeviceContext_UpdateSubresource,
                        npt_com_vtable(imm_ctx),
                        NPT_VTBL_ID3D11DeviceContext_UpdateSubresource);
   update(imm_ctx, resource, subresource, box_arg, payload,
          row_pitch, depth_pitch);

   npt_com_release(imm_ctx);
   npt_com_release(device);
}

/* Returns 0 on invalid flags (causes D3D11 Map to fail). */
static D3D11_MAP
npt_access_flags_to_d3d11_map(uint32_t access_flags)
{
   const bool read = access_flags & NPT_MAP_ACCESS_READ;
   const bool write = access_flags & NPT_MAP_ACCESS_WRITE;

   if (read && write)
      return D3D11_MAP_READ_WRITE;
   if (read)
      return D3D11_MAP_READ;
   if (access_flags & NPT_MAP_ACCESS_DISCARD)
      return D3D11_MAP_WRITE_DISCARD;
   if (access_flags & NPT_MAP_ACCESS_NO_OVERWRITE)
      return D3D11_MAP_WRITE_NO_OVERWRITE;
   if (write)
      return D3D11_MAP_WRITE;

   return (D3D11_MAP)0;
}

/* ---- per-context sync-map bookkeeping --------------------------------- */

/* Callers hold sync_maps.mutex for these three. */
static struct npt_sync_map_entry *
npt_sync_map_find(struct npt_context *ctx, uint64_t resource_id,
                  uint32_t subresource)
{
   for (uint32_t i = 0; i < ctx->sync_maps.count; ++i) {
      struct npt_sync_map_entry *e = &ctx->sync_maps.entries[i];
      if (e->resource_id == resource_id && e->subresource == subresource)
         return e;
   }
   return NULL;
}

static struct npt_sync_map_entry *
npt_sync_map_add(struct npt_context *ctx)
{
   if (ctx->sync_maps.count == ctx->sync_maps.cap) {
      uint32_t cap = ctx->sync_maps.cap ? ctx->sync_maps.cap * 2 : 8;
      struct npt_sync_map_entry *e =
         realloc(ctx->sync_maps.entries, cap * sizeof(*e));
      if (!e)
         return NULL;
      ctx->sync_maps.entries = e;
      ctx->sync_maps.cap = cap;
   }
   return &ctx->sync_maps.entries[ctx->sync_maps.count++];
}

static void
npt_sync_map_remove(struct npt_context *ctx, struct npt_sync_map_entry *e)
{
   uint32_t idx = (uint32_t)(e - ctx->sync_maps.entries);
   ctx->sync_maps.entries[idx] =
      ctx->sync_maps.entries[--ctx->sync_maps.count];
}

/* The guest gave `resource_id` up: what it left mapped ends with it. */
void
npt_resource_forget_maps(struct npt_context *ctx, uint64_t resource_id)
{
   void *resource;
   do {
      resource = NULL;
      mtx_lock(&ctx->sync_maps.mutex);
      for (uint32_t i = 0; i < ctx->sync_maps.count && !resource; i++) {
         struct npt_sync_map_entry *e = &ctx->sync_maps.entries[i];
         if (e->resource_id == resource_id) {
            resource = e->resource;
            npt_sync_map_remove(ctx, e);
         }
      }
      mtx_unlock(&ctx->sync_maps.mutex);
      if (resource)
         npt_com_release(resource);
   } while (resource);
}

/* Takes the entry out of the table; false when there is none, or it is a
 * persistent map, which no UNMAP ends. */
static bool
npt_sync_map_take(struct npt_context *ctx, uint64_t resource_id,
                  uint32_t subresource, struct npt_sync_map_entry *out)
{
   mtx_lock(&ctx->sync_maps.mutex);
   struct npt_sync_map_entry *e =
      npt_sync_map_find(ctx, resource_id, subresource);
   const bool taken = e && !e->persistent;
   if (taken) {
      *out = *e;
      npt_sync_map_remove(ctx, e);
   } else if (e) {
      npt_log("unmap_resource: resource 0x%" PRIx64 " is persistent, "
              "ignoring unmap", resource_id);
   } else {
      npt_log("unmap_resource: resource 0x%" PRIx64 " sub %u not mapped",
              resource_id, subresource);
   }
   mtx_unlock(&ctx->sync_maps.mutex);
   return taken;
}

/* The bytes at pData the backend's Map made valid for this subresource, by
 * the pitches that Map returned.  A backend that sizes its memory in 32 bits
 * has less than that behind a mapping of 4 GiB or more, so it has none. */
static bool
npt_mapped_extent(const struct npt_subresource_shape *shape,
                  const D3D11_MAPPED_SUBRESOURCE *mapped, uint64_t *out)
{
   if (shape->buffer) {
      *out = shape->width;
      return true;
   }
   struct npt_block_layout l;
   if (!npt_dxgi_block_layout(shape->format, &l))
      return false;
   *out = (uint64_t)(shape->depth - 1) * mapped->DepthPitch +
          npt_block_rows(&l, shape->height) * mapped->RowPitch;
   return *out <= UINT32_MAX;
}

/* With a ref; NULL when there is none. */
static void *
npt_d3d11_child_device(void *child)
{
   ID3D11Device *device = NULL;
   NPT_COM_VTBL_FUNC(PFN_ID3D11DeviceChild_GetDevice, npt_com_vtable(child),
                     NPT_VTBL_ID3D11DeviceChild_GetDevice)(child, &device);
   return device;
}

/* The context a map of `resource` goes through, or NULL.  It must be one of
 * the resource's own device: the backend takes any, but only a device's own
 * lock orders the calls that move its buffers' memory. */
static void *
npt_d3d11_map_context(struct npt_context *ctx, uint64_t context_id,
                      void *resource)
{
   void *imm_ctx = npt_context_lookup_object(
      ctx, NULL, context_id, NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
   if (!imm_ctx)
      return NULL;
   void *device = npt_d3d11_child_device(resource);
   void *context_device = npt_d3d11_child_device(imm_ctx);
   const bool same = device && device == context_device;
   if (device)
      npt_com_release(device);
   if (context_device)
      npt_com_release(context_device);
   if (!same) {
      if (npt_resource_log_refusal())
         npt_log("map: context 0x%" PRIx64 " is not of the resource's "
                 "device, refused", context_id);
      return NULL;
   }
   if (!npt_context_hold_object(ctx, imm_ctx))
      return NULL;
   return imm_ctx;
}

static void
npt_resource_backend_unmap(void *imm_ctx, void *resource,
                           uint32_t subresource)
{
   if (imm_ctx) {
      NPT_COM_VTBL_FUNC(PFN_ID3D11DeviceContext_Unmap,
                        npt_com_vtable(imm_ctx),
                        NPT_VTBL_ID3D11DeviceContext_Unmap)(imm_ctx, resource,
                                                            subresource);
      return;
   }
   PFN_ID3D12Resource_Unmap unmap12 =
      NPT_COM_VTBL_FUNC(PFN_ID3D12Resource_Unmap, npt_com_vtable(resource),
                        NPT_VTBL_ID3D12Resource_Unmap);
   if (unmap12)
      unmap12(resource, subresource, NULL);
}

/* A discard since the MAP gave the buffer other memory, and the backend may
 * have freed what it had.  A no-overwrite map returns what it has now. */
static bool
npt_sync_map_is_current(void *imm_ctx, const struct npt_sync_map_entry *entry)
{
   if (!entry->renamed_by_map)
      return true;
   PFN_ID3D11DeviceContext_Map map_fn =
      NPT_COM_VTBL_FUNC(PFN_ID3D11DeviceContext_Map, npt_com_vtable(imm_ctx),
                        NPT_VTBL_ID3D11DeviceContext_Map);
   D3D11_MAPPED_SUBRESOURCE now;
   memset(&now, 0, sizeof(now));
   const HRESULT hr = map_fn(imm_ctx, entry->resource, entry->subresource,
                             D3D11_MAP_WRITE_NO_OVERWRITE, 0, &now);
   return !NPT_FAILED(hr) && now.pData == entry->mapped_data;
}

static HRESULT
npt_resource_map_pinned(struct npt_context *ctx,
                        uint64_t context_id, uint64_t resource_id,
                        uint32_t subresource, uint32_t access_flags,
                        uint32_t api_map_flags,
                        struct npt_resource *shmem_res,
                        uint64_t read_range_begin,
                        uint64_t read_range_end,
                        uint64_t byte_size,
                        uint32_t mip_rows, uint32_t mip_depth,
                        uint32_t shmem_offset,
                        uint32_t *out_row_pitch, uint32_t *out_depth_pitch,
                        uint32_t *out_mapped_size,
                        uint32_t *out_external_cookie)
{
   *out_row_pitch = 0;
   *out_depth_pitch = 0;
   *out_mapped_size = 0;
   *out_external_cookie = NPT_EXTERNAL_COOKIE_NONE;

   void *resource = npt_resource_lookup(ctx, resource_id, context_id != 0);
   if (!resource) {
      npt_log("map_resource: NULL resource");
      return NPT_E_INVALIDARG;
   }

   if ((uint64_t)shmem_offset >= shmem_res->size) {
      npt_log("map_resource: shmem_offset %u exceeds shmem size %zu",
              shmem_offset, shmem_res->size);
      return NPT_E_FAIL;
   }

   /* The D3D12 path serves buffers: a texture's mapping has no size the
    * host could learn from its Map. */
   struct npt_subresource_shape shape;
   const bool bounded =
      context_id
         ? npt_d3d11_subresource_shape(resource, subresource, &shape)
         : (npt_d3d12_subresource_shape(resource, subresource, &shape) &&
            shape.buffer);
   if (!bounded) {
      if (npt_resource_log_refusal())
         npt_log("map_resource: resource 0x%" PRIx64 " sub %u has no "
                 "mapping the host can bound, refused", resource_id,
                 subresource);
      return NPT_E_INVALIDARG;
   }

   D3D11_MAPPED_SUBRESOURCE mapped;
   memset(&mapped, 0, sizeof(mapped));
   HRESULT hr;
   uint32_t external_cookie = NPT_EXTERNAL_COOKIE_NONE;
   void *imm_ctx = NULL;

   if (!context_id) {
      D3D12_RANGE read_range;
      const D3D12_RANGE *rr = NULL;
      if (read_range_begin != NPT_MAP_RANGE_NULL) {
         read_range.Begin = (SIZE_T)read_range_begin;
         read_range.End = (SIZE_T)read_range_end;
         rr = &read_range;
      }

      void *pData = NULL;
      PFN_ID3D12Resource_Map map12 =
         NPT_COM_VTBL_FUNC(PFN_ID3D12Resource_Map,
                           npt_com_vtable(resource),
                           NPT_VTBL_ID3D12Resource_Map);
      if (!map12) {
         npt_log("map_resource: no D3D12 Map");
         return NPT_E_FAIL;
      }
      hr = map12(resource, subresource, rr, &pData);
      if (NPT_FAILED(hr))
         return hr;
      if (!pData) {
         npt_log("map_resource: D3D12 Map returned NULL data");
         return NPT_E_FAIL;
      }
      mapped.pData = pData;
   } else {
      imm_ctx = npt_d3d11_map_context(ctx, context_id, resource);
      if (!imm_ctx) {
         npt_log("map_resource: no context to map through");
         return NPT_E_FAIL;
      }

      D3D11_MAP d3d11_map_type = npt_access_flags_to_d3d11_map(access_flags);

      /* May block on GPU sync; the guest's spin on the ring head
       * propagates the stall. */
      PFN_ID3D11DeviceContext_Map map_fn =
         NPT_COM_VTBL_FUNC(PFN_ID3D11DeviceContext_Map,
                           npt_com_vtable(imm_ctx),
                           NPT_VTBL_ID3D11DeviceContext_Map);
      hr = map_fn(imm_ctx, resource, subresource,
                  d3d11_map_type, api_map_flags, &mapped);

      /* A DO_NOT_WAIT Map that finds the resource busy must still make
       * progress: neither backend commits the pending work behind it, so
       * an app that polls (Media Foundation's surface lock does) would see
       * WAS_STILL_DRAWING forever.  Flush, as a native driver does. */
      if (NPT_FAILED(hr) && (api_map_flags & D3D11_MAP_FLAG_DO_NOT_WAIT)) {
         PFN_ID3D11DeviceContext_Flush flush_fn =
            NPT_COM_VTBL_FUNC(PFN_ID3D11DeviceContext_Flush,
                              npt_com_vtable(imm_ctx),
                              NPT_VTBL_ID3D11DeviceContext_Flush);
         flush_fn(imm_ctx);
      }
      if (NPT_FAILED(hr))
         return hr;

      /* A buffer bound to guest shmems may have mapped one of them: the
       * guest then writes it in place, and nothing is copied here or at
       * UNMAP. */
      const struct npt_d3d_library *lib = npt_renderer_get_library();
      uint32_t cookie;
      if (lib && lib->pfn_d3d11_buffer_external_cookie &&
          lib->pfn_d3d11_buffer_external_cookie(resource, mapped.pData,
                                                &cookie) == 0)
         external_cookie = cookie;
   }

   uint64_t mapped_extent;
   if (!mapped.pData || !npt_mapped_extent(&shape, &mapped, &mapped_extent)) {
      npt_resource_backend_unmap(imm_ctx, resource, subresource);
      if (npt_resource_log_refusal())
         npt_log("map_resource: resource 0x%" PRIx64 " sub %u of format %u "
                 "has no mapping the host can bound, refused", resource_id,
                 subresource, shape.format);
      return NPT_E_INVALIDARG;
   }

   /* Memcpy bound for READ (and matching WRITE on the Unmap path):
    *   1. textures: the D3D pitches over the guest's row/slice extent,
    *      every slice but the last at the full DepthPitch (a DepthPitch
    *      below one slice is treated as unpadded);
    *   2. buffers: byte_size;
    *   3. shmem size as fallback.
    * Clamped to what the backend mapped, to byte_size -- the guest's
    * slot -- and to the shmem, so neither the mapping nor a neighbouring
    * slot of the shared map pool is overrun. */
   uint64_t bound;
   if (mip_rows && mip_depth) {
      const uint64_t slice = (uint64_t)mapped.RowPitch * mip_rows;
      const uint64_t strides =
         (mip_depth > 1u && mapped.DepthPitch >= slice)
            ? (uint64_t)mapped.DepthPitch * (mip_depth - 1u)
            : slice * (mip_depth - 1u);
      bound = strides + slice;
   } else {
      bound = byte_size ? byte_size : shmem_res->size - shmem_offset;
   }
   if (byte_size && bound > byte_size)
      bound = byte_size;
   if (bound > mapped_extent)
      bound = mapped_extent;
   if (bound > shmem_res->size - shmem_offset)
      bound = shmem_res->size - shmem_offset;
   if (bound > UINT32_MAX)
      bound = UINT32_MAX;
   const bool external = external_cookie != NPT_EXTERNAL_COOKIE_NONE;
   const uint32_t mapped_size = external ? 0 : (uint32_t)bound;

   if ((access_flags & NPT_MAP_ACCESS_READ) && !external)
      memcpy((uint8_t *)shmem_res->u.data + shmem_offset, mapped.pData,
             mapped_size);

   /* The entry's ref keeps the mapping alive should the guest release the
    * resource, or give its id to another object, before UNMAP. */
   npt_com_add_ref(resource);
   void *stale = NULL;
   mtx_lock(&ctx->sync_maps.mutex);
   struct npt_sync_map_entry *entry =
      npt_sync_map_find(ctx, resource_id, subresource);
   if (entry) {
      /* Double-map of the same subresource: D3D11 disallows it, so
       * this indicates guest state drift; replace the stale entry. */
      npt_log("map_resource: resource 0x%" PRIx64 " sub %u already "
              "mapped, replacing stale entry", resource_id, subresource);
      stale = entry->resource;
   } else {
      entry = npt_sync_map_add(ctx);
   }
   if (entry) {
      *entry = (struct npt_sync_map_entry){
         .resource_id  = resource_id,
         .subresource  = subresource,
         .access_flags = access_flags,
         .resource     = resource,
         .mapped_data  = mapped.pData,
         .mapped_size  = mapped_size,
         .persistent   = !!(access_flags & NPT_MAP_ACCESS_PERSISTENT),
         .external     = external,
         .d3d11        = context_id != 0,
         .renamed_by_map = context_id && shape.buffer &&
                           (access_flags & (NPT_MAP_ACCESS_DISCARD |
                                            NPT_MAP_ACCESS_NO_OVERWRITE)),
      };
   }
   mtx_unlock(&ctx->sync_maps.mutex);
   if (stale)
      npt_com_release(stale);
   if (!entry) {
      npt_log("map_resource: sync map table OOM");
      npt_resource_backend_unmap(imm_ctx, resource, subresource);
      npt_com_release(resource);
      return NPT_E_OUTOFMEMORY;
   }

   *out_row_pitch = mapped.RowPitch;
   *out_depth_pitch = mapped.DepthPitch;
   *out_mapped_size = mapped_size;
   *out_external_cookie = external_cookie;
   return hr;
}

static HRESULT
npt_resource_unmap_pinned(struct npt_context *ctx,
                          uint64_t context_id, uint64_t resource_id,
                          uint32_t subresource,
                          struct npt_resource *shmem_res,
                          uint32_t shmem_offset, uint64_t byte_size,
                          uint32_t access_flags,
                          uint64_t written_range_begin,
                          uint64_t written_range_end)
{
   /* Bounds check the slot window. */
   if (shmem_offset > shmem_res->size ||
       byte_size > shmem_res->size - shmem_offset) {
      npt_log("unmap_resource: slot window [%u, %u+%" PRIu64 ") "
              "exceeds shmem size %zu",
              shmem_offset, shmem_offset, byte_size,
              shmem_res->size);
      return NPT_E_FAIL;
   }
   const uint8_t *slot_src =
      (const uint8_t *)shmem_res->u.data + shmem_offset;
   const uint64_t slot_room = shmem_res->size - shmem_offset;

   if (access_flags) {
      /* Rename-ring path: no prior MAP_RESOURCE; replay the full
       * Map + memcpy + Unmap cycle here. */
      if (!context_id) {
         npt_log("unmap_resource: access_flags path requires context_id");
         return NPT_E_FAIL;
      }
      void *resource = npt_resource_lookup(ctx, resource_id, true);
      if (!resource) {
         npt_log("unmap_resource: NULL resource");
         return NPT_E_INVALIDARG;
      }
      struct npt_subresource_shape shape;
      if (!npt_d3d11_subresource_shape(resource, subresource, &shape)) {
         npt_log("unmap_resource: resource 0x%" PRIx64 " has no "
                 "subresource %u", resource_id, subresource);
         return NPT_E_INVALIDARG;
      }

      void *imm_ctx = npt_d3d11_map_context(ctx, context_id, resource);
      if (!imm_ctx) {
         npt_log("unmap_resource: no context to map through");
         return NPT_E_FAIL;
      }

      D3D11_MAP d3d11_map_type =
         npt_access_flags_to_d3d11_map(access_flags);

      PFN_ID3D11DeviceContext_Map map_fn =
         NPT_COM_VTBL_FUNC(PFN_ID3D11DeviceContext_Map,
                           npt_com_vtable(imm_ctx),
                           NPT_VTBL_ID3D11DeviceContext_Map);

      D3D11_MAPPED_SUBRESOURCE mapped;
      memset(&mapped, 0, sizeof(mapped));
      HRESULT hr = map_fn(imm_ctx, resource, subresource,
                          d3d11_map_type, 0, &mapped);
      if (NPT_FAILED(hr)) {
         npt_log("unmap_resource: rename-ring Map failed 0x%08x", hr);
         return NPT_E_FAIL;
      }

      uint64_t mapped_extent = 0;
      if ((access_flags & NPT_MAP_ACCESS_WRITE) && mapped.pData &&
          npt_mapped_extent(&shape, &mapped, &mapped_extent)) {
         uint64_t bound = byte_size;
         if (bound > slot_room)
            bound = slot_room;
         if (bound > mapped_extent)
            bound = mapped_extent;
         memcpy(mapped.pData, slot_src, (size_t)bound);
      }

      npt_resource_backend_unmap(imm_ctx, resource, subresource);
      return NPT_S_OK;
   }

   /* Paired with a prior MAP_RESOURCE. */
   struct npt_sync_map_entry entry;
   if (!npt_sync_map_take(ctx, resource_id, subresource, &entry))
      return NPT_E_FAIL;

   void *resource = npt_context_lookup_object(ctx, NULL, resource_id,
                                              NPT_OBJECT_TYPE_IUNKNOWN);
   if (resource != entry.resource || entry.d3d11 != (context_id != 0)) {
      /* Released since the MAP, the id now names another object, or the
       * UNMAP names the other API family: the mapping ends with the
       * entry's ref, and nothing is copied. */
      npt_log("unmap_resource: resource 0x%" PRIx64 " sub %u is no longer "
              "the object mapped, dropped", resource_id, subresource);
      npt_com_release(entry.resource);
      return NPT_E_FAIL;
   }

   void *imm_ctx = NULL;
   if (context_id) {
      imm_ctx = npt_d3d11_map_context(ctx, context_id, resource);
      if (!imm_ctx) {
         npt_log("unmap_resource: no context to unmap through");
         npt_com_release(entry.resource);
         return NPT_E_FAIL;
      }
   }

   if ((entry.access_flags & NPT_MAP_ACCESS_WRITE) && !entry.external &&
       npt_sync_map_is_current(imm_ctx, &entry)) {
      /* MIN(guest byte_size, recorded mapped_size) so we don't
       * overrun the D3D region with stale/padded SHM bytes.  0 means
       * "use the full mapped_size". */
      uint64_t bound = byte_size ? byte_size : entry.mapped_size;
      if (bound > entry.mapped_size)
         bound = entry.mapped_size;
      if (bound > slot_room)
         bound = slot_room;
      memcpy(entry.mapped_data, slot_src, (size_t)bound);
   }

   if (!context_id) {
      D3D12_RANGE written_range;
      const D3D12_RANGE *wr = NULL;
      if (written_range_begin != NPT_MAP_RANGE_NULL) {
         written_range.Begin = (SIZE_T)written_range_begin;
         written_range.End = (SIZE_T)written_range_end;
         wr = &written_range;
      }
      PFN_ID3D12Resource_Unmap unmap12 =
         NPT_COM_VTBL_FUNC(PFN_ID3D12Resource_Unmap,
                           npt_com_vtable(resource),
                           NPT_VTBL_ID3D12Resource_Unmap);
      if (unmap12)
         unmap12(resource, subresource, wr);
      npt_com_release(entry.resource);
      return unmap12 ? NPT_S_OK : NPT_E_FAIL;
   }

   npt_resource_backend_unmap(imm_ctx, resource, subresource);
   npt_com_release(entry.resource);
   return NPT_S_OK;
}

/* MAP/UNMAP copy through the guest's shmem for the whole call, outside
 * resource_mutex, so the shmem resource is pinned around it. */
HRESULT
npt_resource_map(struct npt_context *ctx,
                 uint64_t context_id, uint64_t resource_id,
                 uint32_t subresource, uint32_t access_flags,
                 uint32_t api_map_flags, uint32_t shmem_res_id,
                 uint64_t read_range_begin,
                 uint64_t read_range_end,
                 uint64_t byte_size,
                 uint32_t mip_rows, uint32_t mip_depth,
                 uint32_t shmem_offset,
                 uint32_t *out_row_pitch, uint32_t *out_depth_pitch,
                 uint32_t *out_mapped_size, uint32_t *out_external_cookie)
{
   *out_row_pitch = 0;
   *out_depth_pitch = 0;
   *out_mapped_size = 0;
   *out_external_cookie = NPT_EXTERNAL_COOKIE_NONE;

   struct npt_resource *shmem_res =
      npt_context_pin_shm_resource(ctx, shmem_res_id);
   if (!shmem_res) {
      npt_log("map_resource: invalid SHM resource %u", shmem_res_id);
      return NPT_E_FAIL;
   }
   const HRESULT hr = npt_resource_map_pinned(
      ctx, context_id, resource_id, subresource, access_flags,
      api_map_flags, shmem_res, read_range_begin, read_range_end,
      byte_size, mip_rows, mip_depth, shmem_offset,
      out_row_pitch, out_depth_pitch, out_mapped_size,
      out_external_cookie);
   npt_context_unpin_resource(ctx, shmem_res);
   return hr;
}

HRESULT
npt_resource_bind_d3d11_buffer_shmem(struct npt_context *ctx,
                                     uint64_t buffer_id,
                                     uint32_t shmem_res_id,
                                     uint64_t byte_size,
                                     uint32_t cookie, uint32_t reserved)
{
   const struct npt_d3d_library *lib = npt_renderer_get_library();
   if (!lib || !lib->pfn_d3d11_buffer_bind_external_fd)
      return NPT_E_NOTIMPL;
   if (!byte_size || cookie == NPT_EXTERNAL_COOKIE_NONE || reserved)
      return NPT_E_INVALIDARG;

   void *buffer = npt_context_lookup_object(ctx, NULL, buffer_id,
                                            NPT_OBJECT_TYPE_ID3D11BUFFER);
   if (!buffer) {
      npt_log("bind_d3d11_buffer_shmem: NULL buffer");
      return NPT_E_INVALIDARG;
   }

   /* The backend dups the fd and maps it itself, so the pin only has to
    * cover the call. */
   struct npt_resource *shmem =
      npt_context_pin_shm_resource(ctx, shmem_res_id);
   if (!shmem) {
      npt_log("bind_d3d11_buffer_shmem: invalid SHM resource %u",
              shmem_res_id);
      return NPT_E_INVALIDARG;
   }
   HRESULT hr;
   if (shmem->u.fd < 0 || byte_size > shmem->size) {
      npt_log("bind_d3d11_buffer_shmem: res %u (fd %d, %zu bytes) cannot "
              "back %" PRIu64 " bytes", shmem_res_id, shmem->u.fd,
              shmem->size, byte_size);
      hr = NPT_E_INVALIDARG;
   } else {
      /* The backend keeps the memory past the resource. */
      shmem->recyclable = false;
#ifdef __linux__
      /* dxvk imports a dmabuf: the blob's own, or a udmabuf of its
       * memfd. */
      const int fd = npt_hostmem_blob_dmabuf(shmem, 0, shmem->size,
                                             "bind_d3d11_buffer_shmem");
#else
      const int fd = shmem->u.fd;
#endif
      if (fd < 0) {
         hr = NPT_E_FAIL;
      } else {
         hr = (HRESULT)lib->pfn_d3d11_buffer_bind_external_fd(
            buffer, fd, shmem->size, cookie);
#ifdef __linux__
         close(fd);
#endif
      }
   }
   npt_context_unpin_resource(ctx, shmem);
   return hr;
}

HRESULT
npt_resource_unmap(struct npt_context *ctx,
                   uint64_t context_id, uint64_t resource_id,
                   uint32_t subresource, uint32_t shmem_res_id,
                   uint32_t shmem_offset, uint64_t byte_size,
                   uint32_t access_flags,
                   uint64_t written_range_begin,
                   uint64_t written_range_end)
{
   struct npt_resource *shmem_res =
      npt_context_pin_shm_resource(ctx, shmem_res_id);
   if (!shmem_res) {
      npt_log("unmap_resource: invalid SHM resource %u", shmem_res_id);
      return NPT_E_FAIL;
   }
   const HRESULT hr = npt_resource_unmap_pinned(
      ctx, context_id, resource_id, subresource, shmem_res, shmem_offset,
      byte_size, access_flags, written_range_begin, written_range_end);
   npt_context_unpin_resource(ctx, shmem_res);
   return hr;
}
