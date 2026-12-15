/*
 * Copyright 2026 Ngo Quoc Dat
 * SPDX-License-Identifier: MIT
 *
 * Byte extents of D3D transfers, from a resource's own description rather
 * than the guest's word for them.
 */

#ifndef NPT_EXTENT_H
#define NPT_EXTENT_H

#include <stdbool.h>
#include <stdint.h>

struct npt_block_layout {
   uint32_t bytes;   /* per block */
   uint32_t width;   /* texels */
   uint32_t height;  /* texels */
};

/* False for a format without one plane of fixed-size blocks: UNKNOWN,
 * the planar video formats. */
bool
npt_dxgi_block_layout(uint32_t format, struct npt_block_layout *out);

uint64_t
npt_block_rows(const struct npt_block_layout *l, uint32_t texel_rows);

uint64_t
npt_block_row_bytes(const struct npt_block_layout *l, uint32_t texel_cols);

/* The furthest byte past pSrcData that UpdateSubresource or
 * WriteToSubresource reads for a w x h x d texel region: every row but
 * the last at row_pitch, every slice but the last at depth_pitch. */
uint64_t
npt_region_read_extent(const struct npt_block_layout *l, uint32_t w,
                       uint32_t h, uint32_t d, uint32_t row_pitch,
                       uint32_t depth_pitch);

/* Levels in a full mip chain for these extents. */
uint32_t
npt_full_mip_count(uint64_t w, uint32_t h, uint32_t d);

#endif /* NPT_EXTENT_H */
