/*
 * Copyright 2026 Ngo Quoc Dat
 * SPDX-License-Identifier: MIT
 *
 * Command lists and the allocators they record into, across rings.  The
 * dispatch holds a list's lock and its allocator's for every list method
 * (npt_serial.h); these hold the other lists and allocators a call reaches,
 * and keep the list-to-allocator binding the dispatch reads.
 */

#include "npt_com.h"
#include "npt_context.h"
#include "npt_overrides.h"
#include "npt_serial.h"

#include "neptune-protocol/npt_protocol_host_dispatch_types.h"
#include "neptune-protocol/npt_protocol_host_id3d12commandqueue.h"
#include "neptune-protocol/npt_protocol_host_id3d12device.h"
#include "neptune-protocol/npt_protocol_host_id3d12graphicscommandlist.h"

static void
npt_hold_list(struct npt_context *ctx, void *list)
{
   struct npt_lockset *set = npt_context_lockset();
   if (set && list)
      npt_lockset_add_list(set, npt_context_object_lock(ctx, list, false));
}

static void
npt_hold(struct npt_context *ctx, void *obj)
{
   struct npt_lockset *set = npt_context_lockset();
   if (set && obj)
      npt_lockset_add(set, npt_context_object_lock(ctx, obj, false));
}

static void
npt_bind(struct npt_context *ctx, struct npt_object_lock *list, void *allocator)
{
   if (!list)
      return;
   struct npt_object_lock *old = npt_object_lock_bind(
      list, allocator ? npt_context_object_lock(ctx, allocator, false) : NULL);
   npt_context_unref_lock(ctx, old);
}

/* The queue walks every list it executes, in the allocator it recorded
 * into. */
void
npt_override_ID3D12CommandQueue_ExecuteCommandLists(
   struct npt_dispatch_context *dctx,
   struct npt_command_ID3D12CommandQueue_ExecuteCommandLists *args,
   PFN_ID3D12CommandQueue_ExecuteCommandLists original)
{
   struct npt_context *ctx = npt_context_from_dispatch(dctx);
   for (UINT i = 0; i < args->NumCommandLists && args->ppCommandLists; i++)
      npt_hold_list(ctx, args->ppCommandLists[i]);
   original(args->_self, args->NumCommandLists, args->ppCommandLists);
}

static HRESULT
npt_override_ID3D12GraphicsCommandList_Reset(
   struct npt_dispatch_context *dctx,
   struct npt_command_ID3D12GraphicsCommandList_Reset *args,
   PFN_ID3D12GraphicsCommandList_Reset original)
{
   struct npt_context *ctx = npt_context_from_dispatch(dctx);
   npt_hold(ctx, args->pAllocator);
   args->ret = original(args->_self, args->pAllocator, args->pInitialState);
   if (NPT_SUCCEEDED(args->ret))
      npt_bind(ctx, npt_context_object_lock(ctx, args->_self, false),
               args->pAllocator);
   return args->ret;
}

static void
npt_override_ID3D12GraphicsCommandList_ExecuteBundle(
   struct npt_dispatch_context *dctx,
   struct npt_command_ID3D12GraphicsCommandList_ExecuteBundle *args,
   PFN_ID3D12GraphicsCommandList_ExecuteBundle original)
{
   npt_hold_list(npt_context_from_dispatch(dctx), args->pCommandList);
   original(args->_self, args->pCommandList);
}

/* The list starts out recording into pCommandAllocator.  It has no id yet,
 * so its lock is made ahead of the identity it registers as. */
HRESULT
npt_override_ID3D12Device_CreateCommandList(
   struct npt_dispatch_context *dctx,
   struct npt_command_ID3D12Device_CreateCommandList *args,
   PFN_ID3D12Device_CreateCommandList original)
{
   struct npt_context *ctx = npt_context_from_dispatch(dctx);
   npt_hold(ctx, args->pCommandAllocator);
   args->ret = original(args->_self, args->nodeMask, args->type,
                        args->pCommandAllocator, args->pInitialState,
                        args->riid, args->ppCommandList);
   if (NPT_SUCCEEDED(args->ret) && args->ppCommandList && *args->ppCommandList)
      npt_bind(ctx, npt_context_object_lock(ctx, *args->ppCommandList, true),
               args->pCommandAllocator);
   return args->ret;
}

struct npt_dispatch_id3d12graphicscommandlist_overrides
npt_id3d12graphicscommandlist_overrides = {
   .Reset = npt_override_ID3D12GraphicsCommandList_Reset,
   .ExecuteBundle = npt_override_ID3D12GraphicsCommandList_ExecuteBundle,
};
