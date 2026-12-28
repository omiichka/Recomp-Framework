// Live indexed preview. All encoding uses the presenter's command queue and render thread.
// The game keeps its own complete GL frame, including any draw mirrored here.
#define GL_SILENCE_DEPRECATION
#import <OpenGL/gl3.h>
#import <simd/simd.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#import "metal_live.h"
#import "metal_state.h"

static NSDictionary *pending;
static id<MTLTexture> output;
static id<MTLTexture> depth;
static id<MTLDepthStencilState> depth_test;
static id<MTLFunction> vertex;
static id<MTLFunction> fragment;
static id<MTLDevice> current_device;
static NSMutableDictionary *pipelines;
static unsigned expires;
static BOOL disabled;

// Owned by the render thread. Cache only immutable inputs, never render targets.
// A GL object name can be recycled or rewritten between consecutive draws.
@interface RT32UploadEntry : NSObject {
@public
    NSArray *layout;
    NSData *snapshot;
    id object;
    NSUInteger cost;
}
@end
@implementation RT32UploadEntry
@end

static NSMutableArray<RT32UploadEntry *> *upload_cache;
static NSUInteger upload_budget;
static NSUInteger upload_used;
static unsigned cache_hits, cache_misses, cache_evictions;

static void reset_upload_cache(void) {
    upload_cache = nil;
    upload_used = upload_budget = 0;
    cache_hits = cache_misses = cache_evictions = 0;
    const char *text = getenv("RT32_METAL_CACHE_MB");
    if (!text || !*text)
        return;
    char *end = NULL;
    unsigned long mb = strtoul(text, &end, 10);
    if (*end || !mb || mb > 256)
        return;
    upload_budget = (NSUInteger)mb * 1024 * 1024;
    upload_cache = [NSMutableArray array];
    fprintf(stderr, "[metal-cache] %lu MiB, up to 128 inputs\n", mb);
}

static id cached_input(NSArray *layout, NSData *bytes) {
    if (!layout)
        return nil;
    // The most recently used input is last. Never trust a partial byte match.
    RT32UploadEntry *hit = nil;
    for (NSUInteger i = upload_cache.count; i > 0; --i) {
        RT32UploadEntry *entry = upload_cache[i - 1];
        if (entry->snapshot.length != bytes.length || ![entry->layout isEqualToArray:layout])
            continue;
        if (bytes != entry->snapshot && ![entry->snapshot isEqualToData:bytes])
            continue;
        hit = entry;
        if (i != upload_cache.count) {
            [upload_cache removeObjectAtIndex:i - 1];
            [upload_cache addObject:hit];
        }
        break;
    }
    if (hit)
        cache_hits++;
    else
        cache_misses++;
    if ((cache_hits + cache_misses) % 256 == 0)
        fprintf(stderr, "[metal-cache] hits %u misses %u evicted %u retained %zu KiB\n",
                cache_hits, cache_misses, cache_evictions, (size_t)(upload_used / 1024));
    return hit ? hit->object : nil;
}

static void remember_input(NSArray *layout, NSData *bytes, id object, NSUInteger allocation) {
    if (!layout || !object || allocation > upload_budget || bytes.length > upload_budget - allocation)
        return;
    NSUInteger cost = bytes.length + allocation;
    while (upload_cache.count >= 128 || upload_used > upload_budget - cost) {
        RT32UploadEntry *oldest = upload_cache.firstObject;
        upload_used -= oldest->cost;
        [upload_cache removeObjectAtIndex:0];
        cache_evictions++;
    }
    RT32UploadEntry *entry = [RT32UploadEntry new];
    entry->layout = [layout copy];
    entry->snapshot = [bytes copy];
    entry->object = object;
    entry->cost = cost;
    [upload_cache addObject:entry];
    upload_used += cost;
}

int rt32_live_disabled(void) {
    return disabled;
}

void rt32_live_submit(NSDictionary *snapshot) {
    if (!disabled)
        pending = snapshot;
}

