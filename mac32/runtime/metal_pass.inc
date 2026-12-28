// One reversible transfer per selected draw. The guest color target is only modified by the last blit.
// Separate storage keeps comparison results independent of the presenter's in-flight IOSurfaces.
static GLuint pass_fb;
static GLuint pass_gl_color;
static id<MTLTexture> pass_color;
static id<MTLCommandQueue> pass_queue;
static CGLContextObj pass_context;
static NSData *pass_before;
static GLuint pass_original;

static GLint pass_value(GLenum key) {
    GLint value = 0;
    glGetIntegerv(key, &value);
    return value;
}

static GLint pass_attachment(GLenum key) {
    GLint value = 0;
    glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, key, &value);
    return value;
}

#import "metal_state.h"
#include "metal_capture_state.inc"
#include "metal_guard.inc"

int rt32_pass_eligible(void) {
    extern volatile int gl_samples_active;
    if (rt32_extended_state()) {
        GLint program = pass_value(GL_CURRENT_PROGRAM);
        GLint varyings = 0;
        if (!program || glIsEnabled(GL_SAMPLE_ALPHA_TO_COVERAGE) ||
            glIsEnabled(GL_SAMPLE_ALPHA_TO_ONE) || glIsEnabled(GL_SAMPLE_COVERAGE))
            return 0;
        glGetProgramiv((GLuint)program, GL_TRANSFORM_FEEDBACK_VARYINGS, &varyings);
        if (varyings)
            return 0;
    }
    if (gl_samples_active || !pass_value(GL_DRAW_FRAMEBUFFER_BINDING) ||
        pass_value(GL_DRAW_BUFFER0) != GL_COLOR_ATTACHMENT0 || pass_value(GL_SAMPLE_BUFFERS))
        return 0;
    BOOL extended = rt32_extended_state();
    if (!extended && (glIsEnabled(GL_DEPTH_TEST) || glIsEnabled(GL_STENCIL_TEST) ||
                      glIsEnabled(GL_BLEND) || glIsEnabled(GL_CULL_FACE)))
        return 0;
    if (glIsEnabled(GL_COLOR_LOGIC_OP) || glIsEnabled(GL_RASTERIZER_DISCARD) ||
        glIsEnabled(GL_DEPTH_CLAMP) || glIsEnabled(GL_POLYGON_OFFSET_FILL) || glIsEnabled(GL_PRIMITIVE_RESTART))
        return 0;
    GLint query = 0;
    glGetQueryiv(GL_SAMPLES_PASSED, GL_CURRENT_QUERY, &query);
    if (query)
        return 0;
    glGetQueryiv(GL_PRIMITIVES_GENERATED, GL_CURRENT_QUERY, &query);
    if (query)
        return 0;
    GLint major = pass_value(GL_MAJOR_VERSION);
    GLint minor = pass_value(GL_MINOR_VERSION);
    if (major > 3 || (major == 3 && minor >= 3)) {
        if (extended) {
            glGetQueryiv(GL_TIME_ELAPSED, GL_CURRENT_QUERY, &query);
            if (query)
                return 0;
        }
        glGetQueryiv(GL_ANY_SAMPLES_PASSED, GL_CURRENT_QUERY, &query);
        if (query)
            return 0;
    }
    GLint viewport[4];
    glGetIntegerv(GL_VIEWPORT, viewport);
    if (viewport[0] || viewport[1] || viewport[2] <= 0 || viewport[3] <= 0 ||
        viewport[2] > 4096 || viewport[3] > 4096 || (uint64_t)viewport[2] * viewport[3] > 8388608)
        return 0;
    if (!extended && glIsEnabled(GL_SCISSOR_TEST)) {
        GLint box[4];
        glGetIntegerv(GL_SCISSOR_BOX, box);
        if (box[0] || box[1] || box[2] < viewport[2] || box[3] < viewport[3])
            return 0;
    }
    GLint polygon[2] = { 0, GL_FILL };
    glGetIntegerv(GL_POLYGON_MODE, polygon);
    if (polygon[0] != GL_FILL || polygon[1] != GL_FILL)
        return 0;
    GLboolean mask[4];
    glGetBooleanv(GL_COLOR_WRITEMASK, mask);
    if (!extended && (!mask[0] || !mask[1] || !mask[2] || !mask[3]))
        return 0;
    GLint count = pass_value(GL_MAX_DRAW_BUFFERS);
    for (GLint i = 1; i < count; i++)
        if (pass_value(GL_DRAW_BUFFER0 + i) != GL_NONE)
            return 0;
    GLint planes = pass_value(GL_MAX_CLIP_DISTANCES);
    for (GLint i = 0; i < planes; i++)
        if (glIsEnabled(GL_CLIP_DISTANCE0 + i))
            return 0;
    if (glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        return 0;
    return pass_attachment(GL_FRAMEBUFFER_ATTACHMENT_COLOR_ENCODING) == GL_LINEAR &&
           pass_attachment(GL_FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE) == GL_UNSIGNED_NORMALIZED &&
           pass_attachment(GL_FRAMEBUFFER_ATTACHMENT_RED_SIZE) == 8 &&
           pass_attachment(GL_FRAMEBUFFER_ATTACHMENT_GREEN_SIZE) == 8 &&
           pass_attachment(GL_FRAMEBUFFER_ATTACHMENT_BLUE_SIZE) == 8 &&
           pass_attachment(GL_FRAMEBUFFER_ATTACHMENT_ALPHA_SIZE) == 8;
}

static BOOL pass_storage(int width, int height) {
    if (!mfx_device || !CGLGetCurrentContext())
        return NO;
    if (pass_context && pass_context != CGLGetCurrentContext())
        return NO;
    if (!pass_queue)
        pass_queue = [mfx_device newCommandQueue];
    if (!pass_queue)
        return NO;
    if (pass_color.width == width && pass_color.height == height)
        return YES;
    IOSurfaceRef surface = mfx_surface(width, height);
    if (!surface)
        return NO;
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:width height:height mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> texture = [mfx_device newTextureWithDescriptor:desc iosurface:surface plane:0];
    GLuint fb = 0;
    GLuint color = 0;
    GLint saved_texture = pass_value(GL_TEXTURE_BINDING_RECTANGLE);
    GLint saved_draw = pass_value(GL_DRAW_FRAMEBUFFER_BINDING);
    BOOL attached = texture && mfx_gl_attach(surface, width, height, &color, &fb);
    glBindTexture(GL_TEXTURE_RECTANGLE, (GLuint)saved_texture);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)saved_draw);
    CFRelease(surface);
    if (!attached) {
        glDeleteFramebuffers(1, &fb);
        glDeleteTextures(1, &color);
        return NO;
    }
    glDeleteFramebuffers(1, &pass_fb);
    glDeleteTextures(1, &pass_gl_color);
    pass_context = CGLGetCurrentContext();
    pass_color = texture;
    pass_gl_color = color;
    pass_fb = fb;
    return YES;
}

