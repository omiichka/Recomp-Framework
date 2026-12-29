// Capability tokens describe the guest ABI. No host GL implementation is loaded.
static uint32_t guestString(NSString *s) {
    if (!s)
        return 0;
    if (!strings[s])
        strings[s] = @(gstrdup(s.UTF8String));
    return [strings[s] unsignedIntValue];
}
ENTRY(GetString) {
    switch (ARG(0)) {
    case GL_VENDOR: RETURN(guestString(@"Apple"));
    case GL_RENDERER: RETURN(guestString(gpu.name));
    case GL_VERSION: RETURN(guestString(@"3.2 mac32 Metal"));
    case GL_SHADING_LANGUAGE_VERSION: RETURN(guestString(@"1.50"));
    case GL_EXTENSIONS: RETURN(guestString([extensions componentsJoinedByString:@" "]));
    default: RETURN(0);
    }
}
ENTRY(GetStringi) {
    if (ARG(0) == GL_EXTENSIONS && ARG(1) < extensions.count)
        RETURN(guestString(extensions[ARG(1)]));
    RETURN(0);
}
ENTRY(GetError) {
    unsigned code = guestError;
    guestError = 0;
    RETURN(code);
}
static unsigned limit(GLenum token) {
    switch (token) {
    case GL_MAJOR_VERSION: return 3;
    case GL_MINOR_VERSION: return 2;
    case GL_CONTEXT_PROFILE_MASK: return GL_CONTEXT_CORE_PROFILE_BIT;
    case GL_NUM_EXTENSIONS: return (unsigned)extensions.count;
    case GL_MAX_TEXTURE_SIZE: case GL_MAX_CUBE_MAP_TEXTURE_SIZE: case GL_MAX_RENDERBUFFER_SIZE: return 16384;
    case GL_MAX_3D_TEXTURE_SIZE: case GL_MAX_ARRAY_TEXTURE_LAYERS: return 2048;
    case GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS: return 32;
    case GL_MAX_VERTEX_ATTRIBS: case GL_MAX_TEXTURE_IMAGE_UNITS: case GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS:
    case GL_MAX_TEXTURE_UNITS: return 16;
    case GL_MAX_VERTEX_UNIFORM_BLOCKS: case GL_MAX_FRAGMENT_UNIFORM_BLOCKS: return 15;
    case GL_MAX_COMBINED_UNIFORM_BLOCKS: return 30;
    case GL_MAX_UNIFORM_BUFFER_BINDINGS: case GL_MAX_VARYING_FLOATS: return 64;
    case GL_MAX_UNIFORM_BLOCK_SIZE: return 65536;
    case GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT: return 256;
    case GL_MAX_VERTEX_UNIFORM_COMPONENTS: case GL_MAX_FRAGMENT_UNIFORM_COMPONENTS: return 4096;
    case GL_MAX_DRAW_BUFFERS: case GL_MAX_COLOR_ATTACHMENTS: case GL_STENCIL_BITS: return 8;
    case GL_MAX_SAMPLES: return 4;
    case GL_DEPTH_BITS: return 24;
    case GL_ACTIVE_TEXTURE: return GL_TEXTURE0+currentUnit;
    case GL_ARRAY_BUFFER_BINDING: return bufferName(GL_ARRAY_BUFFER);
    case GL_ELEMENT_ARRAY_BUFFER_BINDING: return bufferName(GL_ELEMENT_ARRAY_BUFFER);
    case GL_UNIFORM_BUFFER_BINDING: return bufferName(GL_UNIFORM_BUFFER);
    case GL_TEXTURE_BINDING_2D: return imageUnits[currentUnit][0];
    case GL_TEXTURE_BINDING_CUBE_MAP: return imageUnits[currentUnit][1];
    case GL_TEXTURE_BINDING_3D: return imageUnits[currentUnit][2];
    case GL_PACK_ALIGNMENT: return packAlign;
    case GL_UNPACK_ALIGNMENT: return unpackAlign;
    case 0x84FF: return 16;
    default: return 0;
    }
}
ENTRY(GetIntegerv) {
    if (!ARG(1))
        return;
    if (ARG(0) == GL_VIEWPORT) {
        wr32(ARG(1),viewport.originX);
        wr32(ARG(1)+4,viewport.originY);
        wr32(ARG(1)+8,viewport.width);
        wr32(ARG(1)+12,viewport.height);
    } else if (ARG(0) == GL_MAX_VIEWPORT_DIMS) {
        wr32(ARG(1),16384);
        wr32(ARG(1)+4,16384);
    } else
        wr32(ARG(1),limit(ARG(0)));
}
ENTRY(GetFloatv) {
    if (ARG(1))
        *(float *)G2H(ARG(1)) = limit(ARG(0));
}
static float textureValue(MTImage *im, unsigned parameter) {
    switch (parameter) {
    case GL_TEXTURE_MIN_FILTER: return im->filter.min;
    case GL_TEXTURE_MAG_FILTER: return im->filter.mag;
#ifdef RT32_METAL_TEXTURE_LEVELS
    case GL_TEXTURE_BASE_LEVEL: return im->baseLevel;
#endif
    case GL_TEXTURE_MAX_LEVEL: return im->maxLevel;
    case GL_TEXTURE_MIN_LOD: return im->filter.lodMin;
    case GL_TEXTURE_MAX_LOD: return im->filter.lodMax;
    case GL_TEXTURE_WRAP_S: return im->filter.wrap[0];
    case GL_TEXTURE_WRAP_T: return im->filter.wrap[1];
    case GL_TEXTURE_WRAP_R: return im->filter.wrap[2];
    default: return 0;
    }
}
ENTRY(GetTexParameterfv) {
    if (ARG(2))
        *(float *)G2H(ARG(2)) = textureValue(imageFor(ARG(0)),ARG(1));
}
ENTRY(GetTexParameteriv) { OUT(2,textureValue(imageFor(ARG(0)),ARG(1))); }
ENTRY(Flush) { submit(NO); }
ENTRY(Finish) { submit(YES); }
ENTRY(FenceSync) {
    unsigned name = nextName++;
    fences[@(name)] = submit(NO);
    RETURN(name);
}
ENTRY(DeleteSync) { [fences removeObjectForKey:@(ARG(0))]; }
static GLenum waitScheduledFence(dispatch_group_t done, uint64_t timeout) {
    if (!done)
        return GL_WAIT_FAILED;
    if (!timeout)
        queueStats.fencePolls++;
    if (signaled(done))
        return GL_ALREADY_SIGNALED;
    if (!timeout)
        return GL_TIMEOUT_EXPIRED;
    dispatch_time_t deadline = DISPATCH_TIME_FOREVER;
    if (timeout != UINT64_MAX)
        deadline = dispatch_time(DISPATCH_TIME_NOW, MIN(timeout, (uint64_t)INT64_MAX));
    unsigned before = stats.syncCount;
    BOOL finished = awaitCompletion(done, deadline, &queueStats.fenceNs);
    queueStats.fenceWaits += stats.syncCount - before;
    return finished ? GL_CONDITION_SATISFIED : GL_TIMEOUT_EXPIRED;
}
ENTRY(ClientWaitSync) {
    if (scheduleMetal) {
        uint64_t limit = ARG(2) | ((uint64_t)ARG(3) << 32);
        RETURN(waitScheduledFence(fences[@(ARG(0))], limit));
    }
    id<MTLCommandBuffer> f = fences[@(ARG(0))];
    if (!f)
        RETURN(GL_WAIT_FAILED);
    if (f.status == MTLCommandBufferStatusCompleted)
        RETURN(GL_ALREADY_SIGNALED);
    uint64_t timeout = ARG(2) | ((uint64_t)ARG(3) << 32);
    if (!timeout)
        RETURN(GL_TIMEOUT_EXPIRED);
    if (timeout == UINT64_MAX)
        waitForWork(f);
    else {
        dispatch_semaphore_t signal = dispatch_semaphore_create(0);
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0), ^{
            [f waitUntilCompleted];
            dispatch_semaphore_signal(signal);
        });
        uint64_t before = host_uptime_ns();
        long expired = dispatch_semaphore_wait(signal,dispatch_time(DISPATCH_TIME_NOW, MIN(timeout,(uint64_t)INT64_MAX)));
        stats.syncNs += host_uptime_ns() - before;
        stats.syncCount++;
        if (expired)
            RETURN(GL_TIMEOUT_EXPIRED);
    }
    RETURN(GL_CONDITION_SATISFIED);
}
ENTRY(GenFencesAPPLE) { generate(c); }
ENTRY(DeleteFencesAPPLE) { discard(c,fences); }
ENTRY(SetFenceAPPLE) { fences[@(ARG(0))] = submit(NO); }
ENTRY(TestFenceAPPLE) {
    if (scheduleMetal)
        RETURN(waitScheduledFence(fences[@(ARG(0))], 0) == GL_ALREADY_SIGNALED);
    id<MTLCommandBuffer> f = fences[@(ARG(0))];
    RETURN(f.status == MTLCommandBufferStatusCompleted);
}
ENTRY(FinishObjectAPPLE) { submit(YES); }
ENTRY(GenQueriesARB) { generate(c); }
ENTRY(DeleteQueriesARB) { discard(c,queries); }
ENTRY(BeginQueryARB) {
    if (scheduleMetal) {
        beginVisibility(ARG(1));
        return;
    }
    endPass();
    visibility = [gpu newBufferWithLength:8 options:MTLResourceStorageModeShared];
    memset(visibility.contents,0,8);
    currentQuery = ARG(1);
}
ENTRY(EndQueryARB) {
    if (scheduleMetal) {
        endVisibility();
        return;
    }
    endPass();
    if (visibility) {
        queries[@(currentQuery)] = @[visibility, batch()];
        visibility = nil;
    }
}
ENTRY(GetQueryObjectuivARB) {
    if (scheduleMetal) {
        BOOL result = visibilityResult(ARG(0), ARG(1) == GL_QUERY_RESULT_AVAILABLE);
        OUT(2, result);
        return;
    }
    NSArray *q = queries[@(ARG(0))];
    if (!q) {
        OUT(2,0);
        return;
    }
    id<MTLCommandBuffer> work = q[1];
    if (ARG(1) == GL_QUERY_RESULT_AVAILABLE) {
        OUT(2,work.status == MTLCommandBufferStatusCompleted);
        return;
    }
    if (work == commands)
        submit(NO);
    waitForWork(work);
    id<MTLBuffer> data = q[0];
    OUT(2,*(uint64_t *)data.contents);
}