static NSString *const wire_shader =
    @"#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct In { float3 xyz [[attribute(0)]]; };\n"
    "vertex float4 inspect_vertex(In v [[stage_in]], constant float4 &bounds [[buffer(0)]]) {\n"
    "    float3 q = (v.xyz - bounds.xyz) * bounds.w;\n"
    "    float3 axis = normalize(float3(1,1,1));\n"
    "    float3 right = normalize(float3(1,0,-1));\n"
    "    return float4(dot(q,right),dot(q,cross(axis,right)),0.5+0.5*dot(q,axis),1);\n"
    "}\n"
    "fragment half4 inspect_fragment() { return half4(0.25h,0.93h,0.86h,1.0h); }\n";

static id<MTLFunction> compile_function(NSString *source, NSString *name) {
    NSError *error = nil;
    id<MTLLibrary> library = [current_device newLibraryWithSource:source options:nil error:&error];
    if (!library)
        NSLog(@"[metal-live] %@: %@", name, error);
    return [library newFunctionWithName:name];
}

static NSMutableDictionary *shader_pairs;

static BOOL setup(id<MTLDevice> device, NSDictionary *definition) {
    if (device != current_device) {
        current_device = device;
        reset_upload_cache();
        shader_pairs = [NSMutableDictionary dictionary];
        output = nil;
        depth = nil;
        MTLDepthStencilDescriptor *test = [MTLDepthStencilDescriptor new];
        test.depthCompareFunction = MTLCompareFunctionLessEqual;
        test.depthWriteEnabled = YES;
        depth_test = [device newDepthStencilStateWithDescriptor:test];
    }
    if (!depth_test)
        return NO;
    NSString *key = definition[@"directory"] ?: @"wire";
    id entry = shader_pairs[key];
    if (entry == NSNull.null)
        return NO;
    if (!entry) {
        if (definition) {
            NSArray *outputs = definition[@"frag"][@"outputs"];
            if (outputs.count != 1 || ![outputs[0][@"location"] isEqual:@0] ||
                (!rt32_extended_state() && [definition[@"vert"][@"textures"] count]))
                return NO;
        }
        // Scope failures and layout caches to this exact shader pair.
        NSString *vs = definition ? definition[@"scene.vert.metal"] : wire_shader;
        NSString *fs = definition ? definition[@"scene.frag.metal"] : wire_shader;
        id<MTLFunction> v = compile_function(vs, definition ? @"scene_vert" : @"inspect_vertex");
        id<MTLFunction> f = compile_function(fs, definition ? @"scene_frag" : @"inspect_fragment");
        if (!v || !f) {
            shader_pairs[key] = NSNull.null;
            return NO;
        }
        entry = @{@"v": v, @"f": f, @"pipelines": [NSMutableDictionary dictionary]};
        shader_pairs[key] = entry;
    }
    vertex = entry[@"v"];
    fragment = entry[@"f"];
    pipelines = entry[@"pipelines"];
    return YES;
}

static id<MTLTexture> target(MTLPixelFormat format, unsigned width, unsigned height, BOOL sampled) {
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                                  width:width height:height mipmapped:NO];
    desc.storageMode = MTLStorageModePrivate;
    desc.usage = MTLTextureUsageRenderTarget | (sampled ? MTLTextureUsageShaderRead : 0);
    return [current_device newTextureWithDescriptor:desc];
}

static BOOL targets(NSDictionary *packet) {
    unsigned width = 384;
    unsigned height = 384;
    if (packet[@"definition"]) {
        double aspect = [packet[@"width"] doubleValue] / [packet[@"height"] doubleValue];
        width = (unsigned)MAX(1., round(512 * MIN(1., aspect)));
        height = (unsigned)MAX(1., round(512 * MIN(1., 1 / aspect)));
    }
    if (!depth || output.width != width || output.height != height) {
        output = target(MTLPixelFormatBGRA8Unorm, width, height, YES);
        depth = target(MTLPixelFormatDepth32Float, width, height, NO);
    }
    return output && depth;
}