// Comparison is deliberately synchronous and bounded to a single draw. Both GL images use bottom-up rows.
static NSData *pass_pixels(GLuint framebuffer, int w, int h) {
    GLint previous = pass_value(GL_READ_FRAMEBUFFER_BINDING);
    GLint pbo = pass_value(GL_PIXEL_PACK_BUFFER_BINDING);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffer);
    GLint read_buffer = pass_value(GL_READ_BUFFER);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    const GLenum keys[] = { GL_PACK_ALIGNMENT, GL_PACK_ROW_LENGTH, GL_PACK_SKIP_ROWS, GL_PACK_SKIP_PIXELS };
    GLint saved[4];
    for (int i = 0; i < 4; i++) {
        saved[i] = pass_value(keys[i]);
        glPixelStorei(keys[i], i ? 0 : 1);
    }
    NSMutableData *bytes = [NSMutableData dataWithLength:(NSUInteger)w * h * 4];
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, bytes.mutableBytes);
    for (int i = 0; i < 4; i++)
        glPixelStorei(keys[i], saved[i]);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, (GLuint)pbo);
    glReadBuffer((GLenum)read_buffer);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)previous);
    return glGetError() == GL_NO_ERROR ? bytes : nil;
}

static BOOL pass_copy(GLuint source, GLuint destination, int w, int h) {
    GLuint read = (GLuint)pass_value(GL_READ_FRAMEBUFFER_BINDING);
    GLuint draw = (GLuint)pass_value(GL_DRAW_FRAMEBUFFER_BINDING);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, source);
    GLint selection = pass_value(GL_READ_BUFFER);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, destination);
    // Convert top-down Metal rows to GL orientation and vice versa.
    BOOL ready = glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE &&
                 glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE &&
                 glGetError() == GL_NO_ERROR;
    BOOL scissor = rt32_extended_state() && glIsEnabled(GL_SCISSOR_TEST);
    if (scissor)
        glDisable(GL_SCISSOR_TEST);
    if (ready)
        glBlitFramebuffer(0, 0, w, h, 0, h, w, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    if (scissor)
        glEnable(GL_SCISSOR_TEST);
    glReadBuffer((GLenum)selection);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, read);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw);
    return ready && glGetError() == GL_NO_ERROR;
}

