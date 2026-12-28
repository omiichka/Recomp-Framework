// Included by host.m. Never silently substitute defaults for an unknown GL enum.
static BOOL blend_factor(GLint gl, MTLBlendFactor *factor) {
    switch (gl) {
        case GL_ZERO: *factor = MTLBlendFactorZero; break;
        case GL_ONE: *factor = MTLBlendFactorOne; break;
        case GL_SRC_COLOR: *factor = MTLBlendFactorSourceColor; break;
        case GL_ONE_MINUS_SRC_COLOR: *factor = MTLBlendFactorOneMinusSourceColor; break;
        case GL_SRC_ALPHA: *factor = MTLBlendFactorSourceAlpha; break;
        case GL_ONE_MINUS_SRC_ALPHA: *factor = MTLBlendFactorOneMinusSourceAlpha; break;
        case GL_DST_COLOR: *factor = MTLBlendFactorDestinationColor; break;
        case GL_ONE_MINUS_DST_COLOR: *factor = MTLBlendFactorOneMinusDestinationColor; break;
        case GL_DST_ALPHA: *factor = MTLBlendFactorDestinationAlpha; break;
        case GL_ONE_MINUS_DST_ALPHA: *factor = MTLBlendFactorOneMinusDestinationAlpha; break;
        case GL_CONSTANT_COLOR: *factor = MTLBlendFactorBlendColor; break;
        case GL_ONE_MINUS_CONSTANT_COLOR: *factor = MTLBlendFactorOneMinusBlendColor; break;
        case GL_CONSTANT_ALPHA: *factor = MTLBlendFactorBlendAlpha; break;
        case GL_ONE_MINUS_CONSTANT_ALPHA: *factor = MTLBlendFactorOneMinusBlendAlpha; break;
        case GL_SRC_ALPHA_SATURATE: *factor = MTLBlendFactorSourceAlphaSaturated; break;
        default: return NO;
    }
    return YES;
}

static BOOL blend_operation(GLint gl, MTLBlendOperation *op) {
    switch (gl) {
        case GL_FUNC_ADD: *op = MTLBlendOperationAdd; break;
        case GL_FUNC_SUBTRACT: *op = MTLBlendOperationSubtract; break;
        case GL_FUNC_REVERSE_SUBTRACT: *op = MTLBlendOperationReverseSubtract; break;
        case GL_MIN: *op = MTLBlendOperationMin; break;
        case GL_MAX: *op = MTLBlendOperationMax; break;
        default: return NO;
    }
    return YES;
}

static BOOL capture_blend(RT32DrawState *state) {
    RT32ColorKey *key = &state->color;
    GLboolean mask[4];
    glGetBooleanv(GL_COLOR_WRITEMASK, mask);
    key->mask = (mask[0] ? MTLColorWriteMaskRed : 0) | (mask[1] ? MTLColorWriteMaskGreen : 0) |
                (mask[2] ? MTLColorWriteMaskBlue : 0) | (mask[3] ? MTLColorWriteMaskAlpha : 0);
    if (!key->mask)
        return NO;
    key->blend = glIsEnabled(GL_BLEND);
    if (!key->blend)
        return YES;
    glGetFloatv(GL_BLEND_COLOR, state->constant);
    return blend_operation(pass_value(GL_BLEND_EQUATION_RGB), &key->rgb) &&
           blend_operation(pass_value(GL_BLEND_EQUATION_ALPHA), &key->alpha) &&
           blend_factor(pass_value(GL_BLEND_SRC_RGB), &key->srcRGB) &&
           blend_factor(pass_value(GL_BLEND_DST_RGB), &key->dstRGB) &&
           blend_factor(pass_value(GL_BLEND_SRC_ALPHA), &key->srcAlpha) &&
           blend_factor(pass_value(GL_BLEND_DST_ALPHA), &key->dstAlpha);
}

static BOOL capture_raster(RT32DrawState *state, GLint width, GLint height) {
    state->winding = pass_value(GL_FRONT_FACE) == GL_CW ? MTLWindingClockwise : MTLWindingCounterClockwise;
    if (glIsEnabled(GL_CULL_FACE)) {
        GLint face = pass_value(GL_CULL_FACE_MODE);
        if (face != GL_FRONT && face != GL_BACK)
            return NO;
        state->cull = face == GL_FRONT ? MTLCullModeFront : MTLCullModeBack;
    }
    state->scissor = (MTLScissorRect){0, 0, (NSUInteger)width, (NSUInteger)height};
    if (!glIsEnabled(GL_SCISSOR_TEST))
        return YES;
    GLint box[4];
    glGetIntegerv(GL_SCISSOR_BOX, box);
    int64_t left = MAX(0, box[0]);
    int64_t bottom = MAX(0, box[1]);
    int64_t right = MIN((int64_t)box[0] + box[2], width);
    int64_t top = MIN((int64_t)box[1] + box[3], height);
    if (right <= left || top <= bottom)
        return NO;
    state->scissor = (MTLScissorRect){left, height - top, right - left, top - bottom};
    return YES;
}

