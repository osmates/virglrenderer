/*
 * Copyright 2026 Ngo Quoc Dat
 * SPDX-License-Identifier: MIT
 *
 * ID3D11Multithread::Enter takes the device's lock that every immediate
 * context call takes, and keeps it past the command.  Enter here also
 * keeps the immediate context's object lock until the same ring's Leave,
 * so another ring's context call waits for the Leave holding nothing,
 * where it would otherwise wait inside the host library holding the
 * context lock the entering ring needs next (npt_serial.h).
 */

#include "npt_com.h"
#include "npt_context.h"
#include "npt_overrides.h"

#include "neptune-protocol/npt_protocol_host_dispatch_types.h"
#include "neptune-protocol/npt_protocol_host_id3d11device.h"
#include "neptune-protocol/npt_protocol_host_id3d11multithread.h"

/* The immediate context behind an ID3D11Multithread got from the context
 * or from the device, with a ref. */
static void *
npt_multithread_context(void *multithread)
{
   void *dc = NULL;
   if (NPT_SUCCEEDED(npt_com_query_interface(
          multithread, &NPT_IID_ID3D11DeviceContext, &dc)) && dc)
      return dc;
   void *device = NULL;
   if (NPT_FAILED(npt_com_query_interface(multithread, &NPT_IID_ID3D11Device,
                                          &device)) || !device)
      return NULL;
   NPT_COM_VTBL_FUNC(PFN_ID3D11Device_GetImmediateContext,
                     npt_com_vtable(device),
                     NPT_VTBL_ID3D11Device_GetImmediateContext)(
      device, (ID3D11DeviceContext **)&dc);
   npt_com_release(device);
   return dc;
}

static void
npt_override_ID3D11Multithread_Enter(
   struct npt_dispatch_context *dctx,
   struct npt_command_ID3D11Multithread_Enter *args,
   PFN_ID3D11Multithread_Enter original)
{
   void *dc = npt_multithread_context(args->_self);
   const bool entered =
      dc && npt_context_enter_object(npt_context_from_dispatch(dctx), dc);
   if (dc)
      npt_com_release(dc);
   if (!entered) {
      npt_log("ID3D11Multithread::Enter refused: no context to hold, or "
              "this ring holds too many");
      return;
   }
   original(args->_self);
}

static void
npt_override_ID3D11Multithread_Leave(
   struct npt_dispatch_context *dctx,
   struct npt_command_ID3D11Multithread_Leave *args,
   PFN_ID3D11Multithread_Leave original)
{
   struct npt_context *ctx = npt_context_from_dispatch(dctx);
   void *dc = npt_multithread_context(args->_self);
   if (dc && npt_context_entered(ctx, dc)) {
      original(args->_self);
      npt_context_leave_object(ctx, dc);
   } else {
      npt_log("ID3D11Multithread::Leave without this ring's Enter, refused");
   }
   if (dc)
      npt_com_release(dc);
}

struct npt_dispatch_id3d11multithread_overrides
npt_id3d11multithread_overrides = {
   .Enter = npt_override_ID3D11Multithread_Enter,
   .Leave = npt_override_ID3D11Multithread_Leave,
};