static id<MTLBuffer> upload(NSData *bytes) {
    if (!bytes.length)
        return nil;
    NSArray *key = upload_cache && bytes.length <= upload_budget / 2 ? @[@"buffer"] : nil;
    id<MTLBuffer> buffer = cached_input(key, bytes);
    if (buffer)
        return buffer;
    buffer = [current_device newBufferWithBytes:bytes.bytes length:bytes.length options:MTLResourceStorageModeShared];
    if (key && buffer)
        remember_input(key, bytes, buffer, buffer.allocatedSize);
    return buffer;
}

// Layout is part of the pipeline key. Vertex attributes use high buffer slots, constant blocks use low ones.
static MTLVertexFormat attribute(NSDictionary *stream, unsigned *stride) {
    unsigned n = [stream[@"components"] unsignedIntValue];
    BOOL norm = [stream[@"normalized"] boolValue];
    if (n == 1 && [stream[@"type"] intValue] == GL_FLOAT && rt32_extended_state()) {
        *stride = 4;
        return MTLVertexFormatFloat;
    }
    if (n < 2 || n > 4)
        return MTLVertexFormatInvalid;
    switch ([stream[@"type"] intValue]) {
        case GL_FLOAT:
            *stride = n * 4;
            return MTLVertexFormatFloat2 + (n - 2);
        case GL_HALF_FLOAT:
            *stride = n * 2;
            return MTLVertexFormatHalf2 + (n - 2);
        case GL_UNSIGNED_BYTE:
            *stride = n;
            return (norm ? MTLVertexFormatUChar2Normalized : MTLVertexFormatUChar2) + (n - 2);
        case GL_BYTE:
            *stride = n;
            return (norm ? MTLVertexFormatChar2Normalized : MTLVertexFormatChar2) + (n - 2);
        case GL_SHORT:
            *stride = n * 2;
            return (norm ? MTLVertexFormatShort2Normalized : MTLVertexFormatShort2) + (n - 2);
        case GL_UNSIGNED_SHORT:
            *stride = n * 2;
            return (norm ? MTLVertexFormatUShort2Normalized : MTLVertexFormatUShort2) + (n - 2);
        default:
            return MTLVertexFormatInvalid;
    }
}

