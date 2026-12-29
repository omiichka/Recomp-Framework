typedef struct {
    GLenum func, fail, zfail, pass;
    unsigned readMask, writeMask, ref;
} MTStencil;
typedef struct {
    BOOL enabled, writable, stencil;
    GLenum func;
    MTStencil front, back;
} MTDepth;
typedef struct {
    BOOL enabled;
    unsigned mask;
    GLenum src, dst, srcA, dstA, eq, eqA;
} MTBlend;
typedef struct {
    MTLPixelFormat colors[8], depth, stencil;
    MTBlend blend[8];
    MTAttribute attrs[16];
    unsigned samples;
} MTPipelineKey;
static MTDepth depthState;
static MTBlend blend[8];
static float blendColor[4], bias, slope;
static BOOL scissorTest, cullTest, offsetFill;
static int scissor[4];
static GLenum face = GL_BACK, winding = GL_CCW, fill = GL_FILL;
static MTLViewport viewport = {0,0,1280,720,0,1};
static MTLClearColor clearColor;
static double clearDepth = 1;
static GLuint clearStencil;

static id<MTLTexture> textureOf(MTAttachment a) {
    MTImage *im = images[@(a.name)];
    return im ? im->tex : nil;
}
static MTAttachment colorAt(MTTarget *t, int i) {
    if (i < 0 || i >= 8)
        return (MTAttachment){0};
    return t->colors[i];
}
static void resizeWindowImage(unsigned w, unsigned h) {
    if (w < 1 || h < 1 || w > 16384 || h > 16384)
        return;
    if (gl_engine_w == (int)w && gl_engine_h == (int)h)
        return;
    gl_engine_w = w;
    gl_engine_h = h;
    allocateImage(objectFor(images,windowTarget->colors[0].name), GL_TEXTURE_2D,GL_RGBA8,w,h,1,1);
    allocateImage(objectFor(images,windowTarget->depth.name), GL_RENDERBUFFER,GL_DEPTH24_STENCIL8,w,h,1,1);
}
static void attachPass(MTLRenderPassAttachmentDescriptor *d, MTAttachment a, BOOL clear) {
    d.texture = textureOf(a);
    d.level = a.level;
    if (d.texture.textureType == MTLTextureType3D)
        d.depthPlane = a.layer;
    else
        d.slice = a.layer;
    d.loadAction = clear ? MTLLoadActionClear : MTLLoadActionLoad;
    d.storeAction = MTLStoreActionStore;
}
static id<MTLBuffer> visibility;
static GLuint currentQuery;
static unsigned passWidth, passHeight;
static void startPass(unsigned colorBits, BOOL z, BOOL stencil) {
    if (encoder)
        return;
    MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];
    d.visibilityResultBuffer = visibility;
    MTAttachment extent = drawTarget->depth;
    for (unsigned i = 0; i < 8; i++) {
        MTAttachment a = colorAt(drawTarget,drawTarget->draw[i]);
        if (!a.name)
            continue;
        extent = a;
        attachPass(d.colorAttachments[i],a,(colorBits & (1u<<i)) != 0);
        d.colorAttachments[i].clearColor = clearColor;
    }
    if (drawTarget->depth.name) {
        attachPass(d.depthAttachment,drawTarget->depth,z);
        d.depthAttachment.clearDepth = clearDepth;
    }
    if (drawTarget->stencil.name) {
        attachPass(d.stencilAttachment,drawTarget->stencil,stencil);
        d.stencilAttachment.clearStencil = clearStencil;
    }
    id<MTLTexture> target = textureOf(extent);
    if (!target)
        stopMetal(@"Render pass has no attachment");
    passWidth = MAX(1ul,target.width >> extent.level);
    passHeight = MAX(1ul,target.height >> extent.level);
    encoder = [batch() renderCommandEncoderWithDescriptor:d];
    if (!encoder)
        stopMetal(@"Failed to start render pass");
    if (visibility)
        [encoder setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:0];
}
static void clearAttachments(unsigned colors, BOOL depth, BOOL stencil) {
    endPass();
    startPass(colors,depth,stencil);
    clears++;
}
ENTRY(ClearColor) { clearColor = MTLClearColorMake(ARGF(0),ARGF(1),ARGF(2),ARGF(3)); }
ENTRY(ClearDepth) { clearDepth = ARGD(0); }
ENTRY(ClearStencil) { clearStencil = ARG(0); }
ENTRY(Clear) {
    clearAttachments(ARG(0)&GL_COLOR_BUFFER_BIT ? 255 : 0, (ARG(0)&GL_DEPTH_BUFFER_BIT) && depthState.writable,
                     (ARG(0)&GL_STENCIL_BUFFER_BIT) != 0);
}
ENTRY(ClearBufferfv) {
    float *v = G2H(ARG(2));
    MTLClearColor old = clearColor;
    double z = clearDepth;
    if (ARG(0) == GL_COLOR)
        clearColor = MTLClearColorMake(v[0],v[1],v[2],v[3]);
    else
        clearDepth = v[0];
    clearAttachments(ARG(0) == GL_COLOR ? 1u<<(ARG(1)&7) : 0,ARG(0) == GL_DEPTH,NO);
    clearColor = old;
    clearDepth = z;
}
ENTRY(ClearBufferfi) {
    double z = clearDepth;
    unsigned st = clearStencil;
    clearDepth = ARGF(2);
    clearStencil = ARG(3);
    clearAttachments(0,YES,YES);
    clearDepth = z;
    clearStencil = st;
}
ENTRY(ClearBufferiv) {
    unsigned st = clearStencil;
    clearStencil = rd32(ARG(2));
    clearAttachments(0,NO,YES);
    clearStencil = st;
}

