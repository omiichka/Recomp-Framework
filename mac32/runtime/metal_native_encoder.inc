// Reset on every encoder, including passes restarted for blits and queries.
typedef struct {
    BOOL valid;
    const void *pipeline;
    MTLViewport viewport;
    MTLScissorRect scissor;
    MTLCullMode cull;
    MTLWinding winding;
    MTLTriangleFillMode fill;
    MTDepth depth;
    float bias, slope, blendColor[4];
} MTEncoderState;
static MTEncoderState encoded;

static void resetEncoderState(void) {
    encoded.valid = NO;
    memset(&boundState, 0, sizeof boundState);
    stats.passes++;
}

static id<MTLDepthStencilState> currentDepth(void);
static id<MTLRenderPipelineState> currentPipeline(void);

static void encodeState(MTLScissorRect clip) {
    BOOL first = !batchMode || !encoded.valid;
    id<MTLRenderPipelineState> pipeline = currentPipeline();
    const void *token = (__bridge const void *)pipeline;
    if (first || encoded.pipeline != token) {
        [encoder setRenderPipelineState:pipeline];
        encoded.pipeline = token;
    } else {
        stats.stateSkips++;
    }
    if (first || memcmp(&viewport, &encoded.viewport, sizeof viewport)) {
        [encoder setViewport:viewport];
        encoded.viewport = viewport;
    } else {
        stats.stateSkips++;
    }
    if (first || memcmp(&clip, &encoded.scissor, sizeof clip)) {
        [encoder setScissorRect:clip];
        encoded.scissor = clip;
    } else {
        stats.stateSkips++;
    }
    MTLCullMode cull = !cullTest ? MTLCullModeNone : face == GL_BACK ? MTLCullModeBack : MTLCullModeFront;
    MTLWinding front = winding == GL_CCW ? MTLWindingClockwise : MTLWindingCounterClockwise;
    MTLTriangleFillMode mode = fill == GL_LINE ? MTLTriangleFillModeLines : MTLTriangleFillModeFill;
    if (first || encoded.cull != cull)
        [encoder setCullMode:cull];
    if (first || encoded.winding != front)
        [encoder setFrontFacingWinding:front];
    if (first || encoded.fill != mode)
        [encoder setTriangleFillMode:mode];
    encoded.cull = cull;
    encoded.winding = front;
    encoded.fill = mode;
    if (first || memcmp(&encoded.depth, &depthState, sizeof depthState)) {
        [encoder setDepthStencilState:currentDepth()];
        [encoder setStencilFrontReferenceValue:depthState.front.ref backReferenceValue:depthState.back.ref];
        encoded.depth = depthState;
    } else {
        stats.stateSkips += 2;
    }
    float z = offsetFill ? bias : 0;
    float scale = offsetFill ? slope : 0;
    if (first || encoded.bias != z || encoded.slope != scale) {
        [encoder setDepthBias:z slopeScale:scale clamp:0];
        encoded.bias = z;
        encoded.slope = scale;
    } else {
        stats.stateSkips++;
    }
    if (first || memcmp(encoded.blendColor, blendColor, sizeof blendColor)) {
        [encoder setBlendColorRed:blendColor[0] green:blendColor[1] blue:blendColor[2] alpha:blendColor[3]];
        memcpy(encoded.blendColor, blendColor, sizeof blendColor);
    } else {
        stats.stateSkips++;
    }
    encoded.valid = YES;
}
