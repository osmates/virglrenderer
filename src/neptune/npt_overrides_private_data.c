/*
 * Copyright 2026 Ngo Quoc Dat
 * SPDX-License-Identifier: MIT
 *
 * SetPrivateDataInterface is refused on every interface that has it: the
 * host library keeps the interface as a pointer, and GetPrivateData, whose
 * reply is plain bytes, would hand the guest that host address with a ref
 * it can never drop.
 */

#include "npt_overrides.h"

#include "neptune-protocol/npt_protocol_host_id3d11device.h"
#include "neptune-protocol/npt_protocol_host_id3d11devicechild.h"
#include "neptune-protocol/npt_protocol_host_id3d11videodevice.h"
#include "neptune-protocol/npt_protocol_host_id3d12object.h"
#include "neptune-protocol/npt_protocol_host_idxgiobject.h"

static HRESULT
reject_IDXGIObject_SetPrivateDataInterface(
   UNUSED struct npt_dispatch_context *ctx,
   struct npt_command_IDXGIObject_SetPrivateDataInterface *args,
   UNUSED PFN_IDXGIObject_SetPrivateDataInterface original)
{
   return args->ret = NPT_E_NOTIMPL;
}

static HRESULT
reject_ID3D11DeviceChild_SetPrivateDataInterface(
   UNUSED struct npt_dispatch_context *ctx,
   struct npt_command_ID3D11DeviceChild_SetPrivateDataInterface *args,
   UNUSED PFN_ID3D11DeviceChild_SetPrivateDataInterface original)
{
   return args->ret = NPT_E_NOTIMPL;
}

static HRESULT
reject_ID3D11VideoDevice_SetPrivateDataInterface(
   UNUSED struct npt_dispatch_context *ctx,
   struct npt_command_ID3D11VideoDevice_SetPrivateDataInterface *args,
   UNUSED PFN_ID3D11VideoDevice_SetPrivateDataInterface original)
{
   return args->ret = NPT_E_NOTIMPL;
}

static HRESULT
reject_ID3D12Object_SetPrivateDataInterface(
   UNUSED struct npt_dispatch_context *ctx,
   struct npt_command_ID3D12Object_SetPrivateDataInterface *args,
   UNUSED PFN_ID3D12Object_SetPrivateDataInterface original)
{
   return args->ret = NPT_E_NOTIMPL;
}

HRESULT
npt_override_ID3D11Device_SetPrivateDataInterface(
   UNUSED struct npt_dispatch_context *ctx,
   struct npt_command_ID3D11Device_SetPrivateDataInterface *args,
   UNUSED PFN_ID3D11Device_SetPrivateDataInterface original)
{
   return args->ret = NPT_E_NOTIMPL;
}

struct npt_dispatch_idxgiobject_overrides npt_idxgiobject_overrides = {
   .SetPrivateDataInterface = reject_IDXGIObject_SetPrivateDataInterface,
};

struct npt_dispatch_id3d11devicechild_overrides
npt_id3d11devicechild_overrides = {
   .SetPrivateDataInterface =
      reject_ID3D11DeviceChild_SetPrivateDataInterface,
};

struct npt_dispatch_id3d11videodevice_overrides
npt_id3d11videodevice_overrides = {
   .SetPrivateDataInterface =
      reject_ID3D11VideoDevice_SetPrivateDataInterface,
};

struct npt_dispatch_id3d12object_overrides npt_id3d12object_overrides = {
   .SetPrivateDataInterface = reject_ID3D12Object_SetPrivateDataInterface,
};