ENTRY(Viewport) {
    viewport.originX = (int)ARG(0);
    viewport.originY = (int)ARG(1);
    viewport.width = ARG(2);
    viewport.height = ARG(3);
    if (drawTarget == windowTarget && !ARG(0) && !ARG(1))
        resizeWindowImage(ARG(2),ARG(3));
}
ENTRY(Scissor) {
    for (int i = 0; i < 4; i++)
        scissor[i] = (int)ARG(i);
}
ENTRY(DepthRange) {
    viewport.znear = ARGD(0);
    viewport.zfar = ARGD(2);
}
ENTRY(DepthMask) { depthState.writable = ARG(0) != 0; }
ENTRY(DepthFunc) { depthState.func = ARG(0); }
ENTRY(FrontFace) { winding = ARG(0); }
ENTRY(CullFace) { face = ARG(0); }
ENTRY(PolygonMode) { fill = ARG(1); }
ENTRY(PolygonOffset) {
    slope = ARGF(0);
    bias = ARGF(1);
}
static void enable(GLenum token, BOOL on, int index) {
    switch (token) {
    case GL_DEPTH_TEST: depthState.enabled = on; break;
    case GL_STENCIL_TEST: depthState.stencil = on; break;
    case GL_SCISSOR_TEST: scissorTest = on; break;
    case GL_CULL_FACE: cullTest = on; break;
    case GL_POLYGON_OFFSET_FILL: offsetFill = on; break;
    case GL_BLEND:
        for (int i = 0; i < 8; i++)
            if (index < 0 || index == i)
                blend[i].enabled = on;
        break;
    }
}
ENTRY(Enable) { enable(ARG(0),YES,-1); }
ENTRY(Disable) { enable(ARG(0),NO,-1); }
ENTRY(Enablei) { enable(ARG(0),YES,ARG(1)); }
ENTRY(Disablei) { enable(ARG(0),NO,ARG(1)); }
static unsigned colorMask(CPU *c,unsigned start) {
    return (ARG(start) ? MTLColorWriteMaskRed : 0) | (ARG(start+1) ? MTLColorWriteMaskGreen : 0) |
           (ARG(start+2) ? MTLColorWriteMaskBlue : 0) | (ARG(start+3) ? MTLColorWriteMaskAlpha : 0);
}
ENTRY(ColorMask) {
    for (int i = 0; i < 8; i++)
        blend[i].mask = colorMask(c,0);
}
ENTRY(ColorMaski) {
    if (ARG(0) < 8)
        blend[ARG(0)].mask = colorMask(c,1);
}
ENTRY(BlendColor) {
    for (int i = 0; i < 4; i++)
        blendColor[i] = ARGF(i);
}
static void factors(GLenum s,GLenum d,GLenum sa,GLenum da) {
    for (int i = 0; i < 8; i++) {
        blend[i].src = s;
        blend[i].dst = d;
        blend[i].srcA = sa;
        blend[i].dstA = da;
    }
}
ENTRY(BlendFunc) { factors(ARG(0),ARG(1),ARG(0),ARG(1)); }
ENTRY(BlendFuncSeparate) { factors(ARG(0),ARG(1),ARG(2),ARG(3)); }
static void equations(GLenum rgb, GLenum a) {
    for (int i = 0; i < 8; i++) {
        blend[i].eq = rgb;
        blend[i].eqA = a;
    }
}
ENTRY(BlendEquation) { equations(ARG(0),ARG(0)); }
ENTRY(BlendEquationSeparate) { equations(ARG(0),ARG(1)); }
static MTLBlendOperation equation(GLenum token) {
    switch (token) {
    case GL_FUNC_SUBTRACT: return MTLBlendOperationSubtract;
    case GL_FUNC_REVERSE_SUBTRACT: return MTLBlendOperationReverseSubtract;
    case GL_MIN: return MTLBlendOperationMin;
    case GL_MAX: return MTLBlendOperationMax;
    default: return MTLBlendOperationAdd;
    }
}
static MTLBlendFactor factor(GLenum token) {
    switch (token) {
    case GL_ZERO: return MTLBlendFactorZero;
    case GL_ONE: return MTLBlendFactorOne;
    case GL_SRC_ALPHA: return MTLBlendFactorSourceAlpha;
    case GL_ONE_MINUS_SRC_ALPHA: return MTLBlendFactorOneMinusSourceAlpha;
    case GL_SRC_COLOR: return MTLBlendFactorSourceColor;
    case GL_ONE_MINUS_SRC_COLOR: return MTLBlendFactorOneMinusSourceColor;
    case GL_DST_ALPHA: return MTLBlendFactorDestinationAlpha;
    case GL_ONE_MINUS_DST_ALPHA: return MTLBlendFactorOneMinusDestinationAlpha;
    case GL_DST_COLOR: return MTLBlendFactorDestinationColor;
    case GL_ONE_MINUS_DST_COLOR: return MTLBlendFactorOneMinusDestinationColor;
    case GL_SRC_ALPHA_SATURATE: return MTLBlendFactorSourceAlphaSaturated;
    case GL_CONSTANT_ALPHA: return MTLBlendFactorBlendAlpha;
    case GL_ONE_MINUS_CONSTANT_ALPHA: return MTLBlendFactorOneMinusBlendAlpha;
    case GL_CONSTANT_COLOR: return MTLBlendFactorBlendColor;
    case GL_ONE_MINUS_CONSTANT_COLOR: return MTLBlendFactorOneMinusBlendColor;
    default: stopMetal(@"Unknown blend factor");
    }
}
static void stencilTest(GLenum side, GLenum func, unsigned ref, unsigned mask) {
    for (int i = 0; i < 2; i++) {
        if (side == (i ? GL_FRONT : GL_BACK))
            continue;
        MTStencil *s = i ? &depthState.back : &depthState.front;
        s->func = func;
        s->ref = ref;
        s->readMask = mask;
    }
}
static void stencilOps(GLenum side, GLenum fail, GLenum zfail, GLenum pass) {
    for (int i = 0; i < 2; i++) {
        if (side == (i ? GL_FRONT : GL_BACK))
            continue;
        MTStencil *s = i ? &depthState.back : &depthState.front;
        s->fail = fail;
        s->zfail = zfail;
        s->pass = pass;
    }
}
ENTRY(StencilFunc) { stencilTest(GL_FRONT_AND_BACK,ARG(0),ARG(1),ARG(2)); }
ENTRY(StencilFuncSeparate) { stencilTest(ARG(0),ARG(1),ARG(2),ARG(3)); }
ENTRY(StencilFuncSeparateATI) {
    stencilTest(GL_FRONT,ARG(0),ARG(2),ARG(3));
    stencilTest(GL_BACK,ARG(1),ARG(2),ARG(3));
}
ENTRY(StencilMask) { depthState.front.writeMask = depthState.back.writeMask = ARG(0); }
ENTRY(StencilOp) { stencilOps(GL_FRONT_AND_BACK,ARG(0),ARG(1),ARG(2)); }
ENTRY(StencilOpSeparate) { stencilOps(ARG(0),ARG(1),ARG(2),ARG(3)); }
static MTLStencilOperation operation(GLenum op) {
    switch (op) {
    case GL_ZERO: return MTLStencilOperationZero;
    case GL_REPLACE: return MTLStencilOperationReplace;
    case GL_INCR: return MTLStencilOperationIncrementClamp;
    case GL_DECR: return MTLStencilOperationDecrementClamp;
    case GL_INVERT: return MTLStencilOperationInvert;
    case GL_INCR_WRAP: return MTLStencilOperationIncrementWrap;
    case GL_DECR_WRAP: return MTLStencilOperationDecrementWrap;
    default: return MTLStencilOperationKeep;
    }
}
static MTLStencilDescriptor *stencilDescriptor(MTStencil s) {
    MTLStencilDescriptor *d = [MTLStencilDescriptor new];
    d.stencilCompareFunction = compareFunction(s.func);
    d.stencilFailureOperation = operation(s.fail);
    d.depthFailureOperation = operation(s.zfail);
    d.depthStencilPassOperation = operation(s.pass);
    d.readMask = s.readMask;
    d.writeMask = s.writeMask;
    return d;
}
static id<MTLDepthStencilState> currentDepth(void) {
    MTDepth state = depthState;
    state.enabled &= drawTarget->depth.name != 0;
    state.stencil &= drawTarget->stencil.name != 0;
    state.front.ref = state.back.ref = 0;
    NSData *key = [NSData dataWithBytes:&state length:sizeof state];
    id<MTLDepthStencilState> cached = depthStates[key];
    if (cached)
        return cached;
    MTLDepthStencilDescriptor *desc = [MTLDepthStencilDescriptor new];
    desc.depthCompareFunction = state.enabled ? compareFunction(state.func) : MTLCompareFunctionAlways;
    desc.depthWriteEnabled = state.enabled && state.writable;
    if (state.stencil) {
        desc.frontFaceStencil = stencilDescriptor(state.front);
        desc.backFaceStencil = stencilDescriptor(state.back);
    }
    cached = [gpu newDepthStencilStateWithDescriptor:desc];
    depthStates[key] = cached;
    return cached;
}