static BOOL add_streams(NSDictionary *packet, MTLVertexDescriptor *desc, NSMutableDictionary *buffers,
                        NSMutableString *key) {
    NSDictionary *streams = packet[@"streams"];
    for (NSNumber *location in [streams.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
        unsigned index = location.unsignedIntValue;
        if (index >= 31)
            return NO;
        NSDictionary *stream = streams[location];
        NSData *bytes = stream[@"data"];
        unsigned stride = 0;
        MTLVertexFormat format = attribute(stream, &stride);
        if (!packet[@"definition"])
            format = MTLVertexFormatFloat3;
        if (!stride || bytes.length % stride || format == MTLVertexFormatInvalid)
            return NO;
        if (stride % 4) {
            if (!rt32_extended_state())
                return NO;
            // Small UV and color attributes may have a two or three byte stride.
            unsigned aligned = (stride + 3) & ~3u;
            NSUInteger vertices = bytes.length / stride;
            NSMutableData *padded = [NSMutableData dataWithLength:aligned * vertices];
            for (NSUInteger i = 0; i < vertices; i++)
                memcpy((uint8_t *)padded.mutableBytes + i * aligned, (const uint8_t *)bytes.bytes + i * stride, stride);
            bytes = padded;
            stride = aligned;
        }
        unsigned slot = 30 - index;
        desc.attributes[index].bufferIndex = slot;
        desc.attributes[index].format = format;
        desc.layouts[slot].stride = stride;
        desc.layouts[slot].stepFunction = MTLVertexStepFunctionPerVertex;
        buffers[@(slot)] = upload(bytes);
        if (!buffers[@(slot)])
            return NO;
        [key appendFormat:@"%u:%lu:%u/", index, (unsigned long)format, stride];
    }
    return YES;
}

static BOOL bounds_buffer(NSDictionary *packet, NSMutableDictionary *buffers) {
    NSDictionary *position = packet[@"streams"][@0];
    unsigned stride = [position[@"components"] unsignedIntValue];
    NSData *coordinates = position[@"data"];
    const float *points = coordinates.bytes;
    NSData *indices = packet[@"indices"];
    const uint32_t *order = indices.bytes;
    vector_float3 low = { INFINITY, INFINITY, INFINITY };
    vector_float3 high = -low;
    for (NSUInteger i = 0; i < indices.length / 4; i++) {
        const float *p = points + order[i] * stride;
        if (!isfinite(p[0]) || !isfinite(p[1]) || !isfinite(p[2]))
            return NO;
        vector_float3 point = { p[0], p[1], p[2] };
        low = simd_min(low, point);
        high = simd_max(high, point);
    }
    float diagonal = simd_length(high - low);
    if (!isfinite(diagonal) || diagonal <= 0)
        return NO;
    vector_float3 center = low + (high - low) * 0.5f;
    vector_float4 transform = { center.x, center.y, center.z, 1.8f / diagonal };
    buffers[@0] = upload([NSData dataWithBytes:&transform length:sizeof transform]);
    return buffers[@0] != nil;
}

static BOOL bind_blocks(NSArray *resources, NSArray *blocks, NSMutableDictionary *buffers) {
    for (NSDictionary *resource in resources) {
        NSNumber *slot = resource[@"binding"];
        if (!slot || slot.unsignedIntValue >= 31 || buffers[slot] || resource[@"array"])
            return NO;
        for (NSDictionary *block in blocks) {
            if (![resource[@"name"] isEqual:block[@"name"]])
                continue;
            NSData *bytes = block[@"data"];
            if (bytes.length < [resource[@"block_size"] unsignedIntegerValue])
                return NO;
            buffers[slot] = upload(bytes);
            break;
        }
        if (!buffers[slot])
            return NO;
    }
    return YES;
}

static MTLTextureSwizzle channel(NSNumber *value) {
    switch (value.intValue) {
        case GL_RED: return MTLTextureSwizzleRed;
        case GL_GREEN: return MTLTextureSwizzleGreen;
        case GL_BLUE: return MTLTextureSwizzleBlue;
        case GL_ALPHA: return MTLTextureSwizzleAlpha;
        case GL_ONE: return MTLTextureSwizzleOne;
        default: return MTLTextureSwizzleZero;
    }
}

static id<MTLTexture> upload_image(NSDictionary *image) {
    NSData *bytes = image[@"bytes"];
    NSUInteger w = [image[@"width"] unsignedIntegerValue];
    NSUInteger h = [image[@"height"] unsignedIntegerValue];
    NSUInteger levels = [image[@"levels"] unsignedIntegerValue];
    NSArray *map = image[@"swizzle"];
    if (!w || !h || !levels || map.count != 4)
        return nil;
    NSArray *key = nil;
    if (upload_cache && bytes.length && bytes.length <= upload_budget) {
        key = @[@"texture", @(w), @(h), @(levels), [map copy], [image[@"encoding"] copy] ?: @""];
        id<MTLTexture> cached = cached_input(key, bytes);
        if (cached)
            return cached;
    }
    static const struct {
        const char *encoding;
        MTLPixelFormat format;
        unsigned bytes;
    } formats[] = {
        { "rgba8", MTLPixelFormatRGBA8Unorm, 4 },
        { "srgb8", MTLPixelFormatRGBA8Unorm_sRGB, 4 },
        { "r8", MTLPixelFormatR8Unorm, 1 },
        { "rg8", MTLPixelFormatRG8Unorm, 2 },
        { "r16f", MTLPixelFormatR16Float, 2 },
        { "rg16f", MTLPixelFormatRG16Float, 4 },
        { "rgba16f", MTLPixelFormatRGBA16Float, 8 },
        { "r32f", MTLPixelFormatR32Float, 4 },
        { "rg32f", MTLPixelFormatRG32Float, 8 },
        { "rgba32f", MTLPixelFormatRGBA32Float, 16 },
    };
    MTLPixelFormat format = MTLPixelFormatInvalid;
    NSUInteger pixel_size = 0;
    const char *encoding = [image[@"encoding"] UTF8String];
    if (!encoding)
        return nil;
    for (unsigned i = 0; i < sizeof formats / sizeof formats[0]; i++) {
        if (!strcmp(encoding, formats[i].encoding)) {
            format = formats[i].format;
            pixel_size = formats[i].bytes;
            break;
        }
    }
    if (!pixel_size)
        return nil;
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                                  width:w height:h mipmapped:levels > 1];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageShaderRead;
    desc.mipmapLevelCount = levels;
    desc.swizzle = MTLTextureSwizzleChannelsMake(channel(map[0]), channel(map[1]), channel(map[2]), channel(map[3]));
    id<MTLTexture> texture = [current_device newTextureWithDescriptor:desc];
    if (!texture)
        return nil;
    NSUInteger cursor = 0;
    for (NSUInteger level = 0; level < levels; level++) {
        NSUInteger row = w * pixel_size;
        if (row * h > bytes.length - cursor)
            return nil;
        [texture replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:level
                     withBytes:(const uint8_t *)bytes.bytes + cursor bytesPerRow:row];
        cursor += row * h;
        w = MAX(1, w / 2);
        h = MAX(1, h / 2);
    }
    if (key && texture)
        remember_input(key, bytes, texture, texture.allocatedSize);
    return texture;
}

