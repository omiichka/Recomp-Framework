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
static MTLPixelFormat passColors[8], passDepth, passStencil;
static unsigned passSamples;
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

#include "metal_native_encoder.inc"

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
#ifdef RT32_METAL_TEXTURE_LEVELS
    markLevelWritten(images[@(a.name)], a.level);
#endif
    if (reduceTraffic && (!asyncMetal || clear))
        changedImage(images[@(a.name)]);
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
#include "metal_native_visibility.inc"

static unsigned passWidth, passHeight;
static unsigned pendingColors;
static MTLClearColor pendingColor[8];
static BOOL pendingDepth, pendingStencil;
static double pendingDepthValue;
static unsigned pendingStencilValue;
// Opening an attachment for a depth-only draw does not change its color.
// Invalidate copy equivalence once per attachment on the first enabled write.
static unsigned pendingWrites;
static GLuint passNames[8];

static void noteColorWrites(void) {
    unsigned slots = pendingWrites;
    while (slots) {
        unsigned index = (unsigned)__builtin_ctz(slots);
        slots &= slots - 1;
        if (blend[index].mask) {
            changedImage(images[@(passNames[index])]);
            pendingWrites &= ~(1u << index);
        }
    }
}

static void startPass(unsigned colorBits, BOOL z, BOOL stencil, BOOL onlyClear) {
    if (encoder)
        return;
    BOOL deferred = clearPending;
    if (deferred) {
        colorBits = pendingColors;
        z = pendingDepth;
        stencil = pendingStencil;
        clearPending = NO;
        pendingColors = 0;
        pendingDepth = NO;
        pendingStencil = NO;
    }
    MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];
    if (!onlyClear)
        d.visibilityResultBuffer = scheduleMetal ? beginVisibilityPage() : visibility;
    pendingWrites = 0;
    MTAttachment extent = {0};
    BOOL packed = drawTarget->depth.name && sameAttachment(drawTarget->depth, drawTarget->stencil);
    BOOL useDepth = drawTarget->depth.name && (!onlyClear || z || (packed && stencil));
    BOOL useStencil = drawTarget->stencil.name && (!onlyClear || stencil || (packed && z));
    if (useDepth)
        extent = drawTarget->depth;
    else if (useStencil)
        extent = drawTarget->stencil;
    if (drawTarget->depth.name && !useDepth)
        traffic.omittedAttachments++;
    if (drawTarget->stencil.name && !useStencil)
        traffic.omittedAttachments++;
    for (unsigned i = 0; i < 8; i++) {
        MTAttachment a = colorAt(drawTarget,drawTarget->draw[i]);
        if (!a.name)
            continue;
        BOOL clearing = (colorBits & (1u << i)) != 0;
        if (onlyClear && !clearing) {
            traffic.omittedAttachments++;
            continue;
        }
        if (asyncMetal && !clearing) {
            pendingWrites |= 1u << i;
            passNames[i] = a.name;
        }
        extent = a;
        attachPass(d.colorAttachments[i], a, clearing);
        d.colorAttachments[i].clearColor = deferred ? pendingColor[i] : clearColor;
    }
    if (useDepth) {
        attachPass(d.depthAttachment,drawTarget->depth,z);
        d.depthAttachment.clearDepth = deferred ? pendingDepthValue : clearDepth;
    }
    if (useStencil) {
        attachPass(d.stencilAttachment,drawTarget->stencil,stencil);
        d.stencilAttachment.clearStencil = deferred ? pendingStencilValue : clearStencil;
    }
    if (onlyClear && !extent.name)
        return;
    id<MTLTexture> target = textureOf(extent);
    if (!target)
        stopMetal(@"Render pass has no attachment");
    passWidth = MAX(1ul,target.width >> extent.level);
    passHeight = MAX(1ul,target.height >> extent.level);
    // Attachment formats cannot change while this encoder is open.
    passDepth = d.depthAttachment.texture.pixelFormat;
    passStencil = d.stencilAttachment.texture.pixelFormat;
    passSamples = (unsigned)target.sampleCount;
    for (unsigned i = 0; i < 8; i++)
        passColors[i] = d.colorAttachments[i].texture.pixelFormat;
    encoder = [batch() renderCommandEncoderWithDescriptor:d];
    if (!encoder)
        stopMetal(@"Failed to start render pass");
    resetEncoderState();
    if (!onlyClear && scheduleMetal && activeVisibility)
        encodeVisibility();
    else if (visibility)
        [encoder setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:0];
}
// endPass is the barrier for framebuffer mutations, transfers and submits.
// Even a clear with no subsequent draw must reach the original attachment.
static void flushPendingClear(void) {
    startPass(0, NO, NO, asyncMetal);
}