static unsigned elementBytes(MTAttribute a) {
    if (a.count == GL_BGRA)
        return 4;
    switch (a.type) {
    case GL_BYTE: case GL_UNSIGNED_BYTE: return a.count;
    case GL_SHORT: case GL_UNSIGNED_SHORT: case GL_HALF_FLOAT: return a.count*2;
    case GL_INT_2_10_10_10_REV: case GL_UNSIGNED_INT_2_10_10_10_REV: return 4;
    default: return a.count*4;
    }
}
static MTLVertexFormat vertexFormat(MTAttribute a) {
    if (a.count == GL_BGRA && a.type == GL_UNSIGNED_BYTE)
        return MTLVertexFormatUChar4Normalized_BGRA;
    if (a.count < 1 || a.count > 4)
        stopMetal(@"Unsupported attribute width");
    if (a.count == 1) {
        switch (a.type) {
        case GL_FLOAT: return MTLVertexFormatFloat;
        case GL_HALF_FLOAT: return MTLVertexFormatHalf;
        case GL_UNSIGNED_INT: return MTLVertexFormatUInt;
        case GL_INT: return MTLVertexFormatInt;
        case GL_UNSIGNED_BYTE: return a.normalized ? MTLVertexFormatUCharNormalized : MTLVertexFormatUChar;
        case GL_BYTE: return a.normalized ? MTLVertexFormatCharNormalized : MTLVertexFormatChar;
        case GL_UNSIGNED_SHORT: return a.normalized ? MTLVertexFormatUShortNormalized : MTLVertexFormatUShort;
        case GL_SHORT: return a.normalized ? MTLVertexFormatShortNormalized : MTLVertexFormatShort;
        }
    }
    unsigned n = a.count-2;
    switch (a.type) {
    case GL_FLOAT: return MTLVertexFormatFloat2+n;
    case GL_HALF_FLOAT: return MTLVertexFormatHalf2+n;
    case GL_INT: return MTLVertexFormatInt2+n;
    case GL_UNSIGNED_INT: return MTLVertexFormatUInt2+n;
    case GL_SHORT: return (a.normalized ? MTLVertexFormatShort2Normalized : MTLVertexFormatShort2)+n;
    case GL_UNSIGNED_SHORT: return (a.normalized ? MTLVertexFormatUShort2Normalized : MTLVertexFormatUShort2)+n;
    case GL_BYTE: return (a.normalized ? MTLVertexFormatChar2Normalized : MTLVertexFormatChar2)+n;
    case GL_UNSIGNED_BYTE: return (a.normalized ? MTLVertexFormatUChar2Normalized : MTLVertexFormatUChar2)+n;
    case GL_INT_2_10_10_10_REV: return MTLVertexFormatInt1010102Normalized;
    case GL_UNSIGNED_INT_2_10_10_10_REV: return MTLVertexFormatUInt1010102Normalized;
    default: stopMetal([NSString stringWithFormat:@"Vertex type 0x%x",a.type]);
    }
}
static id<MTLRenderPipelineState> currentPipeline(void) {
    MTPipelineKey key = {0};
    key.depth = textureOf(drawTarget->depth).pixelFormat;
    key.stencil = textureOf(drawTarget->stencil).pixelFormat;
    key.samples = textureOf(drawTarget->depth).sampleCount;
    for (int i = 0; i < 8; i++) {
        id<MTLTexture> tex = textureOf(colorAt(drawTarget,drawTarget->draw[i]));
        if (tex) {
            key.colors[i] = tex.pixelFormat;
            key.blend[i] = blend[i];
            key.samples = tex.sampleCount;
        }
    }
    // Buffer identifiers and full stream offsets are dynamic, not PSO state.
    for (NSDictionary *input in program->stages[0][@"inputs"]) {
        unsigned loc = [input[@"location"] unsignedIntValue];
        if (loc >= 16)
            stopMetal(@"Vertex layout exceeds 16 inputs");
        unsigned guest = [program->attributes[input[@"name"]] unsignedIntValue];
        MTAttribute a = *attribute(guest);
        if (!a.enabled) {
            a.count = 4;
            a.type = GL_FLOAT;
            a.stride = 16;
            a.offset = 0;
        }
        if (!a.stride)
            a.stride = elementBytes(a);
        a.buffer = 0;
        a.offset %= 4;
        key.attrs[loc] = a;
    }
    NSData *lookup = [NSData dataWithBytes:&key length:sizeof key];
    id<MTLRenderPipelineState> cached = program->pipelines[lookup];
    if (cached)
        return cached;
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = program->functions[0];
    d.fragmentFunction = program->functions[1];
    d.depthAttachmentPixelFormat = key.depth;
    d.stencilAttachmentPixelFormat = key.stencil;
    d.rasterSampleCount = MAX(1u,key.samples);
    for (unsigned i = 0; i < 8; i++) {
        if (!key.colors[i])
            continue;
        MTLRenderPipelineColorAttachmentDescriptor *a = d.colorAttachments[i];
        MTBlend b = key.blend[i];
        a.pixelFormat = key.colors[i];
        a.writeMask = b.mask;
        a.blendingEnabled = b.enabled;
        a.rgbBlendOperation = equation(b.eq);
        a.alphaBlendOperation = equation(b.eqA);
        a.sourceRGBBlendFactor = factor(b.src);
        a.destinationRGBBlendFactor = factor(b.dst);
        a.sourceAlphaBlendFactor = factor(b.srcA);
        a.destinationAlphaBlendFactor = factor(b.dstA);
    }
    MTLVertexDescriptor *v = [MTLVertexDescriptor vertexDescriptor];
    for (unsigned i = 0; i < 16; i++) {
        MTAttribute a = key.attrs[i];
        if (!a.count)
            continue;
        v.attributes[i].format = vertexFormat(a);
        v.attributes[i].offset = a.offset;
        v.attributes[i].bufferIndex = 15+i;
        v.layouts[15+i].stride = a.stride;
        v.layouts[15+i].stepFunction = !a.enabled ? MTLVertexStepFunctionConstant :
                                        a.divisor ? MTLVertexStepFunctionPerInstance : MTLVertexStepFunctionPerVertex;
        v.layouts[15+i].stepRate = a.enabled ? MAX(1u,a.divisor) : 0;
    }
    d.vertexDescriptor = v;
    NSError *issue = nil;
    cached = [gpu newRenderPipelineStateWithDescriptor:d error:&issue];
    if (!cached)
        stopMetal(issue.description);
    program->pipelines[lookup] = cached;
    stateChanges++;
    return cached;
}

