static void apply_color(MTLRenderPipelineColorAttachmentDescriptor *attachment, const RT32ColorKey *key) {
    attachment.writeMask = key->mask;
    attachment.blendingEnabled = key->blend;
    if (!key->blend)
        return;
    attachment.rgbBlendOperation = key->rgb;
    attachment.alphaBlendOperation = key->alpha;
    attachment.sourceRGBBlendFactor = key->srcRGB;
    attachment.destinationRGBBlendFactor = key->dstRGB;
    attachment.sourceAlphaBlendFactor = key->srcAlpha;
    attachment.destinationAlphaBlendFactor = key->dstAlpha;
}

static MTLStencilDescriptor *metal_stencil_face(RT32StencilFace face) {
    MTLStencilDescriptor *desc = [MTLStencilDescriptor new];
    desc.stencilCompareFunction = face.compare;
    desc.readMask = face.readMask;
    desc.writeMask = face.writeMask;
    desc.stencilFailureOperation = face.fail;
    desc.depthFailureOperation = face.depthFail;
    desc.depthStencilPassOperation = face.pass;
    return desc;
}

static void copy_plane(id<MTLBlitCommandEncoder> blit, id<MTLBuffer> data, id<MTLTexture> dest,
                       MTLBlitOption option) {
    MTLSize size = MTLSizeMake(dest.width, dest.height, 1);
    [blit copyFromBuffer:data sourceOffset:0 sourceBytesPerRow:data.length / dest.height
       sourceBytesPerImage:data.length sourceSize:size toTexture:dest destinationSlice:0
          destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0) options:option];
}

static id<MTLDepthStencilState> attach_tests(id<MTLCommandBuffer> commands, NSDictionary *packet,
                                             MTLRenderPassDescriptor *pass, const RT32DrawState *state) {
    id<MTLTexture> color = pass.colorAttachments[0].texture;
    MTLPixelFormat format = state->color.attachment;
    id<MTLTexture> image = target(format, (unsigned)color.width, (unsigned)color.height, NO);
    if (!image || (state->depth && !packet[@"depthPlane"]) || (state->stencil && !packet[@"stencilPlane"]))
        return nil;
    MTLDepthStencilDescriptor *desc = [MTLDepthStencilDescriptor new];
    id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
    if (!blit)
        return nil;
    if (state->depth) {
        copy_plane(blit, packet[@"depthPlane"], image, state->stencil ? MTLBlitOptionDepthFromDepthStencil : 0);
        pass.depthAttachment.texture = image;
        pass.depthAttachment.loadAction = MTLLoadActionLoad;
        pass.depthAttachment.storeAction = MTLStoreActionDontCare;
        desc.depthCompareFunction = state->depthCompare;
        desc.depthWriteEnabled = state->depthWrite;
    }
    if (state->stencil) {
        copy_plane(blit, packet[@"stencilPlane"], image, state->depth ? MTLBlitOptionStencilFromDepthStencil : 0);
        pass.stencilAttachment.texture = image;
        pass.stencilAttachment.loadAction = MTLLoadActionLoad;
        pass.stencilAttachment.storeAction = MTLStoreActionDontCare;
        desc.frontFaceStencil = metal_stencil_face(state->front);
        desc.backFaceStencil = metal_stencil_face(state->back);
    }
    [blit endEncoding];
    return [current_device newDepthStencilStateWithDescriptor:desc];
}

static void set_raster(id<MTLRenderCommandEncoder> encoder, const RT32DrawState *state) {
    [encoder setFrontFacingWinding:state->winding];
    [encoder setCullMode:state->cull];
    [encoder setScissorRect:state->scissor];
    if (state->color.blend)
        [encoder setBlendColorRed:state->constant[0] green:state->constant[1]
                             blue:state->constant[2] alpha:state->constant[3]];
    if (state->stencil)
        [encoder setStencilFrontReferenceValue:state->front.reference backReferenceValue:state->back.reference];
}
