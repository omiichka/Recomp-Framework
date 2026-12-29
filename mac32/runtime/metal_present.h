#pragma once

#ifdef __OBJC__
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

// The presenter owns no OpenGL objects. A future Metal scene pass can supply a private texture directly.
@interface RT32MetalPresenter : NSObject
@property(nonatomic, readonly) BOOL usedMetalFX;
@property(nonatomic) BOOL allowDirectScale;
@property(nonatomic, readonly) BOOL usedDirectScale;
- (instancetype)initWithDevice:(id<MTLDevice>)device format:(MTLPixelFormat)format;
- (id<MTLCommandBuffer>)encodeSource:(id<MTLTexture>)source
                             target:(id<MTLTexture>)target
                           viewport:(MTLViewport)viewport
                              flipX:(BOOL)flipX
                              flipY:(BOOL)flipY
                             linear:(BOOL)linear;
@end
#endif

// Called with the linking context current. Captures the sources actually submitted to the driver.
void rt32_export_program(unsigned int program, const char *directory);

void rt32_export_draw(unsigned int frame, unsigned int draw, unsigned int mode, int count,
                      unsigned int index_type, unsigned int offset, int base_vertex);