static MTLPrimitiveType primitive(GLenum mode) {
    switch (mode) {
    case GL_TRIANGLES: return MTLPrimitiveTypeTriangle;
    case GL_TRIANGLE_STRIP: return MTLPrimitiveTypeTriangleStrip;
    case GL_LINES: return MTLPrimitiveTypeLine;
    case GL_LINE_STRIP: return MTLPrimitiveTypeLineStrip;
    case GL_POINTS: return MTLPrimitiveTypePoint;
    default: stopMetal([NSString stringWithFormat:@"Primitive 0x%x",mode]);
    }
}

static void draw(GLenum mode,unsigned first,unsigned count,GLenum type,unsigned offset,int base,unsigned instances) {
    if (!instances || !count || !viewport.width || !viewport.height || (cullTest && face == GL_FRONT_AND_BACK))
        return;
    if (!program || !program->generation)
        stopMetal(@"Draw without a linked vertex/fragment program");
    @autoreleasepool {
        // Upload pending ranges before the render encoder is opened.
        for (NSDictionary *input in program->stages[0][@"inputs"]) {
            MTAttribute a = *attribute([program->attributes[input[@"name"]] unsignedIntValue]);
            if (a.enabled)
                freeze(buffers[@(a.buffer)]);
        }
        if (type)
            freeze(buffers[@(vao->indices)]);
        for (int stage = 0; stage < 2; stage++)
            for (NSDictionary *block in program->stages[stage][@"ubos"]) {
                NSNumber *index = program->blockIndices[block[@"name"]];
                if (index)
                    freeze(buffers[@(uniformPoints[program->bufferPoints[index.unsignedIntValue]])]);
            }
        startPass(0,NO,NO);
        int x = scissorTest ? MAX(scissor[0],0) : 0;
        int y = scissorTest ? MAX(scissor[1],0) : 0;
        int r = scissorTest ? MIN((int)passWidth,scissor[0]+scissor[2]) : (int)passWidth;
        int b = scissorTest ? MIN((int)passHeight,scissor[1]+scissor[3]) : (int)passHeight;
        if (r <= x || b <= y)
            return;
        [encoder setRenderPipelineState:currentPipeline()];
        [encoder setViewport:viewport];
        [encoder setScissorRect:(MTLScissorRect){x,y,r-x,b-y}];
        [encoder setCullMode:!cullTest ? MTLCullModeNone : face == GL_BACK ? MTLCullModeBack : MTLCullModeFront];
        [encoder setFrontFacingWinding:winding == GL_CCW ? MTLWindingClockwise : MTLWindingCounterClockwise];
        [encoder setTriangleFillMode:fill == GL_LINE ? MTLTriangleFillModeLines : MTLTriangleFillModeFill];
        [encoder setDepthStencilState:currentDepth()];
        [encoder setDepthBias:offsetFill ? bias : 0 slopeScale:offsetFill ? slope : 0 clamp:0];
        [encoder setStencilFrontReferenceValue:depthState.front.ref backReferenceValue:depthState.back.ref];
        [encoder setBlendColorRed:blendColor[0] green:blendColor[1] blue:blendColor[2] alpha:blendColor[3]];
        for (NSDictionary *input in program->stages[0][@"inputs"]) {
            unsigned loc = [input[@"location"] unsignedIntValue];
            MTAttribute a = *attribute([program->attributes[input[@"name"]] unsignedIntValue]);
            if (!a.enabled) {
                const float neutral[4] = {0,0,0,1};
                [encoder setVertexBytes:neutral length:16 atIndex:15+loc];
                continue;
            }
            id<MTLBuffer> data = freeze(buffers[@(a.buffer)]);
            if (!data || a.offset >= data.length)
                stopMetal([NSString stringWithFormat:@"Missing vertex buffer for %@",input[@"name"]]);
            [encoder setVertexBuffer:data offset:a.offset & ~3u atIndex:15+loc];
        }
        bindStage(0);
        bindStage(1);
        if (type) {
            if (type != GL_UNSIGNED_SHORT && type != GL_UNSIGNED_INT)
                stopMetal(@"Unsupported index type");
            unsigned stride = type == GL_UNSIGNED_SHORT ? 2 : 4;
            MTGuestBuffer *ib = buffers[@(vao->indices)];
            if (!ib || count > UINT32_MAX/stride)
                stopMetal(@"Invalid index buffer");
            checkRange(ib,offset,count*stride);
            MTLIndexType it = stride == 2 ? MTLIndexTypeUInt16 : MTLIndexTypeUInt32;
            id<MTLBuffer> indexData = freeze(ib);
            if (offset & 3) {
                indexData = [gpu newBufferWithBytes:G2H(ib->address+offset) length:count*stride
                                options:MTLResourceStorageModeShared];
                offset = 0;
            }
            [encoder drawIndexedPrimitives:primitive(mode) indexCount:count indexType:it indexBuffer:indexData
                     indexBufferOffset:offset instanceCount:instances baseVertex:base baseInstance:0];
        } else
            [encoder drawPrimitives:primitive(mode) vertexStart:first vertexCount:count instanceCount:instances];
        draws++;
    }
}
ENTRY(DrawArrays) { draw(ARG(0),ARG(1),ARG(2),0,0,0,1); }
ENTRY(DrawArraysInstancedARB) { draw(ARG(0),ARG(1),ARG(2),0,0,0,ARG(3)); }
ENTRY(DrawElementsBaseVertex) { draw(ARG(0),0,ARG(1),ARG(2),ARG(3),(int)ARG(4),1); }
ENTRY(DrawElementsInstancedARB) { draw(ARG(0),0,ARG(1),ARG(2),ARG(3),0,ARG(4)); }
ENTRY(DrawElementsInstancedBaseVertex) { draw(ARG(0),0,ARG(1),ARG(2),ARG(3),(int)ARG(5),ARG(4)); }
ENTRY(DrawRangeElements) { draw(ARG(0),0,ARG(3),ARG(4),ARG(5),0,1); }
ENTRY(DrawRangeElementsBaseVertex) { draw(ARG(0),0,ARG(3),ARG(4),ARG(5),(int)ARG(6),1); }