static BOOL pass_compare_func(GLint token, MTLCompareFunction *result) {
    static const MTLCompareFunction functions[] = {
        MTLCompareFunctionNever, MTLCompareFunctionLess, MTLCompareFunctionEqual,
        MTLCompareFunctionLessEqual, MTLCompareFunctionGreater, MTLCompareFunctionNotEqual,
        MTLCompareFunctionGreaterEqual, MTLCompareFunctionAlways
    };
    if (token < GL_NEVER || token > GL_ALWAYS)
        return NO;
    *result = functions[token - GL_NEVER];
    return YES;
}

static BOOL stencil_operation(GLint token, MTLStencilOperation *operation) {
    switch (token) {
        case GL_KEEP: *operation = MTLStencilOperationKeep; break;
        case GL_ZERO: *operation = MTLStencilOperationZero; break;
        case GL_REPLACE: *operation = MTLStencilOperationReplace; break;
        case GL_INCR: *operation = MTLStencilOperationIncrementClamp; break;
        case GL_DECR: *operation = MTLStencilOperationDecrementClamp; break;
        case GL_INVERT: *operation = MTLStencilOperationInvert; break;
        case GL_INCR_WRAP: *operation = MTLStencilOperationIncrementWrap; break;
        case GL_DECR_WRAP: *operation = MTLStencilOperationDecrementWrap; break;
        default: return NO;
    }
    return YES;
}

static BOOL stencil_face(BOOL back, RT32StencilFace *face) {
    if (!stencil_operation(pass_value(back ? GL_STENCIL_BACK_FAIL : GL_STENCIL_FAIL), &face->fail) ||
        !stencil_operation(pass_value(back ? GL_STENCIL_BACK_PASS_DEPTH_FAIL : GL_STENCIL_PASS_DEPTH_FAIL),
                           &face->depthFail) ||
        !stencil_operation(pass_value(back ? GL_STENCIL_BACK_PASS_DEPTH_PASS : GL_STENCIL_PASS_DEPTH_PASS),
                           &face->pass))
        return NO;
    if (face->fail != MTLStencilOperationKeep || face->depthFail != MTLStencilOperationKeep ||
        face->pass != MTLStencilOperationKeep)
        face->writeMask = pass_value(back ? GL_STENCIL_BACK_WRITEMASK : GL_STENCIL_WRITEMASK) & 255;
    if (face->writeMask && !rt32_plane_updates())
        return NO;
    face->readMask = pass_value(back ? GL_STENCIL_BACK_VALUE_MASK : GL_STENCIL_VALUE_MASK) & 255;
    face->reference = pass_value(back ? GL_STENCIL_BACK_REF : GL_STENCIL_REF) & 255;
    return pass_compare_func(pass_value(back ? GL_STENCIL_BACK_FUNC : GL_STENCIL_FUNC), &face->compare);
}

static GLint pass_bits(GLenum attachment, GLenum parameter) {
    GLint bits = 0;
    glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, attachment, parameter, &bits);
    return bits;
}

// A viewport can be larger than its framebuffer. An off-edge read would
// leave undefined bytes in the depth/stencil upload and invalidate comparison.
static BOOL plane_covers(GLenum attachment, GLint width, GLint height) {
    GLint kind = pass_bits(attachment, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE);
    GLint name = pass_bits(attachment, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME);
    GLint w = 0;
    GLint h = 0;
    if (!name)
        return NO;
    if (kind == GL_RENDERBUFFER) {
        GLint old = pass_value(GL_RENDERBUFFER_BINDING);
        if (!glIsRenderbuffer((GLuint)name))
            return NO;
        glBindRenderbuffer(GL_RENDERBUFFER, (GLuint)name);
        glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, &w);
        glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_HEIGHT, &h);
        glBindRenderbuffer(GL_RENDERBUFFER, (GLuint)old);
    } else if (kind == GL_TEXTURE) {
        if (!glIsTexture((GLuint)name) || pass_bits(attachment, GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_CUBE_MAP_FACE))
            return NO;
        GLint level = pass_bits(attachment, GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL);
        GLint old = pass_value(GL_TEXTURE_BINDING_2D);
        glBindTexture(GL_TEXTURE_2D, (GLuint)name);
        if (pass_value(GL_TEXTURE_BINDING_2D) == name) {
            glGetTexLevelParameteriv(GL_TEXTURE_2D, level, GL_TEXTURE_WIDTH, &w);
            glGetTexLevelParameteriv(GL_TEXTURE_2D, level, GL_TEXTURE_HEIGHT, &h);
        }
        glBindTexture(GL_TEXTURE_2D, (GLuint)old);
    }
    return glGetError() == GL_NO_ERROR && w >= width && h >= height;
}

