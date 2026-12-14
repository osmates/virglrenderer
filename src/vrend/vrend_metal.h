/*
 * Copyright 2026 Ngo Quoc Dat
 * SPDX-License-Identifier: MIT
 */

#ifndef VREND_METAL_H
#define VREND_METAL_H

#include <stddef.h>
#include <stdint.h>

#include "virgl_hw.h"

/* The alignment Metal wants of a linear texture's rows in the format, or 0
 * for a format no linear texture of ours has.
 */
uint32_t vrend_metal_linear_alignment(void *device, enum virgl_formats format);

/* An id<MTLTexture> of the format, its one linear plane offset bytes into map
 * with rows stride bytes apart, retained once. It takes the mapping either
 * way: the buffer under the texture unmaps it when Metal lets the buffer go,
 * or it is unmapped here when there is no texture.
 */
void *vrend_metal_texture_over_shm(void *device, void *map, size_t map_size,
                                   enum virgl_formats format, uint32_t width,
                                   uint32_t height, size_t offset, uint32_t stride);

void vrend_metal_release(void *object);

#endif /* VREND_METAL_H */