static id<MTLTexture> resolvedColor(MTAttachment a) {
    id<MTLTexture> tex = textureOf(a);
    if (!tex)
        stopMetal(@"No color source to resolve");
    if (tex.sampleCount <= 1)
        return tex;
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:tex.pixelFormat
                                                                 width:tex.width height:tex.height mipmapped:NO];
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    d.storageMode = MTLStorageModePrivate;
    id<MTLTexture> result = [gpu newTextureWithDescriptor:d];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    attachPass(pass.colorAttachments[0],a,NO);
    pass.colorAttachments[0].resolveTexture = result;
    pass.colorAttachments[0].storeAction = MTLStoreActionStoreAndMultisampleResolve;
    [[batch() renderCommandEncoderWithDescriptor:pass] endEncoding];
    return result;
}

static void copyArea(MTAttachment src, MTAttachment dst, CPU *c, BOOL color) {
    id<MTLTexture> from = color ? resolvedColor(src) : textureOf(src);
    id<MTLTexture> to = textureOf(dst);
    int sx = (int)ARG(0), sy = (int)ARG(1), dx = (int)ARG(4), dy = (int)ARG(5);
    int width = (int)ARG(2)-sx, height = (int)ARG(3)-sy;
    if (!from || !to || width <= 0 || height <= 0 || (int)ARG(6)-dx != width || (int)ARG(7)-dy != height ||
        from.pixelFormat != to.pixelFormat || from.sampleCount != to.sampleCount)
        stopMetal(@"Unsupported offscreen blit conversion");
    id<MTLBlitCommandEncoder> blit = [batch() blitCommandEncoder];
    [blit copyFromTexture:from sourceSlice:src.layer sourceLevel:src.level sourceOrigin:MTLOriginMake(sx,sy,0)
               sourceSize:MTLSizeMake(width,height,1) toTexture:to destinationSlice:dst.layer
         destinationLevel:dst.level destinationOrigin:MTLOriginMake(dx,dy,0)];
    [blit endEncoding];
}
ENTRY(BlitFramebuffer) {
    endPass();
    MTAttachment source = colorAt(readTarget,readTarget->read);
    if (drawTarget == windowTarget && readTarget != windowTarget && ARG(8) == GL_COLOR_BUFFER_BIT) {
        int w = abs((int)ARG(6)-(int)ARG(4));
        int h = abs((int)ARG(7)-(int)ARG(5));
        if (!w || !h)
            return;
        resizeWindowImage(w,h);
        outputImage = resolvedColor(source);
        flipX = ((int)ARG(2)<(int)ARG(0)) != ((int)ARG(6)<(int)ARG(4));
        flipY = ((int)ARG(3)<(int)ARG(1)) == ((int)ARG(7)<(int)ARG(5));
        linearFilter = ARG(9) == GL_LINEAR;
        return;
    }
    if (ARG(8) & GL_COLOR_BUFFER_BIT)
        copyArea(source,colorAt(drawTarget,drawTarget->draw[0]),c,YES);
    if (ARG(8) & GL_DEPTH_BUFFER_BIT)
        copyArea(readTarget->depth,drawTarget->depth,c,NO);
    if ((ARG(8)&GL_STENCIL_BUFFER_BIT) && (!(ARG(8)&GL_DEPTH_BUFFER_BIT) ||
        readTarget->stencil.name != readTarget->depth.name))
        copyArea(readTarget->stencil,drawTarget->stencil,c,NO);
}
static void readback(id<MTLTexture> tex,unsigned level,unsigned slice,unsigned x,unsigned y,
                     unsigned w,unsigned h,BOOL rgba,BOOL compressed,uint32_t pointer) {
    endPass();
    unsigned line = (compressed ? (w+3)/4 : w)*unitBytes(tex.pixelFormat);
    unsigned rows = compressed ? (h+3)/4 : h;
    unsigned aligned = (line+255u)&~255u;
    unsigned pitch = compressed ? line : (line+packAlign-1)&~(packAlign-1);
    if (bufferName(GL_PIXEL_PACK_BUFFER)) {
        MTGuestBuffer *pbo = bound(GL_PIXEL_PACK_BUFFER);
        checkRange(pbo,pointer,rows*pitch);
        pbo->snapshot = nil;
        pointer += pbo->address;
    }
    if (!pointer || !w || !h)
        return;
    id<MTLBuffer> data = [gpu newBufferWithLength:aligned*rows options:MTLResourceStorageModeShared];
    id<MTLBlitCommandEncoder> blit = [batch() blitCommandEncoder];
    [blit copyFromTexture:tex sourceSlice:slice sourceLevel:level sourceOrigin:MTLOriginMake(x,y,0)
               sourceSize:MTLSizeMake(w,h,1) toBuffer:data destinationOffset:0
               destinationBytesPerRow:aligned destinationBytesPerImage:0];
    [blit endEncoding];
    submit(YES);
    for (unsigned row = 0; row < rows; row++) {
        uint8_t *dst = G2H(pointer+row*pitch);
        memcpy(dst,(uint8_t *)data.contents+row*aligned,line);
        if (rgba)
            for (unsigned i = 0; i < line; i += 4) {
                unsigned char t = dst[i];
                dst[i] = dst[i+2];
                dst[i+2] = t;
            }
    }
}
ENTRY(ReadPixels) {
    endPass();
    MTAttachment a = colorAt(readTarget,readTarget->read);
    id<MTLTexture> tex = resolvedColor(a);
    if (unitBytes(tex.pixelFormat) != 4 || (ARG(4) != GL_BGRA && ARG(4) != GL_RGBA) ||
        (ARG(5) != GL_UNSIGNED_BYTE && ARG(5) != GL_UNSIGNED_INT_8_8_8_8_REV))
        stopMetal(@"Unsupported readback format");
    readback(tex,a.level,a.layer,ARG(0),ARG(1),ARG(2),ARG(3),ARG(4)==GL_RGBA,NO,ARG(6));
}
ENTRY(GetCompressedTexImageARB) {
    id<MTLTexture> t = imageFor(ARG(0))->tex;
    unsigned level = ARG(1);
    if (!t || level >= t.mipmapLevelCount)
        stopMetal(@"Invalid mip readback");
    readback(t,level,cubeSlice(ARG(0)),0,0,MAX(1ul,t.width>>level),MAX(1ul,t.height>>level),NO,YES,ARG(2));
}

