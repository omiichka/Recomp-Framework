// Guest framebuffer coordinates are bottom-up, including the texture rows.
// The presenter is the only place that converts to screen orientation.
typedef struct {
    int sx0, sy0, sx1, sy1;
    int dx0, dy0, dx1, dy1;
    unsigned filter;
} MTBlitRect;

typedef struct {
    int x, y, width, height;
    float transform[4]; // source = destination * scale.xy + offset.zw
} MTBlitRegion;

static BOOL sameAttachment(MTAttachment a, MTAttachment b) {
    return a.name == b.name && a.level == b.level && a.layer == b.layer;
}

static BOOL validSubresource(id<MTLTexture> tex, MTAttachment a) {
    if (!tex || a.level >= tex.mipmapLevelCount)
        return NO;
    if (tex.textureType == MTLTextureType3D)
        return a.layer < MAX(1ul,tex.depth >> a.level);
    if (tex.textureType == MTLTextureTypeCube)
        return a.layer < 6;
    return a.layer < tex.arrayLength;
}

static MTLOrigin blitOrigin(id<MTLTexture> tex, MTAttachment a, NSUInteger x, NSUInteger y) {
    return MTLOriginMake(x,y,tex.textureType == MTLTextureType3D ? a.layer : 0);
}

static NSUInteger blitSlice(id<MTLTexture> tex, MTAttachment a) {
    return tex.textureType == MTLTextureType3D ? 0 : a.layer;
}

static NSString *describeCopy(MTBlitRect r, MTAttachment src, MTAttachment dst, unsigned mask) {
    id<MTLTexture> from = textureOf(src), to = textureOf(dst);
    return [NSString stringWithFormat:
        @"mask=0x%x filter=0x%x src=%u mip=%u layer=%u fmt=%lu %lux%lu x%lu (%d,%d)->(%d,%d) "
         "dst=%u mip=%u layer=%u fmt=%lu %lux%lu x%lu (%d,%d)->(%d,%d)",
        mask,r.filter,src.name,src.level,src.layer,(unsigned long)from.pixelFormat,
        (unsigned long)from.width,(unsigned long)from.height,(unsigned long)from.sampleCount,
        r.sx0,r.sy0,r.sx1,r.sy1,dst.name,dst.level,dst.layer,(unsigned long)to.pixelFormat,
        (unsigned long)to.width,(unsigned long)to.height,(unsigned long)to.sampleCount,
        r.dx0,r.dy0,r.dx1,r.dy1];
}

// Clip the destination without changing the original transform. A negative
// extent on either side reflects the corresponding axis.
static BOOL clipAxis(int s0, int s1, int d0, int d1, int srcSize, int dstSize, int axis,
                     int *begin, int *length, float *slopeOut, float *offsetOut) {
    if (s0 == s1 || d0 == d1)
        return NO;
    double slopeValue = ((double)s1-s0)/((double)d1-d0);
    double offset = s0-d0*slopeValue;
    double a = -offset/slopeValue;
    double b = (srcSize-offset)/slopeValue;
    double lo = MAX(0.0,MAX(MIN(d0,d1),fmin(a,b)));
    double hi = MIN((double)dstSize,MIN(MAX(d0,d1),fmax(a,b)));
    if (scissorTest) {
        lo = MAX(lo,scissor[axis]);
        hi = MIN(hi,(double)scissor[axis]+scissor[axis+2]);
    }
    if (hi <= lo)
        return NO;
    *begin = (int)ceil(lo-0.5);
    *length = (int)ceil(hi-0.5)-*begin;
    *slopeOut = (float)slopeValue;
    *offsetOut = (float)offset;
    return *length > 0;
}

