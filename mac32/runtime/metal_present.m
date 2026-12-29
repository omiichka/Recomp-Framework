#include <math.h>
#include <stdlib.h>
#include <string.h>
#import <MetalFX/MetalFX.h>
#import "metal_present.h"
#import "metal_live.h"

// Keep the shaders in the executable so the app and command-line launcher resolve them identically.
static NSString *const present_source =
    @"#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct Vertex { float4 position [[position]]; float2 uv; };\n"
    "vertex Vertex present_vertex(uint index [[vertex_id]], constant float4 &transform [[buffer(0)]]) {\n"
    "    float2 uv = float2((index << 1) & 2u, index & 2u);\n"
    "    Vertex result;\n"
    "    result.position = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);\n"
    "    result.uv = uv * transform.xy + transform.zw;\n"
    "    return result;\n"
    "}\n"
    "fragment half4 present_fragment(Vertex v [[stage_in]], texture2d<half> color [[texture(0)]],\n"
    "                                sampler filtering [[sampler(0)]]) {\n"
    "    return half4(color.sample(filtering, v.uv).rgb, 1.0h);\n"
    "}\n";

#if defined(RT32_METAL_GROUPS) || defined(RT32_NATIVE_METAL)
#include "metal_spatial.inc"
#endif

@implementation RT32MetalPresenter {
#if defined(RT32_METAL_GROUPS) || defined(RT32_NATIVE_METAL)
    id _spatial;
#endif
    id<MTLCommandQueue> _queue;
    id<MTLRenderPipelineState> _pipeline;
    id<MTLSamplerState> _nearest;
    id<MTLSamplerState> _linear;
}

- (instancetype)initWithDevice:(id<MTLDevice>)device format:(MTLPixelFormat)format {
    self = [super init];
    if (!self)
        return nil;
    NSError *error = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:present_source options:nil error:&error];
    if (!library) {
        NSLog(@"[metal] presentation shader: %@", error);
        return nil;
    }
    MTLRenderPipelineDescriptor *pipeline = [MTLRenderPipelineDescriptor new];
    pipeline.label = @"mac32 final color";
    pipeline.vertexFunction = [library newFunctionWithName:@"present_vertex"];
    pipeline.fragmentFunction = [library newFunctionWithName:@"present_fragment"];
    pipeline.colorAttachments[0].pixelFormat = format;
    _pipeline = [device newRenderPipelineStateWithDescriptor:pipeline error:&error];
    if (!_pipeline) {
        NSLog(@"[metal] presentation pipeline: %@", error);
        return nil;
    }
#if defined(RT32_METAL_GROUPS) || defined(RT32_NATIVE_METAL)
    if (@available(macOS 13.0, *)) {
        const char *fx = getenv("RT32_METAL_FX");
        if (fx && !strcmp(fx, "1") && !getenv("RT32_NO_METALFX"))
            _spatial = [RT32Spatial new];
    }
#endif
#ifdef RT32_NATIVE_METAL
    // Scene commands and the final pass must stay ordered without a CPU wait.
    extern id<MTLCommandQueue> mt_scene_queue(void);
    _queue = mt_scene_queue();
#else
    _queue = [device newCommandQueue];
#endif
    MTLSamplerDescriptor *sampler = [MTLSamplerDescriptor new];
    sampler.sAddressMode = MTLSamplerAddressModeClampToEdge;
    sampler.tAddressMode = MTLSamplerAddressModeClampToEdge;
    _nearest = [device newSamplerStateWithDescriptor:sampler];
    sampler.minFilter = MTLSamplerMinMagFilterLinear;
    sampler.magFilter = MTLSamplerMinMagFilterLinear;
    _linear = [device newSamplerStateWithDescriptor:sampler];
    if (!_queue || !_nearest || !_linear)
        return nil;
    return self;
}

- (id<MTLCommandBuffer>)encodeSource:(id<MTLTexture>)source
                             target:(id<MTLTexture>)target
                           viewport:(MTLViewport)viewport
                              flipX:(BOOL)flipX
                              flipY:(BOOL)flipY
                             linear:(BOOL)linear {
    if (!source || !target || viewport.width <= 0 || viewport.height <= 0 ||
        viewport.originX < 0 || viewport.originY < 0 || viewport.originX + viewport.width > target.width ||
        viewport.originY + viewport.height > target.height)
        return nil;
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;

    id<MTLCommandBuffer> commands = [_queue commandBuffer];
    if (!commands)
        return nil;
    commands.label = @"mac32 present";
    _usedMetalFX = NO;
    _usedDirectScale = NO;
#if defined(RT32_METAL_GROUPS) || defined(RT32_NATIVE_METAL)
    if (@available(macOS 13.0, *)) {
        BOOL covers = !viewport.originX && !viewport.originY &&
                      viewport.width == target.width && viewport.height == target.height;
        BOOL direct = self.allowDirectScale && covers && !flipX && !flipY;
        id<MTLTexture> scaled = [(RT32Spatial *)_spatial scale:source width:(NSUInteger)viewport.width
                                                       height:(NSUInteger)viewport.height
                                                       target:direct ? target : nil commands:commands];
        if (scaled == target) {
            _usedMetalFX = YES;
            _usedDirectScale = YES;
            return commands;
        }
        if (self.allowDirectScale && covers)
            pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
        if (scaled) {
            source = scaled;
            linear = NO;
            _usedMetalFX = YES;
        }
    }
#endif
#ifdef RT32_NATIVE_METAL
    id<MTLTexture> inset = nil;
#else
    extern volatile int host_present_count;
    id<MTLTexture> inset = rt32_live_encode(commands, host_present_count + 1);
#endif
    id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
    if (!encoder)
        return nil;
    // A single oversized triangle avoids a diagonal seam. Only the viewport receives pixels.
    float transform[4] = { flipX ? -1 : 1, flipY ? -1 : 1, flipX ? 1 : 0, flipY ? 1 : 0 };
    [encoder setRenderPipelineState:_pipeline];
    [encoder setViewport:viewport];
    [encoder setVertexBytes:transform length:sizeof transform atIndex:0];
    [encoder setFragmentTexture:source atIndex:0];
    [encoder setFragmentSamplerState:(linear ? _linear : _nearest) atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    if (inset && viewport.width >= 320 && viewport.height >= 200) {
        double scale = MIN(0.35 * viewport.width / inset.width, 0.35 * viewport.height / inset.height);
        double width = floor(inset.width * scale);
        double height = floor(inset.height * scale);
        if (width >= 1 && height >= 1) {
            MTLViewport small = { viewport.originX + viewport.width - width - 8,
                                  viewport.originY + viewport.height - height - 8, width, height, 0, 1 };
            float identity[4] = { 1, 1, 0, 0 };
            [encoder setViewport:small];
            [encoder setVertexBytes:identity length:sizeof identity atIndex:0];
            [encoder setFragmentTexture:inset atIndex:0];
            [encoder setFragmentSamplerState:_linear atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
    }
    [encoder endEncoding];
    return commands;
}
@end
