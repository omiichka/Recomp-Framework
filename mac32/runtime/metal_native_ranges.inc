// Vertex descriptors retain the low two bits of each attribute offset.
// Preserve the other bits in the binding and never renumber shader inputs.
typedef struct {
    uint64_t first, last;
    BOOL ready, valid;
} MTVertexBounds;

typedef struct {
    GLuint name;
    unsigned start, end, binding;
    NSUInteger offset;
} MTVertexSlice;

static MTVertexBounds vertexBounds(GLenum mode, unsigned first, unsigned count,
                                   unsigned stride, const uint8_t *indices, int base) {
    if (!indices)
        return (MTVertexBounds){first, (uint64_t)first + count - 1, YES, YES};

    uint32_t low = UINT32_MAX;
    uint32_t high = 0;
    BOOL strip = mode == GL_TRIANGLE_STRIP || mode == GL_LINE_STRIP;
    uint32_t restart = stride == 2 ? UINT16_MAX : UINT32_MAX;
    for (unsigned i = 0; i < count; i++) {
        uint32_t value = 0;
        // An unaligned guest index buffer is legal here.
        if (stride == 2)
            memcpy(&value, indices + i*2, 2);
        else
            memcpy(&value, indices + i*4, 4);
        if (strip && value == restart)
            continue;
        low = MIN(low, value);
        high = MAX(high, value);
    }
    int64_t begin = (int64_t)low + base;
    int64_t end = (int64_t)high + base;
    if (low > high || begin < 0 || end > UINT32_MAX)
        return (MTVertexBounds){0, 0, YES, NO};
    return (MTVertexBounds){(uint64_t)begin, (uint64_t)end, YES, YES};
}

// Interleaved position, UV and color attributes normally share one copy.
// Keep disjoint arrays separate even when they use the same guest store.
static unsigned planVertexSlice(MTVertexSlice *slices, unsigned *used, MTAttribute a,
                                MTGuestBuffer *buffer, MTVertexBounds bounds, unsigned instances) {
    unsigned width = elementBytes(a);
    unsigned stride = a.stride ?: width;
    if (a.divisor)
        bounds = (MTVertexBounds){0, (instances-1)/a.divisor, YES, YES};
    if (!bounds.valid || !stride || a.offset >= buffer->length ||
        width > buffer->length - a.offset ||
        bounds.last > (buffer->length - a.offset - width)/stride)
        return 0;

    unsigned start = (a.offset + (unsigned)bounds.first * stride) & ~3u;
    unsigned end = a.offset + (unsigned)bounds.last * stride + width;
    unsigned binding = a.offset & ~3u;
    for (unsigned i = 1; i <= *used; i++) {
        MTVertexSlice *slice = &slices[i];
        if (slice->name == a.buffer && start <= slice->end && end >= slice->start) {
            slice->start = MIN(slice->start, start);
            slice->end = MAX(slice->end, end);
            slice->binding = MIN(slice->binding, binding);
            return i;
        }
    }
    unsigned index = ++*used;
    slices[index] = (MTVertexSlice){a.buffer, start, end, binding, 0};
    return index;
}

static id<MTLBuffer> prepareIndices(MTGuestBuffer *ib, unsigned offset, unsigned bytes,
                                    NSUInteger *metalOffset) {
    if (ib->streaming || (fastBuffers && (offset & 3)))
        return copyStream(G2H(ib->address + offset), bytes, 0, metalOffset);
    if (offset & 3) {
        *metalOffset = 0;
        stats.otherBytes += bytes;
        return [gpu newBufferWithBytes:G2H(ib->address + offset) length:bytes
                               options:MTLResourceStorageModeShared];
    }
    *metalOffset = offset;
    return freeze(ib);
}