void mt_resize(int width, int height) {
    if (width > 0 && height > 0 && !CGSizeEqualToSize(surface.drawableSize,CGSizeMake(width,height)))
        surface.drawableSize = CGSizeMake(width,height);
}

void mt_present(unsigned frame) {
    static uint64_t previous, total, worst;
    static unsigned samples;
    endPass();
    id<MTLTexture> source = outputImage ?: textureOf(windowTarget->colors[0]);
    submit(NO);
    id<CAMetalDrawable> drawable = [surface nextDrawable];
    BOOL shown = NO;
    if (drawable && source) {
        double scale = MIN((double)drawable.texture.width/source.width,(double)drawable.texture.height/source.height);
        unsigned w = MIN(drawable.texture.width,(NSUInteger)llround(source.width*scale));
        unsigned h = MIN(drawable.texture.height,(NSUInteger)llround(source.height*scale));
        MTLViewport v = {(drawable.texture.width-w)/2,(drawable.texture.height-h)/2,w,h,0,1};
        id<MTLCommandBuffer> final = [presenter encodeSource:source target:drawable.texture viewport:v
                                      flipX:outputImage ? flipX : NO flipY:outputImage ? flipY : YES
                                      linear:linearFilter || scale != 1];
        if (!final)
            stopMetal(@"Metal presentation failed");
        [final addCompletedHandler:^(id<MTLCommandBuffer> done) { checkCommands(done); }];
        [final presentDrawable:drawable];
        [final commit];
        shown = YES;
    }
    uint64_t now = host_uptime_ns();
    uint64_t us = previous ? (now-previous)/1000 : 0;
    previous = now;
    if (us) {
        total += us;
        worst = MAX(worst,us);
        if (++samples == 30) {
            host_hud_ms = total/30000.f;
            host_hud_worst = worst/1000.f;
            total = worst = samples = 0;
        }
    }
    if (logFrames || frame == 1 || us > 50000)
        fprintf(stderr,"[metal-frame] frame=%u interval_us=%llu backend=native draws=%u clears=%u "
                "new_pipelines=%u uploads=%u bytes=%llu presented=%d fx=%d gpu_ms=%.2f\n",
                frame,(unsigned long long)us,draws,clears,stateChanges,uploads,(unsigned long long)uploadBytes,
                shown,shown && presenter.usedMetalFX,(double)host_gpu_ms);
    outputImage = nil;
    draws = clears = stateChanges = uploads = 0;
    uploadBytes = 0;
}

