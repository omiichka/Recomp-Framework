// The regular command buffer retains bound resources through completion.
// These pointers serve only as identity tokens until a new encoder starts.
typedef struct {
    const void *buffers[2][31], *textures[2][16], *samplers[2][16];
    NSUInteger offsets[2][31];
    unsigned neutral;
} MTBoundState;
static MTBoundState boundState;

static void encodeBuffer(unsigned stage, unsigned slot, id<MTLBuffer> data, NSUInteger offset) {
    const void *token = (__bridge const void *)data;
    if (batchMode && boundState.buffers[stage][slot] == token) {
        if (boundState.offsets[stage][slot] == offset) {
            stats.stateSkips++;
            return;
        }
        if (stage)
            [encoder setFragmentBufferOffset:offset atIndex:slot];
        else
            [encoder setVertexBufferOffset:offset atIndex:slot];
        stats.offsetChanges++;
    } else {
        if (stage)
            [encoder setFragmentBuffer:data offset:offset atIndex:slot];
        else
            [encoder setVertexBuffer:data offset:offset atIndex:slot];
        boundState.buffers[stage][slot] = token;
        if (!stage)
            boundState.neutral &= ~(1u << slot);
    }
    boundState.offsets[stage][slot] = offset;
}

static void encodeNeutral(unsigned slot) {
    if (batchMode && (boundState.neutral & (1u << slot))) {
        stats.stateSkips++;
        return;
    }
    const float neutral[4] = {0, 0, 0, 1};
    [encoder setVertexBytes:neutral length:16 atIndex:slot];
    boundState.neutral |= 1u << slot;
    boundState.buffers[0][slot] = NULL;
}

static void encodeTexture(unsigned stage, unsigned slot, id<MTLTexture> tex, id<MTLSamplerState> sampler) {
    const void *textureToken = (__bridge const void *)tex;
    const void *samplerToken = (__bridge const void *)sampler;
    if (!batchMode || boundState.textures[stage][slot] != textureToken) {
        if (stage)
            [encoder setFragmentTexture:tex atIndex:slot];
        else
            [encoder setVertexTexture:tex atIndex:slot];
        boundState.textures[stage][slot] = textureToken;
    } else {
        stats.stateSkips++;
    }
    if (!batchMode || boundState.samplers[stage][slot] != samplerToken) {
        if (stage)
            [encoder setFragmentSamplerState:sampler atIndex:slot];
        else
            [encoder setVertexSamplerState:sampler atIndex:slot];
        boundState.samplers[stage][slot] = samplerToken;
    } else {
        stats.stateSkips++;
    }
}

static void prepareLayout(MTProgram *p) {
    p->inputCount = 0;
    for (NSDictionary *input in p->stages[0][@"inputs"]) {
        unsigned location = [input[@"location"] unsignedIntValue];
        unsigned guest = [p->attributes[input[@"name"]] unsignedIntValue];
        if (p->inputCount >= 16 || location >= 16 || guest >= 16)
            stopMetal(@"Invalid vertex input");
        p->inputs[p->inputCount++] = (MTInputSlot){location, guest};
    }
    for (unsigned stage = 0; stage < 2; stage++) {
        NSDictionary *info = p->stages[stage];
        MTStageLayout *layout = &p->layout[stage];
        layout->blockCount = 0;
        layout->textureCount = 0;
        for (NSDictionary *block in info[@"ubos"]) {
            NSString *name = block[@"name"];
            unsigned slot = [block[@"binding"] unsignedIntValue];
            unsigned index = [p->blockIndices[name] unsignedIntValue];
            if (layout->blockCount >= 15 || slot >= 15 || index >= 64)
                stopMetal(@"Invalid Metal uniform slot");
            unsigned length = [block[@"block_size"] unsignedIntValue];
            layout->blocks[layout->blockCount++] = (MTBlockSlot){slot, index, length, [name isEqual:@"RT32Plain"]};
        }
        for (NSDictionary *binding in info[@"textures"]) {
            unsigned slot = [binding[@"binding"] unsignedIntValue];
            unsigned location = [p->locations[binding[@"name"]] unsignedIntValue];
            NSString *type = binding[@"type"];
            unsigned target = [type containsString:@"Cube"] ? 1 : [type containsString:@"3D"] ? 2 :
                              [type containsString:@"Array"] ? 3 : [type containsString:@"2DMS"] ? 4 : 0;
            if (layout->textureCount >= 16 || slot >= 16)
                stopMetal(@"Invalid Metal texture slot");
            layout->textures[layout->textureCount++] = (MTTextureSlot){slot, target, location};
        }
    }
}

