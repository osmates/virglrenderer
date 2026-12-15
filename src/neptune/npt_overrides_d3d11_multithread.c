/*
 * Copyright 2026 Ngo Quoc Dat
 * SPDX-License-Identifier: MIT
 *
 * ID3D11Multithread::Enter and Leave.  Every call on a device's immediate
 * context takes that context's lock here, so an Enter is served by keeping
 * the context from the other rings (npt_serial.h) and the host library's
 * own device lock is left alone: it belongs to a thread, and a ring that
 * ended inside Enter would never give it back.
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

/* Does nothing while the device is not multithread protected, as D3D11
 * has it. */
static void
npt_override_ID3D11Multithread_Enter(
   struct npt_dispatch_context *dctx,
   struct npt_command_ID3D11Multithread_Enter *args,
   UNUSED PFN_ID3D11Multithread_Enter original)
{
   if (!NPT_COM_VTBL_FUNC(PFN_ID3D11Multithread_GetMultithreadProtected,
                          npt_com_vtable(args->_self),
                          NPT_VTBL_ID3D11Multithread_GetMultithreadProtected)(
          args->_self))
      return;
   void *dc = npt_multithread_context(args->_self);
   if (!dc ||
       !npt_context_enter_object(npt_context_from_dispatch(dctx), dc))
      npt_log("ID3D11Multithread::Enter refused: no context to keep, this "
              "ring keeps too many, or another never left");
   if (dc)
      npt_com_release(dc);
}

static void
npt_override_ID3D11Multithread_Leave(
   struct npt_dispatch_context *dctx,
   struct npt_command_ID3D11Multithread_Leave *args,
   UNUSED PFN_ID3D11Multithread_Leave original)
{
   void *dc = npt_multithread_context(args->_self);
   if (!dc)
      return;
   npt_context_leave_object(npt_context_from_dispatch(dctx), dc);
   npt_com_release(dc);
}

struct npt_dispatch_id3d11multithread_overrides
npt_id3d11multithread_overrides = {
   .Enter = npt_override_ID3D11Multithread_Enter,
   .Leave = npt_override_ID3D11Multithread_Leave,
};