static void rawCopy(id<MTLTexture> from, MTAttachment src, MTLOrigin origin, MTLSize size,
                    id<MTLTexture> to, MTAttachment dst, MTLOrigin dest) {
    id<MTLBlitCommandEncoder> blit = asyncMetal ? textureUploads : nil;
    if (blit) {
        traffic.mergedCopies++;
    } else {
        blit = [batch() blitCommandEncoder];
        if (!blit)
            stopMetal(@"Could not begin texture copy");
        if (asyncMetal)
            textureUploads = blit;
    }
    [blit copyFromTexture:from sourceSlice:blitSlice(from,src) sourceLevel:src.level
             sourceOrigin:origin sourceSize:size toTexture:to destinationSlice:blitSlice(to,dst)
         destinationLevel:dst.level destinationOrigin:dest];
    if (!asyncMetal)
        [blit endEncoding];
}

// Sample exactly one mip and slice. A temporary copy avoids feedback when
// reading and writing the same texture and handles 3D depth planes.
static id<MTLTexture> colorSource(id<MTLTexture> tex, MTAttachment src, id<MTLTexture> dst) {
    if (tex != dst && tex.textureType == MTLTextureType2D && !src.level)
        return tex;
    if (tex != dst && tex.textureType != MTLTextureType3D) {
        id<MTLTexture> view = [tex newTextureViewWithPixelFormat:tex.pixelFormat textureType:MTLTextureType2D
                                          levels:NSMakeRange(src.level,1) slices:NSMakeRange(src.layer,1)];
        if (view)
            return view;
    }
    NSUInteger w = MAX(1ul,tex.width >> src.level), h = MAX(1ul,tex.height >> src.level);
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:tex.pixelFormat
                                                                            width:w height:h mipmapped:NO];
    d.usage = MTLTextureUsageShaderRead;
    d.storageMode = MTLStorageModePrivate;
    id<MTLTexture> copy = [gpu newTextureWithDescriptor:d];
    if (!copy)
        stopMetal(@"Could not allocate a Metal blit snapshot");
    rawCopy(tex,src,blitOrigin(tex,src,0,0),MTLSizeMake(w,h,1),copy,(MTAttachment){0},MTLOriginMake(0,0,0));
    return copy;
}

static id<MTLLibrary> transferLibrary(void) {
    static id<MTLLibrary> library;
    if (library)
        return library;
    NSString *source =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "vertex float4 copyVS(uint i [[vertex_id]]) {\n"
         "    float2 p = float2((i << 1) & 2u, i & 2u);\n"
         "    return float4(p*2.0f-1.0f,0.0f,1.0f);\n"
         "}\n"
         "fragment float4 copyFS(float4 p [[position]], texture2d<float> image [[texture(0)]],\n"
         "                       sampler smp [[sampler(0)]], constant float4 &map [[buffer(0)]]) {\n"
         "    float2 uv = (p.xy * map.xy + map.zw) / float2(image.get_width(),image.get_height());\n"
         "    return image.sample(smp,uv,level(0.0f));\n"
         "}\n"
         "kernel void copyPlane(device const uchar *src [[buffer(0)]], device uchar *dst [[buffer(1)]],\n"
         "                      constant float4 &map [[buffer(2)]], constant uint4 &shape [[buffer(3)]],\n"
         "                      constant uint4 &box [[buffer(4)]], uint2 pos [[thread_position_in_grid]]) {\n"
         "    if (any(pos >= box.zw)) return;\n"
         "    float2 coord = (float2(box.xy + pos) + 0.5f)*map.xy + map.zw;\n"
         "    uint2 xy = uint2(clamp(floor(coord),float2(0),float2(shape.xy)-1.0f));\n"
         "    uint bytes = shape.z;\n"
         "    uint inputOffset = xy.y*shape.w + xy.x*bytes;\n"
         "    uint stride = (box.z*bytes+255u) & ~255u;\n"
         "    uint outputOffset = pos.y*stride + pos.x*bytes;\n"
         "    for (uint j=0; j<bytes; j++) dst[outputOffset+j] = src[inputOffset+j];\n"
         "}\n";
    NSError *issue = nil;
    library = [gpu newLibraryWithSource:source options:nil error:&issue];
    if (!library)
        stopMetal(issue.description ?: @"Failed to compile Metal copy functions");
    return library;
}

