/*
 * Copyright 2026 Ngo Quoc Dat
 * SPDX-License-Identifier: MIT
 *
 * Command lists and the allocators they record into, across rings.  The
 * dispatch holds a list's lock and its allocator's for every list method
 * (npt_serial.h); these hold the other lists and allocators a call reaches,
 * and keep what the dispatch reads of a list: the allocator it is bound to,
 * and whether it is recording.
 */

#include "npt_com.h"
#include "npt_context.h"
#include "npt_overrides.h"
#include "npt_serial.h"

#include "neptune-protocol/npt_protocol_host_dispatch_types.h"
#include "neptune-protocol/npt_protocol_host_id3d12commandqueue.h"
#include "neptune-protocol/npt_protocol_host_id3d12device.h"
#include "neptune-protocol/npt_protocol_host_id3d12graphicscommandlist.h"

/* Holds a list or allocator a call reaches.  False when it has no lock:
 * the call must not run. */
static bool
npt_hold(struct npt_context *ctx, void *obj, bool list)
{
   struct npt_lockset *set = npt_context_lockset();
   if (!set || !obj)
      return true;
   struct npt_object_lock *lock = npt_context_object_lock(ctx, obj, false);
   if (lock && (list ? npt_lockset_add_list(set, lock)
                     : npt_lockset_add(set, lock)))
      return true;
   npt_log("object lock: none for %s %p, its call is refused",
           list ? "command list" : "allocator", obj);
   return false;
}

/* Points a list, held or not published yet, at the allocator a call made
 * it record into, which the call holds. */
static void
npt_start_recording(struct npt_context *ctx, struct npt_object_lock *list,
                    void *allocator)
{
   struct npt_object_lock *old = npt_object_lock_bind(
      list, npt_context_object_lock(ctx, allocator, false));
   list->recording = true;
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
   for (UINT i = 0; i < args->NumCommandLists && args->ppCommandLists; i++) {
      if (!args->ppCommandLists[i] ||
          !npt_hold(ctx, args->ppCommandLists[i], true))
         return;
   }
   original(args->_self, args->NumCommandLists, args->ppCommandLists);
}

static HRESULT
npt_override_ID3D12GraphicsCommandList_Close(
   struct npt_dispatch_context *dctx,
   struct npt_command_ID3D12GraphicsCommandList_Close *args,
   PFN_ID3D12GraphicsCommandList_Close original)
{
   struct npt_object_lock *list = npt_context_object_lock(
      npt_context_from_dispatch(dctx), args->_self, false);
   list->recording = false;
   return args->ret = original(args->_self);
}

/* A Reset that fails leaves the list as it was. */
static HRESULT
npt_override_ID3D12GraphicsCommandList_Reset(
   struct npt_dispatch_context *dctx,
   struct npt_command_ID3D12GraphicsCommandList_Reset *args,
   PFN_ID3D12GraphicsCommandList_Reset original)
{
   struct npt_context *ctx = npt_context_from_dispatch(dctx);
   if (!args->pAllocator || !npt_hold(ctx, args->pAllocator, false))
      return args->ret = NPT_E_INVALIDARG;
   args->ret = original(args->_self, args->pAllocator, args->pInitialState);
   if (NPT_SUCCEEDED(args->ret))
      npt_start_recording(ctx,
                          npt_context_object_lock(ctx, args->_self, false),
                          args->pAllocator);
   return args->ret;
}

/* Another ring may have closed the list while the bundle was waited for. */
static void
npt_override_ID3D12GraphicsCommandList_ExecuteBundle(
   struct npt_dispatch_context *dctx,
   struct npt_command_ID3D12GraphicsCommandList_ExecuteBundle *args,
   PFN_ID3D12GraphicsCommandList_ExecuteBundle original)
{
   struct npt_context *ctx = npt_context_from_dispatch(dctx);
   if (npt_hold(ctx, args->pCommandList, true) &&
       npt_context_object_lock(ctx, args->_self, false)->recording)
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
   if (!args->pCommandAllocator ||
       !npt_hold(ctx, args->pCommandAllocator, false))
      return args->ret = NPT_E_INVALIDARG;
   args->ret = original(args->_self, args->nodeMask, args->type,
                        args->pCommandAllocator, args->pInitialState,
                        args->riid, args->ppCommandList);
   if (NPT_FAILED(args->ret) || !args->ppCommandList || !*args->ppCommandList)
      return args->ret;
   struct npt_object_lock *list =
      npt_context_object_lock(ctx, *args->ppCommandList, true);
   if (!list) {
      npt_com_release(*args->ppCommandList);
      *args->ppCommandList = NULL;
      return args->ret = NPT_E_OUTOFMEMORY;
   }
   npt_start_recording(ctx, list, args->pCommandAllocator);
   return args->ret;
}

struct npt_dispatch_id3d12graphicscommandlist_overrides
npt_id3d12graphicscommandlist_overrides = {
   .Close = npt_override_ID3D12GraphicsCommandList_Close,
   .Reset = npt_override_ID3D12GraphicsCommandList_Reset,
   .ExecuteBundle = npt_override_ID3D12GraphicsCommandList_ExecuteBundle,
};
