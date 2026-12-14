/*
 * Copyright 2026 Ngo Quoc Dat
 * SPDX-License-Identifier: MIT
 */

#include "vrend_metal.h"

#include <sys/mman.h>

#import <Metal/Metal.h>

static MTLPixelFormat
vrend_metal_format(enum virgl_formats format)
{
   switch (format) {
   case VIRGL_FORMAT_B8G8R8A8_UNORM:
   case VIRGL_FORMAT_B8G8R8X8_UNORM:
      return MTLPixelFormatBGRA8Unorm;
   case VIRGL_FORMAT_B8G8R8A8_SRGB:
   case VIRGL_FORMAT_B8G8R8X8_SRGB:
      return MTLPixelFormatBGRA8Unorm_sRGB;
   case VIRGL_FORMAT_R8G8B8A8_UNORM:
   case VIRGL_FORMAT_R8G8B8X8_UNORM:
      return MTLPixelFormatRGBA8Unorm;
   case VIRGL_FORMAT_R8G8B8A8_SRGB:
   case VIRGL_FORMAT_R8G8B8X8_SRGB:
      return MTLPixelFormatRGBA8Unorm_sRGB;
   case VIRGL_FORMAT_R10G10B10A2_UNORM:
      return MTLPixelFormatRGB10A2Unorm;
   case VIRGL_FORMAT_R16G16B16A16_UNORM:
      return MTLPixelFormatRGBA16Unorm;
   case VIRGL_FORMAT_R16G16B16A16_FLOAT:
      return MTLPixelFormatRGBA16Float;
   default:
      return MTLPixelFormatInvalid;
   }
}

uint32_t
vrend_metal_linear_alignment(void *device, enum virgl_formats format)
{
   const MTLPixelFormat pixel_format = vrend_metal_format(format);
   if (pixel_format == MTLPixelFormatInvalid)
      return 0;

   @autoreleasepool {
      id<MTLDevice> dev = (id<MTLDevice>)device;
      return (uint32_t)[dev minimumLinearTextureAlignmentForPixelFormat:pixel_format];
   }
}

void *
vrend_metal_texture_over_shm(void *device, void *map, size_t map_size,
                             enum virgl_formats format, uint32_t width,
                             uint32_t height, size_t offset, uint32_t stride)
{
   @autoreleasepool {
      id<MTLDevice> dev = (id<MTLDevice>)device;
      id<MTLBuffer> buffer =
         [dev newBufferWithBytesNoCopy:map
                                length:map_size
                               options:MTLResourceStorageModeShared
                           deallocator:^(void *pointer, NSUInteger length) {
                              munmap(pointer, length);
                           }];
      if (!buffer) {
         munmap(map, map_size);
         return NULL;
      }

      MTLTextureDescriptor *descriptor =
         [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:vrend_metal_format(format)
                                                            width:width
                                                           height:height
                                                        mipmapped:NO];
      descriptor.resourceOptions = buffer.resourceOptions;
      descriptor.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite |
                         MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
      id<MTLTexture> texture =
         [buffer newTextureWithDescriptor:descriptor offset:offset bytesPerRow:stride];
      [buffer release];
      return texture;
   }
}

void
vrend_metal_release(void *object)
{
   [(id)object release];
}