static BOOL capture_tests(RT32DrawState *state) {
    state->depth = glIsEnabled(GL_DEPTH_TEST);
    state->stencil = glIsEnabled(GL_STENCIL_TEST);
    if (state->depth) {
        GLfloat range[2];
        glGetFloatv(GL_DEPTH_RANGE, range);
        state->depthWrite = pass_value(GL_DEPTH_WRITEMASK) != 0;
        if ((state->depthWrite && !rt32_plane_updates()) || range[0] != 0 || range[1] != 1 ||
            !pass_bits(GL_DEPTH_ATTACHMENT, GL_FRAMEBUFFER_ATTACHMENT_DEPTH_SIZE) ||
            !pass_compare_func(pass_value(GL_DEPTH_FUNC), &state->depthCompare))
            return NO;
    }
    if (state->stencil && (pass_bits(GL_STENCIL_ATTACHMENT, GL_FRAMEBUFFER_ATTACHMENT_STENCIL_SIZE) != 8 ||
                           !stencil_face(NO, &state->front) || !stencil_face(YES, &state->back)))
        return NO;
    if (state->depth && state->stencil)
        state->color.attachment = MTLPixelFormatDepth32Float_Stencil8;
    else if (state->depth)
        state->color.attachment = MTLPixelFormatDepth32Float;
    else if (state->stencil)
        state->color.attachment = MTLPixelFormatStencil8;
    return YES;
}

// A readback is only needed for a test that actually reads the guest attachment.
// Put the first GL row at the bottom of the Metal texture.
static id<MTLBuffer> capture_plane(GLuint fb, int w, int h, BOOL depth) {
    NSUInteger pitch = ((NSUInteger)w * (depth ? 4 : 1) + 255) & ~(NSUInteger)255;
    id<MTLBuffer> data = [mfx_device newBufferWithLength:pitch * h options:MTLResourceStorageModeShared];
    if (!data)
        return nil;
    GLuint read = (GLuint)pass_value(GL_READ_FRAMEBUFFER_BINDING);
    GLuint pbo = (GLuint)pass_value(GL_PIXEL_PACK_BUFFER_BINDING);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fb);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    const GLenum keys[] = { GL_PACK_ALIGNMENT, GL_PACK_ROW_LENGTH, GL_PACK_SKIP_ROWS, GL_PACK_SKIP_PIXELS,
                            GL_PACK_SWAP_BYTES, GL_PACK_LSB_FIRST };
    GLint saved[6];
    for (unsigned i = 0; i < 6; i++) {
        saved[i] = pass_value(keys[i]);
        glPixelStorei(keys[i], i == 0 ? 1 : 0);
    }
    glPixelStorei(GL_PACK_ROW_LENGTH, (GLint)(pitch / (depth ? 4 : 1)));
    glReadPixels(0, 0, w, h, depth ? GL_DEPTH_COMPONENT : GL_STENCIL_INDEX,
                 depth ? GL_FLOAT : GL_UNSIGNED_BYTE, data.contents);
    for (unsigned i = 0; i < 6; i++)
        glPixelStorei(keys[i], saved[i]);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, read);
    if (glGetError() != GL_NO_ERROR)
        return nil;
    NSMutableData *swap = [NSMutableData dataWithLength:pitch];
    uint8_t *rows = data.contents;
    for (int i = 0; i < h / 2; i++) {
        uint8_t *a = rows + i * pitch;
        uint8_t *b = rows + (h - 1 - i) * pitch;
        memcpy(swap.mutableBytes, a, pitch);
        memcpy(a, b, pitch);
        memcpy(b, swap.bytes, pitch);
    }
    return data;
}

static NSDictionary *packet_with_state(NSDictionary *packet, GLuint fb, int width, int height) {
    RT32DrawState state = {0};
    if (!capture_blend(&state) || !capture_raster(&state, width, height) || !capture_tests(&state))
        return nil;
    if (!plane_covers(GL_COLOR_ATTACHMENT0, width, height) ||
        (state.depth && !plane_covers(GL_DEPTH_ATTACHMENT, width, height)) ||
        (state.stencil && !plane_covers(GL_STENCIL_ATTACHMENT, width, height)))
        return nil;
    NSMutableDictionary *result = [packet mutableCopy];
    if (state.depthWrite || state.front.writeMask || state.back.writeMask)
        result[@"updatePlanes"] = @YES;
    result[@"drawState"] = [NSData dataWithBytes:&state length:sizeof state];
    if (state.depth) {
        result[@"depthPlane"] = capture_plane(fb, width, height, YES);
        if (!result[@"depthPlane"])
            return nil;
    }
    if (state.stencil) {
        result[@"stencilPlane"] = capture_plane(fb, width, height, NO);
        if (!result[@"stencilPlane"])
            return nil;
    }
    return result;
}