static BOOL address_mode(GLint token, MTLSamplerAddressMode *mode) {
    switch (token) {
        case GL_REPEAT: *mode = MTLSamplerAddressModeRepeat; break;
        case GL_MIRRORED_REPEAT: *mode = MTLSamplerAddressModeMirrorRepeat; break;
        case GL_CLAMP_TO_EDGE: *mode = MTLSamplerAddressModeClampToEdge; break;
        default: return NO;
    }
    return YES;
}

static id<MTLSamplerState> sampling(NSDictionary *sample) {
    MTLSamplerAddressMode s, t;
    if (!address_mode([sample[@"wrapS"] intValue], &s) || !address_mode([sample[@"wrapT"] intValue], &t))
        return nil;
    NSArray *key = nil;
    if (upload_cache) {
        key = @[@"sampler", @(s), @(t), @([sample[@"minFilter"] intValue]), @([sample[@"magFilter"] intValue]),
                sample[@"minLod"] ?: @0, sample[@"maxLod"] ?: @(-1)];
        id<MTLSamplerState> cached = cached_input(key, nil);
        if (cached)
            return cached;
    }
    MTLSamplerDescriptor *desc = [MTLSamplerDescriptor new];
    desc.sAddressMode = s;
    desc.tAddressMode = t;
    if (sample[@"maxLod"]) {
        desc.lodMinClamp = [sample[@"minLod"] floatValue];
        desc.lodMaxClamp = [sample[@"maxLod"] floatValue];
    }
    GLint min_filter = [sample[@"minFilter"] intValue];
    GLint mag_filter = [sample[@"magFilter"] intValue];
    desc.minFilter = (min_filter & 1) ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    desc.magFilter = mag_filter == GL_LINEAR ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    if (min_filter == GL_LINEAR_MIPMAP_NEAREST || min_filter == GL_NEAREST_MIPMAP_NEAREST)
        desc.mipFilter = MTLSamplerMipFilterNearest;
    if (min_filter == GL_LINEAR_MIPMAP_LINEAR || min_filter == GL_NEAREST_MIPMAP_LINEAR)
        desc.mipFilter = MTLSamplerMipFilterLinear;
    id<MTLSamplerState> state = [current_device newSamplerStateWithDescriptor:desc];
    if (key && state)
        remember_input(key, nil, state, 0);
    return state;
}

