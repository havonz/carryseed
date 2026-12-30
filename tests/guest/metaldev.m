// SPDX-License-Identifier: GPL-3.0-or-later

// The Metal device of this process: its class and what it says of itself.
//   metaldev        exit 0 where there is a device, 1 where MTLCreateSystemDefaultDevice is nil
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <sys/socket.h>

@protocol TextureQuery
- (BOOL)canGenerateMipmapLevels;
@end

int main(void) {
  @autoreleasepool {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
      printf("metaldev: no Metal device\n");
      return 1;
    }
    MTLTextureDescriptor *desc = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:YES];
    desc.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> texture = [device newTextureWithDescriptor:desc];
    if (texture.mipmapLevelCount != 4 ||
        ![texture respondsToSelector:@selector(canGenerateMipmapLevels)] ||
        [(id<TextureQuery>)texture canGenerateMipmapLevels]) {
      printf("metaldev: unexpected mipmap capability\n");
      return 1;
    }
    // The VM link is private. A connected host transport without a
    // Darwin peer address must not appear among ordinary guest sockets.
    for (int fd = 0; fd < 900; ++fd) {
      struct sockaddr_storage peer;
      socklen_t length = sizeof peer;
      if (getpeername(fd, (struct sockaddr*)&peer, &length) == 0 && !length) {
        printf("metaldev: unexpected host transport at fd %d\n", fd);
        return 1;
      }
    }
    printf("metaldev: class %s, superclass %s\n", NSStringFromClass([device class]).UTF8String,
           NSStringFromClass([[device class] superclass]).UTF8String);
    printf("metaldev: name \"%s\", registry id %#llx\n", device.name.UTF8String, device.registryID);
    printf("metaldev: unified memory %d, max buffer length %lu, max threads per group %lu x %lu x %lu\n",
           device.hasUnifiedMemory, (unsigned long)device.maxBufferLength,
           (unsigned long)device.maxThreadsPerThreadgroup.width,
           (unsigned long)device.maxThreadsPerThreadgroup.height,
           (unsigned long)device.maxThreadsPerThreadgroup.depth);
    printf("metaldev: families apple7 %d, apple8 %d, common3 %d, metal3 %d\n",
           [device supportsFamily:MTLGPUFamilyApple7], [device supportsFamily:MTLGPUFamilyApple8],
           [device supportsFamily:MTLGPUFamilyCommon3], [device supportsFamily:MTLGPUFamilyMetal3]);
  }
  printf("metaldev: done\n");
  return 0;
}
