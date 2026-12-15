/*
 * Copyright 2026 Ngo Quoc Dat
 * SPDX-License-Identifier: MIT
 */

#include "npt_extent.h"

#include <stddef.h>

static const struct {
   uint16_t first, last;
   struct npt_block_layout layout;
} formats[] = {
   { 1, 4, { 16, 1, 1 } },     /* R32G32B32A32 */
   { 5, 8, { 12, 1, 1 } },     /* R32G32B32 */
   { 9, 22, { 8, 1, 1 } },     /* R16G16B16A16, R32G32, R32G8X24 */
   { 23, 47, { 4, 1, 1 } },    /* R10G10B10A2 to X24_TYPELESS_G8_UINT */
   { 48, 59, { 2, 1, 1 } },    /* R8G8, R16 */
   { 60, 66, { 1, 1, 1 } },    /* R8, A8, R1 (a byte a texel) */
   { 67, 67, { 4, 1, 1 } },    /* R9G9B9E5_SHAREDEXP */
   { 68, 69, { 4, 2, 1 } },    /* R8G8_B8G8, G8R8_G8B8 */
   { 70, 72, { 8, 4, 4 } },    /* BC1 */
   { 73, 78, { 16, 4, 4 } },   /* BC2, BC3 */
   { 79, 81, { 8, 4, 4 } },    /* BC4 */
   { 82, 84, { 16, 4, 4 } },   /* BC5 */
   { 85, 86, { 2, 1, 1 } },    /* B5G6R5, B5G5R5A1 */
   { 87, 93, { 4, 1, 1 } },    /* B8G8R8A8, B8G8R8X8, R10G10B10_XR_BIAS_A2 */
   { 94, 99, { 16, 4, 4 } },   /* BC6H, BC7 */
   { 100, 101, { 4, 1, 1 } },  /* AYUV, Y410 */
   { 102, 102, { 8, 1, 1 } },  /* Y416 */
   { 107, 107, { 4, 2, 1 } },  /* YUY2 */
   { 108, 109, { 8, 2, 1 } },  /* Y210, Y216 */
   { 111, 113, { 1, 1, 1 } },  /* AI44, IA44, P8 */
   { 114, 115, { 2, 1, 1 } },  /* A8P8, B4G4R4A4 */
   { 191, 191, { 2, 1, 1 } },  /* A4B4G4R4 */
};

bool
npt_dxgi_block_layout(uint32_t format, struct npt_block_layout *out)
{
   for (size_t i = 0; i < sizeof(formats) / sizeof(formats[0]); i++) {
      if (format >= formats[i].first && format <= formats[i].last) {
         *out = formats[i].layout;
         return true;
      }
   }
   return false;
}

uint64_t
npt_block_rows(const struct npt_block_layout *l, uint32_t texel_rows)
{
   return ((uint64_t)texel_rows + l->height - 1) / l->height;
}

uint64_t
npt_block_row_bytes(const struct npt_block_layout *l, uint32_t texel_cols)
{
   return ((uint64_t)texel_cols + l->width - 1) / l->width * l->bytes;
}

uint64_t
npt_region_read_extent(const struct npt_block_layout *l, uint32_t w,
                       uint32_t h, uint32_t d, uint32_t row_pitch,
                       uint32_t depth_pitch)
{
   if (!w || !h || !d)
      return 0;
   return (uint64_t)(d - 1) * depth_pitch +
          (npt_block_rows(l, h) - 1) * row_pitch +
          npt_block_row_bytes(l, w);
}

uint32_t
npt_full_mip_count(uint64_t w, uint32_t h, uint32_t d)
{
   uint64_t largest = w;
   if (h > largest)
      largest = h;
   if (d > largest)
      largest = d;
   uint32_t levels = 1;
   while (largest > 1) {
      largest >>= 1;
      levels++;
   }
   return levels;
}