ALIAS(ActiveTextureARB,ActiveTexture)
ALIAS(BindBufferARB,BindBuffer)
ALIAS(BindBufferBaseEXT,BindBufferBase)
ALIAS(BindFramebufferEXT,BindFramebuffer)
ALIAS(BindRenderbufferEXT,BindRenderbuffer)
ALIAS(BlendEquationSeparateEXT,BlendEquationSeparate)
ALIAS(BlendFuncSeparateEXT,BlendFuncSeparate)
ALIAS(BlitFramebufferEXT,BlitFramebuffer)
ALIAS(BufferDataARB,BufferData)
ALIAS(BufferSubDataARB,BufferSubData)
ALIAS(CompressedTexImage3DARB,CompressedTexImage3D)
ALIAS(DeleteBuffersARB,DeleteBuffers)
ALIAS(DeleteFramebuffersEXT,DeleteFramebuffers)
ALIAS(DeleteRenderbuffersEXT,DeleteRenderbuffers)
ALIAS(DisableVertexAttribArrayARB,DisableVertexAttribArray)
ALIAS(DrawBuffersARB,DrawBuffers)
ALIAS(EnableVertexAttribArrayARB,EnableVertexAttribArray)
ALIAS(FlushMappedBufferRangeAPPLE,FlushMappedBufferRange)
ALIAS(FramebufferRenderbufferEXT,FramebufferRenderbuffer)
ALIAS(FramebufferTexture2DEXT,FramebufferTexture2D)
ALIAS(GenBuffersARB,GenBuffers)
ALIAS(GenFramebuffersEXT,GenFramebuffers)
ALIAS(GenRenderbuffersEXT,GenRenderbuffers)
ALIAS(MapBufferARB,MapBuffer)
ALIAS(RenderbufferStorageEXT,RenderbufferStorage)
ALIAS(RenderbufferStorageMultisampleEXT,RenderbufferStorageMultisample)
ALIAS(StencilOpSeparateATI,StencilOpSeparate)
ALIAS(Uniform1iv,Uniform1fv)
ALIAS(Uniform2iv,Uniform2fv)
ALIAS(Uniform3iv,Uniform3fv)
ALIAS(Uniform4iv,Uniform4fv)
ALIAS(UnmapBufferARB,UnmapBuffer)
ALIAS(VertexAttribPointerARB,VertexAttribPointer)

