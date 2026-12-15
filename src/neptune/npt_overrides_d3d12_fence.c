/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * D3D12 fence dispatch overrides.  Both Signal entry points feed the
 * feedback substrate so the guest can read a fence's value out of a
 * shared slot instead of over the wire: ID3D12CommandQueue::Signal is
 * the GPU-timeline advance, ID3D12Fence::Signal the CPU-side one.
 */

#include "npt_com.h"
#include "npt_context.h"
#include "npt_event.h"
#include "npt_feedback.h"
#include "npt_overrides.h"
#include "npt_profile.h"

#include "neptune-protocol/npt_protocol_host_dispatch_types.h"
#include "neptune-protocol/npt_protocol_host_id3d12commandqueue.h"
#include "neptune-protocol/npt_protocol_host_id3d12fence.h"

/* ---- GATE_WAIT bridge ---------------------------------------------------- */

void
npt_d3d12_gate_addref(void *fence)
{
   npt_com_add_ref(fence);
}

void
npt_d3d12_gate_release(void *fence)
{
   npt_com_release(fence);
}

bool
npt_d3d12_gate_seoc(void *fence, uint64_t value, void *signal_handle)
{
   /* signal_handle follows the same convention as the event-proxy path:
    * whatever npt_event's event_fd_signal_handle produces for this
    * platform. */
   PFN_ID3D12Fence_SetEventOnCompletion seoc = NPT_COM_VTBL_FUNC(
      PFN_ID3D12Fence_SetEventOnCompletion, npt_com_vtable(fence),
      NPT_VTBL_ID3D12Fence_SetEventOnCompletion);
   return NPT_SUCCEEDED(seoc(fence, value, (HANDLE)signal_handle));
}

bool
npt_d3d12_gate_reached(void *fence, uint64_t value)
{
   PFN_ID3D12Fence_GetCompletedValue get = NPT_COM_VTBL_FUNC(
      PFN_ID3D12Fence_GetCompletedValue, npt_com_vtable(fence),
      NPT_VTBL_ID3D12Fence_GetCompletedValue);
   return get(fence) >= value;
}

static HRESULT
npt_override_ID3D12CommandQueue_Signal(
   struct npt_dispatch_context *dctx,
   struct npt_command_ID3D12CommandQueue_Signal *args,
   PFN_ID3D12CommandQueue_Signal original)
{
   args->ret = original(args->_self, args->pFence, args->Value);

   if (NPT_SUCCEEDED(args->ret) && args->pFence) {
      npt_feedback_fence_mark_signal(npt_context_from_dispatch(dctx),
                                     args->pFence, args->Value);
   }
   return args->ret;
}

/* Polls `fence` in the command, backing off to a quarter of a millisecond.
 * The caller has a ref. */
static HRESULT
npt_d3d12_fence_wait(struct npt_context *ctx, void *fence, uint64_t value)
{
   const uint64_t since = npt_profile_now_ns();
   long nap_ns = 10 * 1000;
   while (!npt_d3d12_gate_reached(fence, value)) {
      if (npt_context_wait_abandoned(ctx, npt_profile_now_ns() - since))
         return NPT_E_FAIL;
      const struct timespec nap = { .tv_nsec = nap_ns };
      thrd_sleep(&nap, NULL);
      nap_ns = MIN2(nap_ns * 2, 250 * 1000);
   }
   return NPT_S_OK;
}

/* No event means the call returns once the fence reaches the value.  The
 * host library would wait for that without end, and with it whatever joins
 * the ring. */
static HRESULT
npt_override_ID3D12Fence_SetEventOnCompletion(
   struct npt_dispatch_context *dctx,
   struct npt_command_ID3D12Fence_SetEventOnCompletion *args,
   PFN_ID3D12Fence_SetEventOnCompletion original)
{
   if (args->hEvent)
      return args->ret = original(args->_self, args->Value, args->hEvent);
   struct npt_context *ctx = npt_context_from_dispatch(dctx);
   void *fence = args->_self;
   npt_com_add_ref(fence);
   const bool quiet = npt_context_begin_quiet();
   args->ret = npt_d3d12_fence_wait(ctx, fence, args->Value);
   npt_context_end_quiet(ctx, quiet);
   npt_com_release(fence);
   return args->ret;
}

static HRESULT
npt_override_ID3D12Fence_Signal(
   struct npt_dispatch_context *dctx,
   struct npt_command_ID3D12Fence_Signal *args,
   PFN_ID3D12Fence_Signal original)
{
   args->ret = original(args->_self, args->Value);

   if (NPT_SUCCEEDED(args->ret)) {
      npt_feedback_fence_mark_signal(npt_context_from_dispatch(dctx),
                                     args->_self, args->Value);
   }
   return args->ret;
}

struct npt_dispatch_id3d12commandqueue_overrides
npt_id3d12commandqueue_overrides = {
   .Signal = npt_override_ID3D12CommandQueue_Signal,
   .ExecuteCommandLists = npt_override_ID3D12CommandQueue_ExecuteCommandLists,
};

struct npt_dispatch_id3d12fence_overrides npt_id3d12fence_overrides = {
   .SetEventOnCompletion = npt_override_ID3D12Fence_SetEventOnCompletion,
   .Signal = npt_override_ID3D12Fence_Signal,
};