static BOOL add_images(NSArray *resources, NSDictionary *material, NSMutableDictionary *textures,
                       NSMutableDictionary *samplers) {
    NSMutableDictionary *images = [NSMutableDictionary dictionary];
    for (NSDictionary *resource in resources) {
        NSNumber *slot = resource[@"binding"];
        NSDictionary *sample = material[@"samples"][resource[@"name"]];
        NSString *image = sample[@"image"];
        if (!image || !slot || slot.unsignedIntValue >= 16 || textures[slot] ||
            resource[@"array"] || ![resource[@"type"] isEqual:@"sampler2D"])
            return NO;
        if (!images[image])
            images[image] = upload_image(material[@"images"][image]);
        textures[slot] = images[image];
        if (!current_device.supports32BitFloatFiltering &&
            [material[@"images"][image][@"encoding"] hasSuffix:@"32f"] &&
            ([sample[@"magFilter"] intValue] != GL_NEAREST ||
             ([sample[@"minFilter"] intValue] != GL_NEAREST &&
              [sample[@"minFilter"] intValue] != GL_NEAREST_MIPMAP_NEAREST)))
            return NO;
        samplers[slot] = sampling(sample);
        if (!textures[slot] || !samplers[slot])
            return NO;
    }
    return YES;
}

#include "metal_encode_state.inc"

static NSDictionary *pipeline_for(NSString *layoutKey, MTLVertexDescriptor *layout, id<MTLTexture> color,
                                  BOOL preview, const RT32DrawState *draw) {
    id key = layoutKey;
    if (draw)
        key = @[layoutKey, [NSData dataWithBytes:&draw->color length:sizeof draw->color]];
    id cached = pipelines[key];
    if (cached)
        return cached == NSNull.null ? nil : cached;
    // Bound first-use compilation even when guest state changes every frame.
    if (pipelines.count >= 32)
        return nil;
    MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = vertex;
    desc.fragmentFunction = fragment;
    desc.vertexDescriptor = layout;
    desc.colorAttachments[0].pixelFormat = color.pixelFormat;
    desc.depthAttachmentPixelFormat = preview ? depth.pixelFormat : MTLPixelFormatInvalid;
    if (draw) {
        apply_color(desc.colorAttachments[0], &draw->color);
        if (draw->depth)
            desc.depthAttachmentPixelFormat = draw->color.attachment;
        if (draw->stencil)
            desc.stencilAttachmentPixelFormat = draw->color.attachment;
    }
    desc.label = @"mac32 live indexed draw";
    NSError *error = nil;
    MTLRenderPipelineReflection *reflection = nil;
    id<MTLRenderPipelineState> state = [current_device newRenderPipelineStateWithDescriptor:desc
                                                                                    options:MTLPipelineOptionArgumentInfo
                                                                                 reflection:&reflection error:&error];
    if (!state || !reflection) {
        NSLog(@"[metal-live] layout %@ rejected: %@", key, error);
        pipelines[key] = NSNull.null;
        return nil;
    }
    NSDictionary *entry = @{@"state": state, @"reflection": reflection};
    pipelines[key] = entry;
    return entry;
}

static BOOL resources_ready(NSArray<MTLArgument *> *arguments, NSDictionary *buffers,
                            NSDictionary *textures, NSDictionary *samplers) {
    for (MTLArgument *arg in arguments) {
        if (!arg.active)
            continue;
        NSNumber *index = @(arg.index);
        if (arg.arrayLength > 1)
            return NO;
        switch (arg.type) {
            case MTLArgumentTypeBuffer:
                if (!buffers[index] || [buffers[index] length] < arg.bufferDataSize)
                    return NO;
                break;
            case MTLArgumentTypeTexture:
                if (arg.textureType != MTLTextureType2D || !textures[index])
                    return NO;
                break;
            case MTLArgumentTypeSampler:
                if (!samplers[index])
                    return NO;
                break;
            default:
                return NO;
        }
    }
    return YES;
}