// Hints and the guest driver's synchronization preferences have no storage
// side effects. Buffer writes here use immutable snapshots.
ENTRY(Hint) {}
ENTRY(BufferParameteriAPPLE) {
    if (fastBuffers && ARG(1) == GL_BUFFER_FLUSHING_UNMAP_APPLE)
        bound(ARG(0))->explicitAppleFlush = ARG(2) == 0;
}
ENTRY(ClampColorARB) {}
ENTRY(SampleMaski) {
    if (ARG(1) != UINT32_MAX)
        stopMetal(@"Per-sample masks are not implemented");
}
ENTRY(GetProgramivARB) { OUT(2,0); }
ENTRY(GetUniformBufferSizeEXT) { RETURN(0); }
#define UNAVAILABLE(name) ENTRY(name) { stopMetal([NSString stringWithFormat:@"Unsupported guest command %s",#name]); }
UNAVAILABLE(ActiveStencilFaceEXT)
UNAVAILABLE(AlphaFunc)
UNAVAILABLE(Begin)
UNAVAILABLE(BindProgramARB)
UNAVAILABLE(ClipPlane)
UNAVAILABLE(ColorMaterial)
UNAVAILABLE(DeleteProgramsARB)
UNAVAILABLE(End)
UNAVAILABLE(Fogf)
UNAVAILABLE(GenProgramsARB)
UNAVAILABLE(LightModelfv)
UNAVAILABLE(LightModeli)
UNAVAILABLE(Lightf)
UNAVAILABLE(Lightfv)
UNAVAILABLE(LoadIdentity)
UNAVAILABLE(LoadMatrixf)
UNAVAILABLE(Materialf)
UNAVAILABLE(Materialfv)
UNAVAILABLE(MatrixMode)
UNAVAILABLE(PopMatrix)
UNAVAILABLE(ProgramStringARB)
UNAVAILABLE(PushMatrix)
UNAVAILABLE(ShadeModel)
UNAVAILABLE(TexBuffer)
UNAVAILABLE(TexCoord2f)
UNAVAILABLE(TexEnvf)
UNAVAILABLE(TransformFeedbackVaryingsEXT)
UNAVAILABLE(UniformBufferEXT)
UNAVAILABLE(Vertex2f)