static void clearAttachments(unsigned colors, BOOL depth, BOOL stencil) {
    clears++;
    if (!reduceTraffic) {
        endPass();
        startPass(colors, depth, stencil, NO);
        return;
    }
    if (encoder)
        endPass();
    if (clearPending)
        traffic.mergedClears++;
    else
        batch(); // A pending clear must not be skipped as an empty submit.
    clearPending = YES;
    for (unsigned i = 0; i < 8; i++) {
        if (colors & (1u << i))
            pendingColor[i] = clearColor;
    }
    pendingColors |= colors;
    if (depth) {
        pendingDepth = YES;
        pendingDepthValue = clearDepth;
    }
    if (stencil) {
        pendingStencil = YES;
        pendingStencilValue = clearStencil;
    }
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
// Everything used by the background compiler is captured by value.
// No access to live render state is permitted in this function.
static MTLRenderPipelineDescriptor *pipelineDescriptor(MTPipelineKey key, id<MTLFunction> vertex,
                                                       id<MTLFunction> fragment) {
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = vertex;
    d.fragmentFunction = fragment;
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
    return d;
}

#include "metal_native_pipeline_cache.inc"

static id<MTLRenderPipelineState> currentPipeline(void) {
    MTPipelineKey key = {0};
    key.depth = passDepth;
    key.stencil = passStencil;
    key.samples = passSamples;
    for (unsigned i = 0; i < 8; i++) {
        key.colors[i] = passColors[i];
        if (passColors[i])
            key.blend[i] = blend[i];
    }
    // Buffer identifiers and full stream offsets are dynamic, not PSO state.
    for (unsigned i = 0; i < program->inputCount; i++) {
        MTInputSlot input = program->inputs[i];
        unsigned loc = input.location;
        MTAttribute a = *attribute(input.guest);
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
    if (batchMode && program->recentPSO && !memcmp(program->recentKey.bytes, &key, sizeof key))
        return program->recentPSO;
    NSData *lookup = [NSData dataWithBytes:&key length:sizeof key];
    id<MTLRenderPipelineState> cached = program->pipelines[lookup];
    if (!cached) {
        cached = takeWarmPipeline(program, lookup);
        if (!cached) {
            id<MTLFunction> vertex = stageFunction(program->builds[0]);
            id<MTLFunction> fragment = stageFunction(program->builds[1]);
            MTLRenderPipelineDescriptor *desc = pipelineDescriptor(key, vertex, fragment);
            NSError *issue = nil;
            uint64_t start = host_uptime_ns();
            cached = makePipeline(desc, program->cacheID, lookup, &issue);
            stats.pipelineNs += host_uptime_ns() - start;
            if (!cached)
                stopMetal(issue.description ?: @"Scene pipeline creation failed");
            rememberPipeline(program->cacheID, lookup, desc);
            stateChanges++;
        }
        program->pipelines[lookup] = cached;
    }
    program->recentKey = lookup;
    program->recentPSO = cached;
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

#include "metal_native_ranges.inc"

static void encodeDraw(GLenum mode,unsigned first,unsigned count,GLenum type,unsigned offset,int base,unsigned instances) {
    if (!instances || !count || !viewport.width || !viewport.height || (cullTest && face == GL_FRONT_AND_BACK))
        return;
    if (!program || !program->generation)
        stopMetal(@"Draw without a linked vertex/fragment program");
    @autoreleasepool {
        if (program->pending)
            finishPair(program);
        // A persistent snapshot may need a blit. Finish all such uploads
        // before opening the render encoder.
        id<MTLBuffer> indexData = nil;
        NSUInteger indexOffset = 0;
        const uint8_t *indices = NULL;
        unsigned indexStride = type == GL_UNSIGNED_SHORT ? 2 : 4;
        if (type) {
            if (type != GL_UNSIGNED_SHORT && type != GL_UNSIGNED_INT)
                stopMetal(@"Unsupported index type");
            MTGuestBuffer *ib = guestBuffer(vao->indices);
            if (!ib || count > UINT32_MAX/indexStride)
                stopMetal(@"Invalid index buffer");
            checkRange(ib, offset, count*indexStride);
            indices = G2H(ib->address + offset);
            indexData = prepareIndices(ib, offset, count*indexStride, &indexOffset);
            if (!indexData)
                stopMetal(@"Missing index data");
        }

        MTVertexBounds bounds = {0};
        MTVertexSlice slices[17] = {0};
        unsigned sliceCount = 0;
        unsigned sliceForInput[16] = {0};
        id<MTLBuffer> vertexData[17] = {nil};
        for (unsigned i = 0; i < program->inputCount; i++) {
            MTInputSlot input = program->inputs[i];
            unsigned loc = input.location;
            MTAttribute a = *attribute(input.guest);
            if (!a.enabled)
                continue;
            MTGuestBuffer *buffer = guestBuffer(a.buffer);
            if (!buffer || a.offset >= buffer->length)
                stopMetal([NSString stringWithFormat:@"Missing vertex buffer at input %u",loc]);
            if (buffer->streaming) {
                if (!bounds.ready && !a.divisor)
                    bounds = vertexBounds(mode, first, count, indexStride, indices, base);
                sliceForInput[loc] = planVertexSlice(slices, &sliceCount, a, buffer, bounds, instances);
            }
            if (!sliceForInput[loc])
                freeze(buffer);
        }
        for (unsigned i = 1; i <= sliceCount; i++) {
            MTVertexSlice *slice = &slices[i];
            MTGuestBuffer *buffer = guestBuffer(slice->name);
            vertexData[i] = copyStream(G2H(buffer->address + slice->start), slice->end - slice->start,
                                       slice->start - slice->binding, &slice->offset);
        }
        prepareBlocks();
        startPass(0, NO, NO, NO);
        int x = scissorTest ? MAX(scissor[0],0) : 0;
        int y = scissorTest ? MAX(scissor[1],0) : 0;
        int r = scissorTest ? MIN((int)passWidth,scissor[0]+scissor[2]) : (int)passWidth;
        int b = scissorTest ? MIN((int)passHeight,scissor[1]+scissor[3]) : (int)passHeight;
        if (r <= x || b <= y)
            return;
        if (pendingWrites)
            noteColorWrites();
        encodeState((MTLScissorRect){x, y, r-x, b-y});
        for (unsigned i = 0; i < program->inputCount; i++) {
            MTInputSlot input = program->inputs[i];
            unsigned loc = input.location;
            MTAttribute a = *attribute(input.guest);
            if (!a.enabled) {
                encodeNeutral(15+loc);
                continue;
            }
            unsigned slot = sliceForInput[loc];
            NSUInteger binding = a.offset & ~3u;
            id<MTLBuffer> data;
            if (slot) {
                data = vertexData[slot];
                binding = slices[slot].offset + binding - slices[slot].start;
            } else {
                MTGuestBuffer *buffer = guestBuffer(a.buffer);
                data = buffer->snapshot;
            }
            encodeBuffer(0, 15+loc, data, binding);
        }
        bindStage(0);
        bindStage(1);
        if (type) {
            MTLIndexType it = indexStride == 2 ? MTLIndexTypeUInt16 : MTLIndexTypeUInt32;
            [encoder drawIndexedPrimitives:primitive(mode) indexCount:count indexType:it indexBuffer:indexData
                     indexBufferOffset:indexOffset instanceCount:instances baseVertex:base baseInstance:0];
        } else
            [encoder drawPrimitives:primitive(mode) vertexStart:first vertexCount:count instanceCount:instances];
        draws++;
    }
}
static void draw(GLenum mode, unsigned first, unsigned count, GLenum type, unsigned offset,
                 int base, unsigned instances) {
    uint64_t before = batchMode ? host_uptime_ns() : 0;
    encodeDraw(mode, first, count, type, offset, base, instances);
    if (batchMode)
        stats.drawNs += host_uptime_ns() - before;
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

#include "metal_native_blit.inc"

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
        pbo->uniformBatch = 0;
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
    if (scheduleMetal) {
        dispatch_group_t transfer = submit(NO);
        awaitCompletion(transfer, DISPATCH_TIME_FOREVER, &queueStats.readbackNs);
    } else {
        submit(YES);
    }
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
    static uint64_t previousCPU;
    static uint64_t previousThread;
    if (batchMode)
        drainPairs();
    endPass();
    id<MTLTexture> source = outputImage ?: textureOf(windowTarget->colors[0]);
#ifdef RT32_METAL_TEXTURE_LEVELS
    // MetalFX consumes just the presented image. Its staging copy may
    // have only one level even if the render target reserved a whole chain.
    if (source.textureType == MTLTextureType2D && source.mipmapLevelCount > 1) {
        static id<MTLTexture> lastSource, firstLevel;
        if (source != lastSource) {
            firstLevel = [source newTextureViewWithPixelFormat:source.pixelFormat textureType:MTLTextureType2D
                                          levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1)];
            lastSource = source;
        }
        source = firstLevel ?: source;
    }
#endif
    if (scheduleMetal)
        acquireFrameSlot();
    submit(NO);
    uint64_t drawableStart = host_uptime_ns();
    id<CAMetalDrawable> drawable = [surface nextDrawable];
    stats.drawableNs = host_uptime_ns() - drawableStart;
    BOOL shown = NO;
    if (drawable && source) {
        double scale = MIN((double)drawable.texture.width/source.width,(double)drawable.texture.height/source.height);
        unsigned w = MIN(drawable.texture.width,(NSUInteger)llround(source.width*scale));
        unsigned h = MIN(drawable.texture.height,(NSUInteger)llround(source.height*scale));
        MTLViewport v = {(drawable.texture.width-w)/2,(drawable.texture.height-h)/2,w,h,0,1};
        BOOL sourceFlip = outputImage ? flipY : YES;
        // Mirror the viewport too, including a one-pixel asymmetric bar.
        if (layerFlip)
            v.originY = drawable.texture.height - v.height - v.originY;
        id<MTLCommandBuffer> final = [presenter encodeSource:source target:drawable.texture viewport:v
                                      flipX:(outputImage ? flipX : NO) flipY:(sourceFlip != layerFlip)
                                      linear:linearFilter || scale != 1];
        if (!final)
            stopMetal(@"Metal presentation failed");
        if (batchMode)
            trackGPU(final, YES);
        else
            [final addCompletedHandler:^(id<MTLCommandBuffer> done) { checkCommands(done); }];
        uint64_t before = host_uptime_ns();
        [final presentDrawable:drawable];
        [final commit];
        stats.submitNs += host_uptime_ns() - before;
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
    BOOL report = logFrames || frame == 1 || us > 50000;
    unsigned gpuFrame = 0;
    double threadMs = -1;
    if (batchMode) {
        uint64_t thread = 0;
        pthread_threadid_np(NULL, &thread);
        uint64_t cpuNow = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        if (previousCPU && thread && thread == previousThread && cpuNow >= previousCPU)
            threadMs = (cpuNow - previousCPU) / 1e6;
        previousThread = thread;
        previousCPU = cpuNow;
        publishGPU(frame, report);
        @synchronized ([MTFrameClock class]) {
            gpuFrame = latestGPUFrame;
            host_gpu_ms = (float)latestGPUTime;
        }
    }
    if (report) {
        uint64_t bufferBytes = stats.fullBytes + stats.otherBytes + stats.streamBytes;
        fprintf(stderr,"[metal-frame] frame=%u interval_us=%llu backend=native draws=%u clears=%u "
                "new_pipelines=%u uploads=%u bytes=%llu presented=%d fx=%d gpu_ms=%.2f "
                "buffer_bytes=%llu texture_bytes=%llu mapped_bytes=%llu full_copies=%u full_bytes=%llu "
                "stream_bytes=%llu slices=%u pages_new=%u pages_reused=%u "
                "pair_hits=%u disk_hits=%u translated=%u functions_new=%u "
                "translate_ms=%.2f function_wait_ms=%.2f pipeline_ms=%.2f "
                "gpu_frame=%u cpu_ms=%.3f draw_wall_ms=%.3f sync_ms=%.3f waits=%u "
                "drawable_ms=%.3f commit_ms=%.3f passes=%u skipped_sets=%u offset_sets=%u "
                "queued_pairs=%u pair_wait_ms=%.3f warm_queued=%u warm_hits=%u\n",
                frame, (unsigned long long)us, draws, clears, stateChanges, uploads,
                (unsigned long long)(bufferBytes + uploadBytes), shown, shown && presenter.usedMetalFX,
                (double)host_gpu_ms, (unsigned long long)bufferBytes, (unsigned long long)uploadBytes,
                (unsigned long long)stats.mappedBytes, stats.fullCopies, (unsigned long long)stats.fullBytes,
                (unsigned long long)stats.streamBytes, stats.slices, stats.pageAllocations, stats.pageReuses,
                stats.pairHits, stats.diskHits, stats.translations, stats.functionBuilds,
                stats.translationNs / 1e6, stats.functionWaitNs / 1e6, stats.pipelineNs / 1e6,
                gpuFrame, threadMs, stats.drawNs / 1e6, stats.syncNs / 1e6, stats.syncCount,
                stats.drawableNs / 1e6, stats.submitNs / 1e6, stats.passes, stats.stateSkips,
                stats.offsetChanges, stats.pairQueued, stats.pairWaitNs / 1e6, stats.warmQueued, stats.warmHits);
    }
    if (reduceTraffic && report) {
        fprintf(stderr, "[metal-traffic] frame=%u input=%lux%lu output=%lux%lu direct_fx=%d "
                "flip_x=%d flip_y=%d merged_clears=%u query_joins=%u upload_slices=%u upload_encoders=%u "
                "staged_bytes=%llu uniform_reuses=%u uniform_saved=%llu color_pixels=%llu "
                "skipped_blits=%u skipped_pixels=%llu\n",
                frame, (unsigned long)source.width, (unsigned long)source.height,
                (unsigned long)drawable.texture.width, (unsigned long)drawable.texture.height,
                shown && presenter.usedDirectScale, outputImage ? flipX : NO, outputImage ? flipY : YES,
                traffic.mergedClears, traffic.joinedQueries, traffic.stagedUploads, traffic.uploadEncoders,
                (unsigned long long)traffic.stagedBytes, traffic.uniformReuses,
                (unsigned long long)traffic.uniformBytes, (unsigned long long)traffic.copiedPixels,
                traffic.skippedBlits, (unsigned long long)traffic.skippedPixels);
    }
    if (asyncMetal && report) {
        fprintf(stderr, "[metal-async] frame=%u layer_flip=%d shader_flip=%d signals=%u "
                "page_reads=%u before_completion=%u page_reuse=%u omitted_attachments=%u "
                "merged_copies=%u\n", frame, layerFlip, (outputImage ? flipY : YES) != layerFlip,
                traffic.querySignals, traffic.pageReads, traffic.earlyReads, traffic.reusedPages,
                traffic.omittedAttachments, traffic.mergedCopies);
    }
    traffic = (MTTrafficStats){0};
    if (scheduleMetal)
        reportSchedule(frame, report);
    stats = (MTFrameStats){0};
    outputImage = nil;
    draws = clears = stateChanges = uploads = 0;
    uploadBytes = 0;
}