#ifdef RT32_METAL_GROUPS
static BOOL valid_index_ranges(NSArray<NSNumber *> *ranges, NSUInteger bytes) {
    if (ranges.count < 2 || ranges.count > 8 || bytes % sizeof(uint32_t))
        return NO;
    NSUInteger remaining = bytes / sizeof(uint32_t);
    for (NSNumber *range in ranges) {
        NSUInteger count = range.unsignedIntegerValue;
        if (!count || count % 3 || count > remaining)
            return NO;
        remaining -= count;
    }
    return remaining == 0;
}
#endif

static BOOL render_packet(id<MTLCommandBuffer> commands, NSDictionary *packet, id<MTLTexture> destination) {
    BOOL preview = destination == nil;
    NSDictionary *definition = packet[@"definition"];
    if (!setup(commands.device, definition)) {
        if (!rt32_extended_state())
            disabled = YES;
        return NO;
    }
    if ([packet[@"first"] unsignedIntValue] && [definition[@"scene.vert.metal"] containsString:@"[[vertex_id]]"])
        return NO;
    if (preview && !targets(packet))
        return NO;
    NSMutableDictionary *inputs = [NSMutableDictionary dictionary];
    NSMutableDictionary *constants = [NSMutableDictionary dictionary];
    NSMutableDictionary *textures = [NSMutableDictionary dictionary];
    NSMutableDictionary *samplers = [NSMutableDictionary dictionary];
    NSMutableDictionary *vertex_textures = [NSMutableDictionary dictionary];
    NSMutableDictionary *vertex_samplers = [NSMutableDictionary dictionary];
    MTLVertexDescriptor *layout = [MTLVertexDescriptor vertexDescriptor];
    id<MTLTexture> color = preview ? output : destination;
    NSMutableString *key = [NSMutableString stringWithFormat:@"%lu/%d/", (unsigned long)color.pixelFormat, preview];
    if (!add_streams(packet, layout, inputs, key))
        return NO;
    if (definition) {
        if (!bind_blocks(definition[@"vert"][@"ubos"], packet[@"blocks"], inputs) ||
            !bind_blocks(definition[@"frag"][@"ubos"], packet[@"blocks"], constants) ||
            !add_images(definition[@"vert"][@"textures"], packet[@"material"], vertex_textures, vertex_samplers) ||
            !add_images(definition[@"frag"][@"textures"], packet[@"material"], textures, samplers))
            return NO;
    } else if (!bounds_buffer(packet, inputs))
        return NO;
    RT32DrawState state = {0};
    NSData *encoded = packet[@"drawState"];
    if (encoded) {
        if (preview || encoded.length != sizeof state)
            return NO;
        [encoded getBytes:&state length:sizeof state];
    }
    NSDictionary *entry = pipeline_for([key copy], layout, color, preview, encoded ? &state : NULL);
    MTLRenderPipelineReflection *reflection = entry[@"reflection"];
    if (!entry || !resources_ready(reflection.vertexArguments, inputs, vertex_textures, vertex_samplers) ||
        !resources_ready(reflection.fragmentArguments, constants, textures, samplers))
        return NO;
    id<MTLBuffer> indices = upload(packet[@"indices"]);
    if (!indices)
        return NO;
#ifdef RT32_METAL_GROUPS
    NSArray<NSNumber *> *ranges = packet[@"indexCounts"];
    if (ranges && (preview || !valid_index_ranges(ranges, indices.length)))
        return NO;
#endif
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = color;
    // In the game the destination already contains the earlier draws. Preserve uncovered pixels.
    pass.colorAttachments[0].loadAction = preview ? MTLLoadActionClear : MTLLoadActionLoad;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0.018, 0.032, 0.055, 1);
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    if (preview) {
        pass.depthAttachment.texture = depth;
        pass.depthAttachment.loadAction = MTLLoadActionClear;
        pass.depthAttachment.clearDepth = 1;
        pass.depthAttachment.storeAction = MTLStoreActionDontCare;
    }
    id<MTLDepthStencilState> tests = nil;
    if (state.depth || state.stencil) {
        tests = attach_tests(commands, packet, pass, &state);
        if (!tests)
            return NO;
    }
    id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
    if (!encoder)
        return NO;
    [encoder setRenderPipelineState:entry[@"state"]];
    if (preview)
        [encoder setDepthStencilState:depth_test];
    if (tests)
        [encoder setDepthStencilState:tests];
    if (encoded)
        set_raster(encoder, &state);
    else
        [encoder setCullMode:MTLCullModeNone];
    [encoder setTriangleFillMode:definition ? MTLTriangleFillModeFill : MTLTriangleFillModeLines];
    for (NSNumber *slot in inputs)
        [encoder setVertexBuffer:inputs[slot] offset:0 atIndex:slot.unsignedIntegerValue];
    for (NSNumber *slot in constants)
        [encoder setFragmentBuffer:constants[slot] offset:0 atIndex:slot.unsignedIntegerValue];
    for (NSNumber *slot in vertex_textures) {
        [encoder setVertexTexture:vertex_textures[slot] atIndex:slot.unsignedIntegerValue];
        [encoder setVertexSamplerState:vertex_samplers[slot] atIndex:slot.unsignedIntegerValue];
    }
    for (NSNumber *slot in textures) {
        [encoder setFragmentTexture:textures[slot] atIndex:slot.unsignedIntegerValue];
        [encoder setFragmentSamplerState:samplers[slot] atIndex:slot.unsignedIntegerValue];
    }
