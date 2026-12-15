/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 */

#ifndef NPT_OVERRIDES_H
#define NPT_OVERRIDES_H

#include "neptune-protocol/npt_protocol_host_dispatch_types.h"

/* Non-const because struct npt_dispatch_context expects non-const
 * pointers.  Initialised once at startup, read-only thereafter. */
extern struct npt_dispatch_toplevel_overrides npt_toplevel_overrides;

/* Shared-HANDLE rejection.  Each table sets only the shared-HANDLE
 * methods; default dispatch handles the rest. */
extern struct npt_dispatch_idxgiresource_overrides npt_idxgiresource_overrides;
extern struct npt_dispatch_idxgiresource1_overrides npt_idxgiresource1_overrides;
extern struct npt_dispatch_id3d11device_overrides npt_id3d11device_overrides;
extern struct npt_dispatch_id3d11device1_overrides npt_id3d11device1_overrides;
extern struct npt_dispatch_id3d11device5_overrides npt_id3d11device5_overrides;
extern struct npt_dispatch_id3d11fence_overrides npt_id3d11fence_overrides;

/* SetPrivateDataInterface refusals (npt_overrides_private_data.c). */
extern struct npt_dispatch_idxgiobject_overrides npt_idxgiobject_overrides;
extern struct npt_dispatch_id3d11devicechild_overrides
   npt_id3d11devicechild_overrides;
extern struct npt_dispatch_id3d11videodevice_overrides
   npt_id3d11videodevice_overrides;
extern struct npt_dispatch_id3d12object_overrides npt_id3d12object_overrides;
HRESULT
npt_override_ID3D11Device_SetPrivateDataInterface(
   struct npt_dispatch_context *ctx,
   struct npt_command_ID3D11Device_SetPrivateDataInterface *args,
   PFN_ID3D11Device_SetPrivateDataInterface original);

/* ID3D12Device: the shared-HANDLE rejections plus the FEATURE_LEVELS blob
 * repack (npt_overrides_d3d12_device.c). */
extern struct npt_dispatch_id3d12device_overrides npt_id3d12device_overrides;

/* Pipeline-state Creates run off the ring thread
 * (npt_overrides_d3d12_pipeline.c). */
extern struct npt_dispatch_id3d12device2_overrides npt_id3d12device2_overrides;
HRESULT
npt_override_ID3D12Device_CreateGraphicsPipelineState(
   struct npt_dispatch_context *ctx,
   struct npt_command_ID3D12Device_CreateGraphicsPipelineState *args,
   PFN_ID3D12Device_CreateGraphicsPipelineState original);
HRESULT
npt_override_ID3D12Device_CreateComputePipelineState(
   struct npt_dispatch_context *ctx,
   struct npt_command_ID3D12Device_CreateComputePipelineState *args,
   PFN_ID3D12Device_CreateComputePipelineState original);

/* Map and Unmap refusals (npt_overrides_map.c). */
extern struct npt_dispatch_id3d12resource_overrides
   npt_id3d12resource_overrides;
extern struct npt_dispatch_idxgisurface_overrides npt_idxgisurface_overrides;
HRESULT
npt_override_ID3D11DeviceContext_Map(
   struct npt_dispatch_context *ctx,
   struct npt_command_ID3D11DeviceContext_Map *args,
   PFN_ID3D11DeviceContext_Map original);
void
npt_override_ID3D11DeviceContext_Unmap(
   struct npt_dispatch_context *ctx,
   struct npt_command_ID3D11DeviceContext_Unmap *args,
   PFN_ID3D11DeviceContext_Unmap original);

/* Hooks Begin/End on the immediate context to maintain the per-query
 * pending list. */
extern struct npt_dispatch_id3d11devicecontext_overrides
   npt_query_dc_overrides;

/* Fence-Signal hook lives on DC4 because D3D11 has no
 * ID3D11Fence::Signal. */
extern struct npt_dispatch_id3d11devicecontext4_overrides
   npt_fence_dc4_overrides;

/* D3D12 fence-feedback Signal hooks (npt_overrides_d3d12_fence.c). */
extern struct npt_dispatch_id3d12commandqueue_overrides
   npt_id3d12commandqueue_overrides;
extern struct npt_dispatch_id3d12fence_overrides
   npt_id3d12fence_overrides;

/* Locks for the lists and allocators a call reaches beyond its own object
 * (npt_overrides_d3d12_list.c). */
extern struct npt_dispatch_id3d12graphicscommandlist_overrides
   npt_id3d12graphicscommandlist_overrides;
void
npt_override_ID3D12CommandQueue_ExecuteCommandLists(
   struct npt_dispatch_context *ctx,
   struct npt_command_ID3D12CommandQueue_ExecuteCommandLists *args,
   PFN_ID3D12CommandQueue_ExecuteCommandLists original);
HRESULT
npt_override_ID3D12Device_CreateCommandList(
   struct npt_dispatch_context *ctx,
   struct npt_command_ID3D12Device_CreateCommandList *args,
   PFN_ID3D12Device_CreateCommandList original);

/* Enter keeps its device context from other rings until Leave
 * (npt_overrides_d3d11_multithread.c). */
extern struct npt_dispatch_id3d11multithread_overrides
   npt_id3d11multithread_overrides;

#endif /* NPT_OVERRIDES_H */
