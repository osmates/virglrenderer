/*
 * Copyright 2026 Ngo Quoc Dat
 * SPDX-License-Identifier: MIT
 *
 * A resource is mapped by MAP_RESOURCE and UNMAP_RESOURCE only: they bound
 * the mapping and copy it through guest memory.
 */

#include "npt_overrides.h"

#include "neptune-protocol/npt_protocol_host_id3d11devicecontext.h"
#include "neptune-protocol/npt_protocol_host_id3d12resource.h"
#include "neptune-protocol/npt_protocol_host_idxgisurface.h"

HRESULT
npt_override_ID3D11DeviceContext_Map(
   UNUSED struct npt_dispatch_context *ctx,
   UNUSED struct npt_command_ID3D11DeviceContext_Map *args,
   UNUSED PFN_ID3D11DeviceContext_Map original)
{
   return NPT_E_NOTIMPL;
}

void
npt_override_ID3D11DeviceContext_Unmap(
   UNUSED struct npt_dispatch_context *ctx,
   UNUSED struct npt_command_ID3D11DeviceContext_Unmap *args,
   UNUSED PFN_ID3D11DeviceContext_Unmap original)
{
}

static HRESULT
reject_ID3D12Resource_Map(UNUSED struct npt_dispatch_context *ctx,
                          UNUSED struct npt_command_ID3D12Resource_Map *args,
                          UNUSED PFN_ID3D12Resource_Map original)
{
   return NPT_E_NOTIMPL;
}

static void
reject_ID3D12Resource_Unmap(
   UNUSED struct npt_dispatch_context *ctx,
   UNUSED struct npt_command_ID3D12Resource_Unmap *args,
   UNUSED PFN_ID3D12Resource_Unmap original)
{
}

struct npt_dispatch_id3d12resource_overrides npt_id3d12resource_overrides = {
   .Map = reject_ID3D12Resource_Map,
   .Unmap = reject_ID3D12Resource_Unmap,
};

static HRESULT
reject_IDXGISurface_Unmap(UNUSED struct npt_dispatch_context *ctx,
                          UNUSED struct npt_command_IDXGISurface_Unmap *args,
                          UNUSED PFN_IDXGISurface_Unmap original)
{
   return NPT_E_NOTIMPL;
}

struct npt_dispatch_idxgisurface_overrides npt_idxgisurface_overrides = {
   .Unmap = reject_IDXGISurface_Unmap,
};
