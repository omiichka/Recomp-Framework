// Live indexed preview. All encoding uses the presenter's command queue and render thread.
// The game keeps its own complete GL frame, including any draw mirrored here.
#define GL_SILENCE_DEPRECATION
#import <OpenGL/gl3.h>
#import <simd/simd.h>
#include <math.h>
#import "metal_live.h"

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

static BOOL setup(id<MTLDevice> device, NSDictionary *definition) {
    if (device == current_device && vertex && fragment && depth_test)
        return YES;
    current_device = device;
    pipelines = [NSMutableDictionary dictionary];
    output = nil;
    depth = nil;
    if (definition) {
        NSArray *outputs = definition[@"frag"][@"outputs"];
        if (outputs.count != 1 || ![outputs[0][@"location"] isEqual:@0] ||
            [definition[@"vert"][@"textures"] count])
            return NO;
        vertex = compile_function(definition[@"scene.vert.metal"], @"scene_vert");
        fragment = compile_function(definition[@"scene.frag.metal"], @"scene_frag");
    } else {
        vertex = compile_function(wire_shader, @"inspect_vertex");
        fragment = compile_function(wire_shader, @"inspect_fragment");
    }
    MTLDepthStencilDescriptor *test = [MTLDepthStencilDescriptor new];
    test.depthCompareFunction = MTLCompareFunctionLessEqual;
    test.depthWriteEnabled = YES;
    depth_test = [device newDepthStencilStateWithDescriptor:test];
    return vertex && fragment && depth_test;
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
    return [current_device newBufferWithBytes:bytes.bytes length:bytes.length options:MTLResourceStorageModeShared];
}

// Layout is part of the pipeline key. Vertex attributes use high buffer slots, constant blocks use low ones.
static MTLVertexFormat attribute(NSDictionary *stream, unsigned *stride) {
    unsigned n = [stream[@"components"] unsignedIntValue];
    BOOL norm = [stream[@"normalized"] boolValue];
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
        if (!stride || stride % 4 || bytes.length % stride || format == MTLVertexFormatInvalid)
            return NO;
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
    MTLPixelFormat format = MTLPixelFormatRGBA8Unorm;
    if ([image[@"encoding"] isEqual:@"rgba16f"])
        format = MTLPixelFormatRGBA16Float;
    if ([image[@"encoding"] isEqual:@"srgb8"])
        format = MTLPixelFormatRGBA8Unorm_sRGB;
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
        NSUInteger row = w * (format == MTLPixelFormatRGBA16Float ? 8 : 4);
        if (row * h > bytes.length - cursor)
            return nil;
        [texture replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:level
                     withBytes:(const uint8_t *)bytes.bytes + cursor bytesPerRow:row];
        cursor += row * h;
        w = MAX(1, w / 2);
        h = MAX(1, h / 2);
    }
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
    MTLSamplerDescriptor *desc = [MTLSamplerDescriptor new];
    desc.sAddressMode = s;
    desc.tAddressMode = t;
    GLint min_filter = [sample[@"minFilter"] intValue];
    GLint mag_filter = [sample[@"magFilter"] intValue];
    desc.minFilter = (min_filter & 1) ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    desc.magFilter = mag_filter == GL_LINEAR ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    if (min_filter == GL_LINEAR_MIPMAP_NEAREST || min_filter == GL_NEAREST_MIPMAP_NEAREST)
        desc.mipFilter = MTLSamplerMipFilterNearest;
    if (min_filter == GL_LINEAR_MIPMAP_LINEAR || min_filter == GL_NEAREST_MIPMAP_LINEAR)
        desc.mipFilter = MTLSamplerMipFilterLinear;
    return [current_device newSamplerStateWithDescriptor:desc];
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
        samplers[slot] = sampling(sample);
        if (!textures[slot] || !samplers[slot])
            return NO;
    }
    return YES;
}

static NSDictionary *pipeline_for(NSString *key, MTLVertexDescriptor *layout, id<MTLTexture> color, BOOL preview) {
    // One fixed shader pair, attachment formats, sample count and blend mode per run.
    id cached = pipelines[key];
    if (cached)
        return cached == NSNull.null ? nil : cached;
    if (pipelines.count >= 32)
        return nil;
    MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = vertex;
    desc.fragmentFunction = fragment;
    desc.vertexDescriptor = layout;
    desc.colorAttachments[0].pixelFormat = color.pixelFormat;
    desc.depthAttachmentPixelFormat = preview ? depth.pixelFormat : MTLPixelFormatInvalid;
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

static BOOL render_packet(id<MTLCommandBuffer> commands, NSDictionary *packet, id<MTLTexture> destination) {
    BOOL preview = destination == nil;
    NSDictionary *definition = packet[@"definition"];
    if (!setup(commands.device, definition)) {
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
    MTLVertexDescriptor *layout = [MTLVertexDescriptor vertexDescriptor];
    id<MTLTexture> color = preview ? output : destination;
    NSMutableString *key = [NSMutableString stringWithFormat:@"%lu/%d/", (unsigned long)color.pixelFormat, preview];
    if (!add_streams(packet, layout, inputs, key))
        return NO;
    if (definition) {
        if (!bind_blocks(definition[@"vert"][@"ubos"], packet[@"blocks"], inputs) ||
            !bind_blocks(definition[@"frag"][@"ubos"], packet[@"blocks"], constants) ||
            !add_images(definition[@"frag"][@"textures"], packet[@"material"], textures, samplers))
            return NO;
    } else if (!bounds_buffer(packet, inputs))
        return NO;
    NSDictionary *entry = pipeline_for(key, layout, color, preview);
    MTLRenderPipelineReflection *reflection = entry[@"reflection"];
    if (!entry || !resources_ready(reflection.vertexArguments, inputs, nil, nil) ||
        !resources_ready(reflection.fragmentArguments, constants, textures, samplers))
        return NO;
    id<MTLBuffer> indices = upload(packet[@"indices"]);
    if (!indices)
        return NO;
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
    id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
    if (!encoder)
        return NO;
    [encoder setRenderPipelineState:entry[@"state"]];
    if (preview)
        [encoder setDepthStencilState:depth_test];
    [encoder setCullMode:MTLCullModeNone];
    [encoder setTriangleFillMode:definition ? MTLTriangleFillModeFill : MTLTriangleFillModeLines];
    for (NSNumber *slot in inputs)
        [encoder setVertexBuffer:inputs[slot] offset:0 atIndex:slot.unsignedIntegerValue];
    for (NSNumber *slot in constants)
        [encoder setFragmentBuffer:constants[slot] offset:0 atIndex:slot.unsignedIntegerValue];
    for (NSNumber *slot in textures) {
        [encoder setFragmentTexture:textures[slot] atIndex:slot.unsignedIntegerValue];
        [encoder setFragmentSamplerState:samplers[slot] atIndex:slot.unsignedIntegerValue];
    }
    [encoder drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:indices.length / 4
                        indexType:MTLIndexTypeUInt32 indexBuffer:indices indexBufferOffset:0];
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