static id<MTLRenderPipelineState> transferPipeline(id<MTLTexture> dst) {
    static NSMutableDictionary *cache;
    if (!cache)
        cache = [NSMutableDictionary dictionary];
    NSNumber *key = @(((NSUInteger)dst.pixelFormat << 8) | dst.sampleCount);
    id<MTLRenderPipelineState> result = cache[key];
    if (result)
        return result;
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.label = @"mac32 offscreen color transfer";
    d.vertexFunction = [transferLibrary() newFunctionWithName:@"copyVS"];
    d.fragmentFunction = [transferLibrary() newFunctionWithName:@"copyFS"];
    d.colorAttachments[0].pixelFormat = dst.pixelFormat;
    d.rasterSampleCount = dst.sampleCount;
    NSError *issue = nil;
    result = [gpu newRenderPipelineStateWithDescriptor:d error:&issue];
    if (!result)
        stopMetal(issue.description ?: @"Unable to create color transfer pipeline");
    cache[key] = result;
    stateChanges++;
    return result;
}

static void transferColor(id<MTLTexture> from, MTAttachment src, id<MTLTexture> to, MTAttachment dst,
                          MTBlitRegion region, BOOL linear) {
    static id<MTLSamplerState> samplersForCopy[2];
    unsigned mode = linear ? 1 : 0;
    if (!samplersForCopy[mode]) {
        MTLSamplerDescriptor *s = [MTLSamplerDescriptor new];
        s.sAddressMode = s.tAddressMode = MTLSamplerAddressModeClampToEdge;
        s.minFilter = s.magFilter = linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
        samplersForCopy[mode] = [gpu newSamplerStateWithDescriptor:s];
    }
    id<MTLTexture> image = colorSource(from,src,to);
    id<MTLRenderPipelineState> pipeline = transferPipeline(to);
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    attachPass(pass.colorAttachments[0],dst,NO);
    if (reduceTraffic && !region.x && !region.y &&
        region.width == MAX(1ul, to.width >> dst.level) &&
        region.height == MAX(1ul, to.height >> dst.level))
        pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    id<MTLRenderCommandEncoder> render = [batch() renderCommandEncoderWithDescriptor:pass];
    if (!render)
        stopMetal(@"Could not begin offscreen transfer");
    [render setRenderPipelineState:pipeline];
    [render setScissorRect:(MTLScissorRect){region.x,region.y,region.width,region.height}];
    [render setFragmentTexture:image atIndex:0];
    [render setFragmentSamplerState:samplersForCopy[mode] atIndex:0];
    [render setFragmentBytes:region.transform length:sizeof region.transform atIndex:0];
    [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [render endEncoding];
}

static MTLBlitOption planeOption(id<MTLTexture> tex, unsigned mask) {
    if (tex.pixelFormat != MTLPixelFormatDepth32Float_Stencil8)
        return MTLBlitOptionNone;
    return mask == GL_DEPTH_BUFFER_BIT ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionStencilFromDepthStencil;
}

// Keep packed depth/stencil aspects independent. A depth-only copy must
// preserve the destination stencil, including outside the clipped rectangle.
static void transferPlane(id<MTLTexture> from, MTAttachment src, id<MTLTexture> to, MTAttachment dst,
                          MTBlitRegion region, unsigned mask) {
    static id<MTLComputePipelineState> kernel;
    unsigned bytes = mask == GL_DEPTH_BUFFER_BIT ? 4 : 1;
    unsigned w = MAX(1ul,from.width >> src.level), h = MAX(1ul,from.height >> src.level);
    BOOL scaled = region.transform[0] != 1 || region.transform[1] != 1;
    unsigned srcWidth = scaled ? w : (unsigned)region.width;
    unsigned srcHeight = scaled ? h : (unsigned)region.height;
    unsigned pitch = (srcWidth*bytes+255u)&~255u;
    unsigned outPitch = (region.width*bytes+255u)&~255u;
    NSUInteger x = scaled ? 0 : (NSUInteger)(region.x+region.transform[2]);
    NSUInteger y = scaled ? 0 : (NSUInteger)(region.y+region.transform[3]);
    id<MTLBuffer> data = [gpu newBufferWithLength:(NSUInteger)pitch*srcHeight options:MTLResourceStorageModePrivate];
    if (!data)
        stopMetal(@"Could not allocate plane transfer buffer");
    id<MTLBlitCommandEncoder> blit = [batch() blitCommandEncoder];
    [blit copyFromTexture:from sourceSlice:blitSlice(from,src) sourceLevel:src.level
             sourceOrigin:blitOrigin(from,src,x,y) sourceSize:MTLSizeMake(srcWidth,srcHeight,1)
                 toBuffer:data destinationOffset:0 destinationBytesPerRow:pitch destinationBytesPerImage:0
                  options:planeOption(from,mask)];
    if (scaled) {
        [blit endEncoding];
        if (!kernel) {
            NSError *issue = nil;
            id<MTLFunction> fn = [transferLibrary() newFunctionWithName:@"copyPlane"];
            kernel = [gpu newComputePipelineStateWithFunction:fn error:&issue];
            if (!kernel)
                stopMetal(issue.description ?: @"Failed to create plane transfer pipeline");
        }
        id<MTLBuffer> scaledData = [gpu newBufferWithLength:(NSUInteger)outPitch*region.height
                                                  options:MTLResourceStorageModePrivate];
        if (!scaledData)
            stopMetal(@"Could not allocate scaled depth or stencil buffer");
        unsigned shape[4] = {w,h,bytes,pitch};
        unsigned box[4] = {region.x,region.y,region.width,region.height};
        id<MTLComputeCommandEncoder> compute = [batch() computeCommandEncoder];
        [compute setComputePipelineState:kernel];
        [compute setBuffer:data offset:0 atIndex:0];
        [compute setBuffer:scaledData offset:0 atIndex:1];
        [compute setBytes:region.transform length:sizeof region.transform atIndex:2];
        [compute setBytes:shape length:sizeof shape atIndex:3];
        [compute setBytes:box length:sizeof box atIndex:4];
        [compute dispatchThreadgroups:MTLSizeMake((region.width+7)/8,(region.height+7)/8,1)
               threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [compute endEncoding];
        data = scaledData;
        blit = [batch() blitCommandEncoder];
    }
    [blit copyFromBuffer:data sourceOffset:0 sourceBytesPerRow:outPitch sourceBytesPerImage:0
              sourceSize:MTLSizeMake(region.width,region.height,1) toTexture:to
        destinationSlice:blitSlice(to,dst) destinationLevel:dst.level
       destinationOrigin:blitOrigin(to,dst,region.x,region.y) options:planeOption(to,mask)];
    [blit endEncoding];
}

static id<MTLTexture> resolvePlane(MTAttachment src, unsigned mask) {
    id<MTLTexture> tex = textureOf(src);
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:tex.pixelFormat
                                                                 width:tex.width height:tex.height mipmapped:NO];
    d.usage = MTLTextureUsageRenderTarget;
    d.storageMode = MTLStorageModePrivate;
    id<MTLTexture> single = [gpu newTextureWithDescriptor:d];
    if (!single)
        stopMetal(@"Could not allocate plane resolve texture");
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    MTLRenderPassAttachmentDescriptor *attachment;
    if (mask == GL_DEPTH_BUFFER_BIT)
        attachment = pass.depthAttachment;
    else
        attachment = pass.stencilAttachment;
    attachPass(attachment,src,NO);
    attachment.resolveTexture = single;
    attachment.storeAction = MTLStoreActionStoreAndMultisampleResolve;
    [[batch() renderCommandEncoderWithDescriptor:pass] endEncoding];
    return single;
}

// Equal generations mean a previous bitwise copy already established
// equality. No resource aliasing: either endpoint can be written next.
static BOOL redundantColorCopy(MTAttachment src, MTAttachment dst, MTBlitRegion region,
                               id<MTLTexture> from, id<MTLTexture> to, BOOL raw) {
    MTImage *destination = images[@(dst.name)];
    uint64_t pixels = (uint64_t)region.width * region.height;
    if (raw && !src.level && !dst.level && !src.layer && !dst.layer &&
        from.textureType == MTLTextureType2D && to.textureType == MTLTextureType2D &&
        !region.x && !region.y && !region.transform[2] && !region.transform[3] &&
        region.width == from.width && region.height == from.height &&
        from.width == to.width && from.height == to.height) {
        MTImage *source = images[@(src.name)];
        if (source->colorVersion && source->colorVersion == destination->colorVersion) {
            traffic.skippedBlits++;
            traffic.skippedPixels += pixels;
            return YES;
        }
        destination->colorVersion = source->colorVersion;
    } else {
        changedImage(destination);
    }
    traffic.copiedPixels += pixels;
    return NO;
}

static void copyArea(MTAttachment src, MTAttachment dst, MTBlitRect r, unsigned mask) {
    // Guest blits ignore a missing component on either side. An attached
    // object with no valid storage, on the other hand, needs diagnostics.
    if (!src.name || !dst.name) {
        static unsigned missing;
        if (missing < 3 || getenv("RT32_TRACE_BLIT")) {
            fprintf(stderr,"[metal-blit] missing aspect %s\n",describeCopy(r,src,dst,mask).UTF8String);
            missing++;
        }
        return;
    }
    id<MTLTexture> from = textureOf(src), to = textureOf(dst);
    if (!validSubresource(from,src) || !validSubresource(to,dst))
        stopMetal([@"Blit attachment unavailable: " stringByAppendingString:describeCopy(r,src,dst,mask)]);
    MTBlitRegion region;
    if (!clipAxis(r.sx0,r.sx1,r.dx0,r.dx1,MAX(1ul,from.width>>src.level),MAX(1ul,to.width>>dst.level),
                  0,&region.x,&region.width,&region.transform[0],&region.transform[2]) ||
        !clipAxis(r.sy0,r.sy1,r.dy0,r.dy1,MAX(1ul,from.height>>src.level),MAX(1ul,to.height>>dst.level),
                  1,&region.y,&region.height,&region.transform[1],&region.transform[3]))
        return;
    BOOL color = mask == GL_COLOR_BUFFER_BIT;
    BOOL translated = region.transform[0] == 1 && region.transform[1] == 1;
    if (sameAttachment(src,dst) && translated && !region.transform[2] && !region.transform[3])
        return;
#ifdef RT32_METAL_TEXTURE_LEVELS
    markLevelWritten(images[@(dst.name)], dst.level);
#endif
    BOOL sameFormat = from.pixelFormat == to.pixelFormat;
    BOOL packed = from.pixelFormat == MTLPixelFormatDepth32Float_Stencil8;
    BOOL raw = translated && sameFormat && from != to && (!packed || mask == (GL_DEPTH_BUFFER_BIT|GL_STENCIL_BUFFER_BIT));
    if (reduceTraffic && color && redundantColorCopy(src, dst, region, from, to, raw))
        return;
    const char *route = raw ? "copy" : color ? "render" : "plane";
    static int trace = -1;
    static unsigned reports[3];
    if (trace < 0)
        trace = getenv("RT32_TRACE_BLIT") != NULL;
    unsigned group = raw ? 0 : color ? 1 : 2;
    if (reports[group] < 6 || trace) {
        reports[group]++;
        fprintf(stderr,"[metal-blit] %s %s\n",route,describeCopy(r,src,dst,mask).UTF8String);
    }
    if (to.sampleCount > 1 && (!raw || from.sampleCount != to.sampleCount) && !color)
        stopMetal([@"Multisample plane destination: " stringByAppendingString:describeCopy(r,src,dst,mask)]);
    if (from.sampleCount > 1 && (!raw || to.sampleCount == 1)) {
        from = color ? resolvedColor(src) : resolvePlane(src,mask);
        src.level = src.layer = 0;
    }
    if (raw && from.sampleCount == to.sampleCount) {
        NSUInteger x = (NSUInteger)(region.x+region.transform[2]);
        NSUInteger y = (NSUInteger)(region.y+region.transform[3]);
        rawCopy(from,src,blitOrigin(from,src,x,y),MTLSizeMake(region.width,region.height,1),
                to,dst,blitOrigin(to,dst,region.x,region.y));
    } else if (color) {
        if (!(to.usage & MTLTextureUsageRenderTarget))
            stopMetal([@"Not a renderable blit target: " stringByAppendingString:describeCopy(r,src,dst,mask)]);
        transferColor(from,src,to,dst,region,r.filter == GL_LINEAR);
    } else
        transferPlane(from,src,to,dst,region,mask);
}

ENTRY(BlitFramebuffer) {
    endPass();
    MTBlitRect r = {(int)ARG(0),(int)ARG(1),(int)ARG(2),(int)ARG(3),
                    (int)ARG(4),(int)ARG(5),(int)ARG(6),(int)ARG(7),ARG(9)};
    if (r.sx0 == r.sx1 || r.sy0 == r.sy1 || r.dx0 == r.dx1 || r.dy0 == r.dy1)
        return;
    MTAttachment source = colorAt(readTarget,readTarget->read);
    unsigned mask = ARG(8);
    if (drawTarget == windowTarget && readTarget != windowTarget && mask == GL_COLOR_BUFFER_BIT &&
        source.name && drawTarget->draw[0] == 0) {
        id<MTLTexture> image = textureOf(source);
        int w = abs(r.dx1-r.dx0), h = abs(r.dy1-r.dy0);
        BOOL full = !source.level && !source.layer && MIN(r.sx0,r.sx1) == 0 && MIN(r.sy0,r.sy1) == 0 &&
                    MAX(r.sx0,r.sx1) == image.width && MAX(r.sy0,r.sy1) == image.height &&
                    MIN(r.dx0,r.dx1) == 0 && MIN(r.dy0,r.dy1) == 0 &&
                    (image.textureType == MTLTextureType2D || image.textureType == MTLTextureType2DMultisample);
        if (full && (!scissorTest || (scissor[0] <= 0 && scissor[1] <= 0 &&
                                     scissor[0]+scissor[2] >= w && scissor[1]+scissor[3] >= h))) {
            resizeWindowImage(w,h);
            outputImage = resolvedColor(source);
            flipX = (r.sx1 < r.sx0) != (r.dx1 < r.dx0);
            flipY = (r.sy1 < r.sy0) == (r.dy1 < r.dy0);
            linearFilter = r.filter == GL_LINEAR;
            return;
        }
    }
    if (mask & GL_COLOR_BUFFER_BIT) {
        if (drawTarget == windowTarget)
            outputImage = nil;
        for (int i = 0; i < 8; i++)
            if (drawTarget->draw[i] >= 0)
                copyArea(source,colorAt(drawTarget,drawTarget->draw[i]),r,GL_COLOR_BUFFER_BIT);
    }
    unsigned both = GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT;
    MTAttachment z = readTarget->depth, outZ = drawTarget->depth;
    if ((mask & both) == both && sameAttachment(z,readTarget->stencil) &&
        sameAttachment(outZ,drawTarget->stencil) && z.name && outZ.name && z.name != outZ.name &&
        textureOf(z).pixelFormat == MTLPixelFormatDepth32Float_Stencil8 &&
        textureOf(outZ).pixelFormat == MTLPixelFormatDepth32Float_Stencil8 &&
        textureOf(z).sampleCount == textureOf(outZ).sampleCount &&
        (int64_t)r.sx1-r.sx0 == (int64_t)r.dx1-r.dx0 && (int64_t)r.sy1-r.sy0 == (int64_t)r.dy1-r.dy0) {
        copyArea(z,outZ,r,both);
        return;
    }
    if (mask & GL_DEPTH_BUFFER_BIT)
        copyArea(z,outZ,r,GL_DEPTH_BUFFER_BIT);
    if (mask & GL_STENCIL_BUFFER_BIT)
        copyArea(readTarget->stencil,drawTarget->stencil,r,GL_STENCIL_BUFFER_BIT);
}