#ifdef RT32_METAL_GROUPS
// The IOSurface remains the exchange point. A private target never aliases
// GL storage and can be reused after the synchronous bridge completes.
static id<MTLTexture> pass_private_color;
static id<MTLTexture> presented_color[MFX_RING];
_Thread_local unsigned rt32_present_source_fbo;

static BOOL direct_requested(void) {
    static int enabled = -1;
    if (enabled < 0) {
        const char *value = getenv("RT32_METAL_DIRECT");
        enabled = value && !strcmp(value, "1");
    }
    return enabled;
}

static id<MTLTexture> take_private_source(unsigned slot, int width, int height) {
    if (!rt32_present_source_fbo || pass_context != CGLGetCurrentContext() ||
        pass_private_color.width != width || pass_private_color.height != height ||
        (GLuint)pass_value(GL_READ_FRAMEBUFFER_BINDING) != rt32_present_source_fbo ||
        pass_value(GL_READ_BUFFER) != GL_COLOR_ATTACHMENT0 || glIsEnabled(GL_SCISSOR_TEST))
        return nil;
    // The slot's last command buffer has completed. Exchange ownership so
    // a draw on the independent pass queue cannot overwrite a presented frame.
    id<MTLTexture> source = pass_private_color;
    pass_private_color = presented_color[slot];
    presented_color[slot] = source;
    return source;
}

static BOOL private_target_requested(void) {
    static int enabled = -1;
    if (enabled < 0) {
        const char *option = getenv("RT32_METAL_PRIVATE");
        enabled = option && !strcmp(option, "1");
    }
    return enabled;
}

static id<MTLTexture> private_target(id<MTLTexture> surface) {
    if (pass_private_color && pass_private_color.device == surface.device &&
        pass_private_color.width == surface.width && pass_private_color.height == surface.height &&
        pass_private_color.pixelFormat == surface.pixelFormat)
        return pass_private_color;

    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:surface.pixelFormat
                                                                                  width:surface.width
                                                                                 height:surface.height
                                                                              mipmapped:NO];
    desc.storageMode = MTLStorageModePrivate;
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    pass_private_color = [surface.device newTextureWithDescriptor:desc];
    pass_private_color.label = @"mac32 pass color";
    return pass_private_color;
}

static BOOL copy_pass_color(id<MTLCommandBuffer> commands, id<MTLTexture> from, id<MTLTexture> to) {
    id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
    if (!blit)
        return NO;
    MTLOrigin origin = MTLOriginMake(0, 0, 0);
    MTLSize size = MTLSizeMake(from.width, from.height, 1);
    [blit copyFromTexture:from sourceSlice:0 sourceLevel:0 sourceOrigin:origin sourceSize:size
                toTexture:to destinationSlice:0 destinationLevel:0 destinationOrigin:origin];
    [blit endEncoding];
    return YES;
}
#endif