static unsigned unitForLocation(unsigned location) {
    if (location < 64)
        return program->textureUnits[location];
    id value = program->values[@(location)];
    if ([value isKindOfClass:NSNumber.class])
        return [value unsignedIntValue];
    unsigned unit = 0;
    if (value && [(NSData *)value length] >= 4)
        memcpy(&unit, [(NSData *)value bytes], 4);
    return unit;
}

static MTGuestBuffer *blockBuffer(MTBlockSlot block) {
    return guestBuffer(uniformPoints[program->bufferPoints[block.index]]);
}

static void prepareBlocks(void) {
    for (unsigned stage = 0; stage < 2; stage++) {
        MTStageLayout *layout = &program->layout[stage];
        for (unsigned i = 0; i < layout->blockCount; i++) {
            MTBlockSlot block = layout->blocks[i];
            if (block.plain)
                continue;
            MTGuestBuffer *buffer = blockBuffer(block);
            if (buffer && !buffer->streaming)
                freeze(buffer);
        }
    }
}

// Both shader stages often bind the same immutable prefix of a streaming
// block. Offsets and pages are valid only within the current command buffer.
static id<MTLBuffer> uniformSlice(MTGuestBuffer *buffer, NSUInteger size, NSUInteger *offset) {
    if (!reduceTraffic || buffer->mapped || size > LargePage)
        return copyStream(G2H(buffer->address), size, 0, offset);
    if (buffer->uniformBatch == streamBatch && buffer->uniformSize >= size) {
        *offset = buffer->uniformOffset;
        traffic.uniformReuses++;
        traffic.uniformBytes += size;
        return buffer->uniformPage;
    }
    id<MTLBuffer> page = copyStream(G2H(buffer->address), size, 0, offset);
    buffer->uniformSize = size;
    buffer->uniformOffset = *offset;
    buffer->uniformPage = page;
    buffer->uniformBatch = streamBatch;
    return page;
}

static void bindStage(unsigned stage) {
    MTStageLayout *layout = &program->layout[stage];
    for (unsigned i = 0; i < layout->blockCount; i++) {
        MTBlockSlot block = layout->blocks[i];
        id<MTLBuffer> data;
        NSUInteger offset = 0;
        if (block.plain) {
            NSDictionary *info = program->stages[stage];
            data = plainBlock(info, info[@"ubos"][i], &offset);
        } else {
            MTGuestBuffer *buffer = blockBuffer(block);
            if (!buffer || !buffer->length || buffer->length < block.length)
                stopMetal(@"Missing or short uniform buffer");
            if (buffer->streaming)
                data = uniformSlice(buffer, block.length ?: buffer->length, &offset);
            else
                data = buffer->snapshot;
        }
        if (!data)
            stopMetal(@"Missing uniform storage");
        encodeBuffer(stage, block.slot, data, offset);
    }
    for (unsigned i = 0; i < layout->textureCount; i++) {
        MTTextureSlot binding = layout->textures[i];
        unsigned unit = unitForLocation(binding.location);
        if (unit >= 32)
            stopMetal(@"Invalid guest texture unit");
        MTImage *im = textureForUnit(unit, binding.target);
        if (!im || !im->tex)
            stopMetal([NSString stringWithFormat:@"Missing texture on unit %u", unit]);
        MTImage *sampler = samplerForUnit(unit, im);
        encodeTexture(stage, binding.slot, sampledImage(im), samplingState(sampler));
    }
}
