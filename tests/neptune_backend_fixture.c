/*
 * Copyright 2026 Ngo Quoc Dat
 * SPDX-License-Identifier: MIT
 *
 * A stand-in for a Neptune backend library: the names the loader and the
 * capset look for.  Tests call none of them but the ABI versions, and see
 * what the loader gave dxmt_set_shared_memory.
 */

#include <directx-native/dxn_embedder.h>

#define NPT_FIXTURE_ENTRY(name)                                   \
   __attribute__((visibility("default"))) void name(void);        \
   __attribute__((visibility("default"))) void name(void) {}

DXN_DEFINE_NATIVE_ABI_VERSION(dxmt_)
DXN_DEFINE_NATIVE_ABI_VERSION(dxvk_)
DXN_DEFINE_NATIVE_ABI_VERSION(vkd3d_)

NPT_FIXTURE_ENTRY(D3D11CreateDevice)
NPT_FIXTURE_ENTRY(CreateDXGIFactory1)
NPT_FIXTURE_ENTRY(dxmt_event_create)
NPT_FIXTURE_ENTRY(dxmt_event_close)
NPT_FIXTURE_ENTRY(dxmt_event_dup_fd)

__attribute__((visibility("default"))) int (*npt_fixture_create)(uint64_t size);
__attribute__((visibility("default"))) void (*npt_fixture_release)(uint64_t size);

__attribute__((visibility("default"))) int
dxmt_set_shared_memory(int (*create)(uint64_t size), void (*release)(uint64_t size));
__attribute__((visibility("default"))) int
dxmt_set_shared_memory(int (*create)(uint64_t size), void (*release)(uint64_t size))
{
   npt_fixture_create = create;
   npt_fixture_release = release;
   return 0;
}

#ifdef NPT_FIXTURE_D3D12
NPT_FIXTURE_ENTRY(D3D12CreateDevice)
NPT_FIXTURE_ENTRY(D3D12SerializeRootSignature)
NPT_FIXTURE_ENTRY(D3D12SerializeVersionedRootSignature)
NPT_FIXTURE_ENTRY(D3D11On12CreateDevice)
NPT_FIXTURE_ENTRY(dxmt_open_existing_heap_from_fd)
NPT_FIXTURE_ENTRY(vkd3d_open_existing_heap_from_dmabuf)
#endif
