// Included by host.m next to the IOSurface helpers. Only the render thread touches these slots.
// A retained command buffer guards each surface against reuse while Metal is still sampling it.
static RT32MetalPresenter *metal_presenter;
static id<MTLCommandBuffer> metal_pending[MFX_RING];
static id<MTLTexture> metal_colors[MFX_RING];
static GLuint metal_gl_colors[MFX_RING];
static GLuint metal_gl_targets[MFX_RING];
static unsigned metal_next;
static int metal_failed;
static _Atomic unsigned long long metal_extent;
static _Atomic int metal_command_error;

static _Atomic int metal_direct_active;
static _Atomic int metal_spatial_active;
static int metal_presented_this_frame;
#ifdef RT32_METAL_GROUPS
static id<MTLTexture> take_private_source(unsigned slot, int width, int height);
#endif

static int metal_wait_slot(unsigned slot) {
    id<MTLCommandBuffer> previous = metal_pending[slot];
    if (previous) {
        [previous waitUntilCompleted];
        metal_pending[slot] = nil;
        if (previous.status == MTLCommandBufferStatusError)
            return 0;
    }
    return 1;
}

static int metal_slot(unsigned slot, int width, int height) {
    if (metal_colors[slot].width == width && metal_colors[slot].height == height)
        return 1;

    // Resize lazily. Frames already submitted with the old size can finish on the other slots.
    IOSurfaceRef surface = mfx_surface(width, height);
    if (!surface)
        return 0;
    MTLTextureDescriptor *descriptor =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                          width:width height:height mipmapped:NO];
    descriptor.storageMode = MTLStorageModeShared;
    descriptor.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> color = [mfx_device newTextureWithDescriptor:descriptor iosurface:surface plane:0];
    GLuint texture = 0;
    GLuint framebuffer = 0;
    int attached = color && mfx_gl_attach(surface, width, height, &texture, &framebuffer);
    CFRelease(surface);
    if (!attached) {
        glDeleteFramebuffers(1, &framebuffer);
        glDeleteTextures(1, &texture);
        return 0;
    }
    glDeleteFramebuffers(1, &metal_gl_targets[slot]);
    glDeleteTextures(1, &metal_gl_colors[slot]);
    metal_gl_targets[slot] = framebuffer;
    metal_gl_colors[slot] = texture;
    metal_colors[slot] = color;
    return 1;
}

static int metal_copy(unsigned slot, int x, int y, int width, int height) {
    GLint old_texture;
    GLint old_draw;
    glGetIntegerv(GL_TEXTURE_BINDING_RECTANGLE, &old_texture);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &old_draw);
    GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
    int ok = metal_slot(slot, width, height);
    if (ok) {
        if (scissor)
            glDisable(GL_SCISSOR_TEST);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, metal_gl_targets[slot]);
        glBlitFramebuffer(x, y, x + width, y + height, 0, 0, width, height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        // IOSurface shares storage, not a timeline. Until the source is Metal-native, the GL writer must finish.
        glFinish();
        if (scissor)
            glEnable(GL_SCISSOR_TEST);
    }
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)old_draw);
    glBindTexture(GL_TEXTURE_RECTANGLE, (GLuint)old_texture);
    return ok;
}

static void metal_disable(void) {
    fprintf(stderr, "[metal] presentation unavailable, returning to the original path\n");
    metal_failed = 1;
    metal_extent = 0;
    mfx_show(0);
}

int host_metal_blit(int sx0, int sy0, int sx1, int sy1, int dx0, int dy0, int dx1, int dy1, int linear) {
    if (!metal_requested || metal_failed)
        return 0;
    metal_extent = 0;
    if (host_mfx_off || !mfx_layer || metal_command_error) {
        if (metal_command_error)
            metal_disable();
        else
            mfx_show(0);
        return 0;
    }

    int width = abs(sx1 - sx0);
    int height = abs(sy1 - sy0);
    int back_w = host_back_w;
    int back_h = host_back_h;
    int left = MIN(dx0, dx1);
    int top = back_h - MAX(dy0, dy1);
    int out_w = abs(dx1 - dx0);
    int out_h = abs(dy1 - dy0);
    // Ignore partial updates and frames in transit between two window sizes.
    if (width < 320 || height < 200 || MIN(sx0, sx1) < 0 || MIN(sy0, sy1) < 0 ||
        left < 0 || top < 0 || out_w < 1 || out_h < 1 || left + out_w > back_w || top + out_h > back_h ||
        abs(back_w - out_w - 2 * left) > 2 || abs(back_h - out_h - 2 * top) > 2) {
        mfx_show(0);
        return 0;
    }
    @autoreleasepool {
        if (!metal_presenter) {
            metal_presenter = [[RT32MetalPresenter alloc] initWithDevice:mfx_device format:mfx_layer.pixelFormat];
            if (!metal_presenter) {
                metal_disable();
                return 0;
            }
        }
        unsigned slot = metal_next++ % MFX_RING;
        if (!metal_wait_slot(slot)) {
            metal_disable();
            return 0;
        }
        id<MTLTexture> source = nil;
#ifdef RT32_METAL_GROUPS
        if (!MIN(sx0, sx1) && !MIN(sy0, sy1))
            source = take_private_source(slot, width, height);
        rt32_forget_present_source();
#endif
        BOOL direct = source != nil;
        if (!source) {
            if (!metal_copy(slot, MIN(sx0, sx1), MIN(sy0, sy1), width, height)) {
                metal_disable();
                return 0;
            }
            source = metal_colors[slot];
        }
        CGSize size = CGSizeMake(back_w, back_h);
        if (!CGSizeEqualToSize(mfx_layer.drawableSize, size))
            mfx_layer.drawableSize = size;
        extern volatile uint64_t host_probe_wait_ticks;
        uint64_t start = mach_absolute_time();
        id<CAMetalDrawable> drawable = [mfx_layer nextDrawable];
        host_probe_wait_ticks += mach_absolute_time() - start;
        if (!drawable || drawable.texture.width != back_w || drawable.texture.height != back_h) {
            mfx_show(0);
            return 0;
        }
        MTLViewport viewport = { left, top, out_w, out_h, 0, 1 };
        BOOL flip_x = (sx1 < sx0) != (dx1 < dx0);
        BOOL flip_y = (sy1 < sy0) == (dy1 < dy0);
        // The GL ring stores bottom-up rows. A private target is already upright.
        if (direct)
            flip_y = !flip_y;
        id<MTLCommandBuffer> commands = [metal_presenter encodeSource:source
                                                             target:drawable.texture
                                                           viewport:viewport
                                                              flipX:flip_x
                                                              flipY:flip_y
                                                             linear:linear];
        if (!commands) {
            metal_disable();
            return 0;
        }
        [commands addCompletedHandler:^(id<MTLCommandBuffer> finished) {
            if (finished.status == MTLCommandBufferStatusError) {
                metal_command_error = 1;
                NSLog(@"[metal] %@", finished.error);
            }
        }];
        [drawable addPresentedHandler:^(id<MTLDrawable> shown) {
            glass_note(shown.presentedTime);
        }];
        [commands presentDrawable:drawable];
        metal_pending[slot] = commands;
        [commands commit];
        host_mfx_active = 0;
        metal_presented_this_frame = 1;
        metal_direct_active = direct;
        metal_spatial_active = metal_presenter.usedMetalFX;
        metal_extent = ((uint64_t)out_w << 32) | (unsigned)out_h;
        mfx_frame_presented = 1;
        mfx_show(1);
        return 1;
    }
}