#ifdef RT32_METAL_GROUPS
    if (ranges) {
        // Preserve primitive numbering within each draw and bind the shared inputs only once.
        NSUInteger offset = 0;
        for (NSNumber *range in ranges) {
            NSUInteger count = range.unsignedIntegerValue;
            [encoder drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:count
                                indexType:MTLIndexTypeUInt32 indexBuffer:indices indexBufferOffset:offset];
            offset += count * sizeof(uint32_t);
        }
    } else
#endif
    {
        [encoder drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:indices.length / 4
                            indexType:MTLIndexTypeUInt32 indexBuffer:indices indexBufferOffset:0];
    }
    [encoder endEncoding];
    return YES;
}

BOOL rt32_encode_color(id<MTLCommandBuffer> commands, NSDictionary *packet, id<MTLTexture> color) {
    if (!commands || !color || disabled || !packet[@"definition"] ||
        color.width != [packet[@"width"] unsignedIntegerValue] ||
        color.height != [packet[@"height"] unsignedIntegerValue])
        return NO;
    return render_packet(commands, packet, color);
}

id<MTLTexture> rt32_live_encode(id<MTLCommandBuffer> commands, unsigned frame) {
    NSDictionary *packet = pending;
    pending = nil;
    if (packet && [packet[@"frame"] unsignedIntValue] == frame) {
        static BOOL reported;
        if (!render_packet(commands, packet, nil)) {
            static BOOL warned;
            if (!warned)
                fprintf(stderr, "[metal-live] skipped unsupported resources or layout at frame %u\n", frame);
            warned = YES;
            expires = 0;
            return nil;
        }
        expires = frame + [packet[@"interval"] unsignedIntValue];
        if (!reported)
            fprintf(stderr, "[metal-live] encoded indexed preview at frame %u\n", frame);
        reported = YES;
    }
    return frame < expires && commands.device == current_device ? output : nil;
}