BOOL mt_start(CAMetalLayer *layer) {
    gpu = MTLCreateSystemDefaultDevice();
    queue = [gpu newCommandQueue];
    if (!gpu || !queue)
        return NO;
    surface = layer;
    surface.device = gpu;
    surface.pixelFormat = MTLPixelFormatBGRA8Unorm;
    surface.framebufferOnly = YES;
    surface.displaySyncEnabled = YES;
    setenv("RT32_METAL_FX","1",0);
    presenter = [[RT32MetalPresenter alloc] initWithDevice:gpu format:surface.pixelFormat];
    if (!presenter)
        return NO;
#ifdef RT32_METAL_TEXTURE_LEVELS
    fprintf(stderr, "[metal-native] texture_levels=resident\n");
#endif
    logFrames = !getenv("RT32_METAL_STATS") || strcmp(getenv("RT32_METAL_STATS"),"0");
    fastBuffers = rt32_game.gl_fast_buffers && !getenv("RT32_NO_MAPFIX");
    idlePages[0] = [NSMutableArray array];
    idlePages[1] = [NSMutableArray array];
    if (batchMode) {
        configureSchedule();
        const char *flipOption = getenv("RT32_METAL_LAYER_FLIP");
        layerFlip = asyncMetal && (!flipOption || strcmp(flipOption, "0") != 0);
        if (layerFlip)
            surface.opaque = YES;
        if (reduceTraffic && surface.opaque) {
            surface.framebufferOnly = NO;
            presenter.allowDirectScale = YES;
        }
        openPipelineCache();
        fprintf(stderr, "[metal-batch] workers=%u encoder_cache=1 frame_timing=1\n", PairWorkers);
    }
    buffers = [NSMutableDictionary dictionary];
    boundBuffers = [NSMutableDictionary dictionary];
    targets = [NSMutableDictionary dictionary];
    arrays = [NSMutableDictionary dictionary];
    images = [NSMutableDictionary dictionary];
    shaders = [NSMutableDictionary dictionary];
    programs = [NSMutableDictionary dictionary];
    samplers = [NSMutableDictionary dictionary];
    depthStates = [NSMutableDictionary dictionary];
    queries = [NSMutableDictionary dictionary];
    fences = [NSMutableDictionary dictionary];
    strings = [NSMutableDictionary dictionary];
    extensions = [NSMutableArray arrayWithArray:@[
        @"GL_ARB_vertex_buffer_object", @"GL_ARB_vertex_array_object", @"GL_ARB_uniform_buffer_object",
        @"GL_ARB_draw_elements_base_vertex", @"GL_ARB_draw_instanced", @"GL_ARB_instanced_arrays",
        @"GL_ARB_framebuffer_object", @"GL_EXT_framebuffer_object", @"GL_EXT_framebuffer_blit",
        @"GL_ARB_shader_objects", @"GL_ARB_vertex_shader", @"GL_ARB_fragment_shader",
        @"GL_ARB_half_float_vertex", @"GL_ARB_half_float_pixel", @"GL_ARB_texture_float",
        @"GL_ARB_texture_rg", @"GL_ARB_texture_non_power_of_two", @"GL_ARB_texture_cube_map",
        @"GL_ARB_depth_texture", @"GL_ARB_shadow", @"GL_EXT_packed_depth_stencil",
        @"GL_ARB_occlusion_query", @"GL_ARB_sync", @"GL_ARB_sampler_objects",
        @"GL_EXT_texture_filter_anisotropic", @"GL_ARB_texture_compression",
        @"GL_EXT_texture_compression_s3tc", @"GL_ARB_texture_compression_rgtc",
        @"GL_ARB_texture_swizzle", @"GL_EXT_texture_swizzle", @"GL_EXT_texture_sRGB", @"GL_EXT_texture_array", @"GL_ARB_draw_buffers",
        @"GL_EXT_blend_func_separate", @"GL_EXT_blend_equation_separate", @"GL_ARB_multitexture"
    ]];
    vao = [MTVertexArray new];
    arrays[@0] = vao;
    windowTarget = [MTTarget new];
    windowTarget->colors[0].name = nextName++;
    windowTarget->depth.name = nextName++;
    windowTarget->stencil = windowTarget->depth;
    readTarget = drawTarget = windowTarget;
    targets[@0] = windowTarget;
    resizeWindowImage(rt32_game.width ?: 1280,rt32_game.height ?: 720);
    depthState.func = GL_LESS;
    depthState.writable = YES;
    stencilTest(GL_FRONT_AND_BACK,GL_ALWAYS,0,255);
    stencilOps(GL_FRONT_AND_BACK,GL_KEEP,GL_KEEP,GL_KEEP);
    depthState.front.writeMask = depthState.back.writeMask = 255;
    factors(GL_ONE,GL_ZERO,GL_ONE,GL_ZERO);
    equations(GL_FUNC_ADD,GL_FUNC_ADD);
    for (unsigned i = 0; i < 8; i++)
        blend[i].mask = MTLColorWriteMaskAll;
    fprintf(stderr,"[metal-native] device=%s renderer=Metal layer=CAMetalLayer stream_buffers=%d parallel_shaders=%d\n",
            gpu.name.UTF8String, fastBuffers, parallelShaders);
    return YES;
}