static BOOL encode_pass_color(id<MTLCommandBuffer> commands, NSDictionary *packet) {
#ifdef RT32_METAL_GROUPS
    if (private_target_requested()) {
        id<MTLTexture> target = private_target(pass_color);
        // Leave the guest FBO untouched if allocation or encoding fails.
        // The first blit preserves pixels outside the triangles.
        if (!target || !copy_pass_color(commands, pass_color, target))
            return NO;
        if (!rt32_encode_color(commands, packet, target))
            return NO;
        return copy_pass_color(commands, target, pass_color);
    }
#endif
    return rt32_encode_color(commands, packet, pass_color);
}

int rt32_pass_bridge(NSDictionary *packet, BOOL compare) {
#ifdef RT32_METAL_GROUPS
    rt32_forget_present_source();
#endif
    int w = [packet[@"width"] intValue];
    int h = [packet[@"height"] intValue];
    GLuint original = (GLuint)pass_value(GL_DRAW_FRAMEBUFFER_BINDING);
    if (rt32_extended_state()) {
        packet = packet_with_state(packet, original, w, h);
        if (!packet)
            return RT32_GL_DRAW;
    }
    guard_pending = nil;
    if (!compare && rt32_guard_enabled()) {
        int decision = guard_decision(packet);
        if (decision < 0)
            return RT32_GL_DRAW;
        compare = decision > 0;
    }
    if (!pass_storage(w, h) || !pass_copy(original, pass_fb, w, h))
        return RT32_GL_DRAW;
    // The two APIs share storage but have no common fence. Never submit the dependent GPU work early.
    glFinish();
    id<MTLCommandBuffer> commands = [pass_queue commandBuffer];
    if (!encode_pass_color(commands, packet))
        return RT32_GL_DRAW;
    [commands commit];
    [commands waitUntilCompleted];
    if (commands.status != MTLCommandBufferStatusCompleted)
        return RT32_GL_DRAW;
    if (compare) {
        pass_original = original;
        pass_before = pass_pixels(original, w, h);
        if (!pass_before)
            guard_result(NO, 0, 0);
        return pass_before ? RT32_COMPARE_DRAW : RT32_GL_DRAW;
    }
    if (!pass_copy(pass_fb, original, w, h))
        return RT32_GL_DRAW;
#ifdef RT32_METAL_GROUPS
    if ([packet[@"updatePlanes"] boolValue])
        return RT32_UPDATE_PLANES;
    if (direct_requested() && private_target_requested())
        rt32_present_source_fbo = original;
#endif
    return RT32_REPLACED_DRAW;
}

void rt32_compare_after_draw(unsigned frame, unsigned draw) {
    @autoreleasepool {
        NSData *before = pass_before;
        pass_before = nil;
        int w = (int)pass_color.width;
        int h = (int)pass_color.height;
        NSData *gl = pass_pixels(pass_original, w, h);
        NSData *metal = pass_pixels(pass_fb, w, h);
        if (!before || !gl || !metal) {
            guard_result(NO, 0, 0);
            fprintf(stderr, "[metal-pass] readback failed at frame %u draw %u\n", frame, draw);
            return;
        }
        const uint8_t *initial = before.bytes;
        const uint8_t *reference = gl.bytes;
        const uint8_t *candidate = metal.bytes;
        unsigned affected = 0;
        unsigned different = 0;
        unsigned worst = 0;
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                int i = 4 * (y * w + x);
                int j = 4 * ((h - 1 - y) * w + x);
                unsigned error = 0;
                for (int k = 0; k < 4; k++)
                    error = MAX(error, (unsigned)abs(reference[i + k] - candidate[j + k]));
                if (error || memcmp(reference + i, initial + i, 4))
                    affected++;
                if (error > 2)
                    different++;
                worst = MAX(worst, error);
            }
        }
        guard_result(YES, affected, different);
        fprintf(stderr, "[metal-pass] frame %u draw %u: %u affected pixels, %u differ by >2/255, max %u/255\n",
                frame, draw, affected, different, worst);
    }
}
