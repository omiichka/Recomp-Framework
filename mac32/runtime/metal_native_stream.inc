// The render thread only appends. A page may be overwritten from zero again
// only after the command buffer using it has finished (including mid-frame
// submits for queries, fences and texture transfers).
enum { SmallPage = 256 * 1024, LargePage = 8 * 1024 * 1024 };
static NSMutableArray<id<MTLBuffer>> *idlePages[2];
static NSMutableArray<id<MTLBuffer>> *batchPages;
static id<MTLBuffer> writingPage[2];
static NSUInteger writeCursor[2];

static id<MTLBuffer> sharedBuffer(NSUInteger length) {
    id<MTLBuffer> data = [gpu newBufferWithLength:length options:MTLResourceStorageModeShared];
    if (!data)
        stopMetal(@"Metal upload allocation failed");
    return data;
}

static id<MTLBuffer> acquirePage(unsigned kind) {
    NSMutableArray *pool = idlePages[kind];
    id<MTLBuffer> data;
    @synchronized (pool) {
        data = pool.lastObject;
        if (data)
            [pool removeLastObject];
    }
    if (!data) {
        data = sharedBuffer(kind ? LargePage : SmallPage);
        stats.pageAllocations++;
    } else {
        stats.pageReuses++;
    }
    if (!batchPages)
        batchPages = [NSMutableArray array];
    [batchPages addObject:data];
    return data;
}

static void retirePages(id<MTLCommandBuffer> work) {
    if (!batchPages)
        return;
    NSArray *pages = batchPages;
    batchPages = nil;
    for (unsigned kind = 0; kind < 2; kind++) {
        writingPage[kind] = nil;
        writeCursor[kind] = 0;
    }
    [work addCompletedHandler:^(id<MTLCommandBuffer> done) {
        for (id<MTLBuffer> data in pages) {
            NSMutableArray *pool = idlePages[data.length == LargePage];
            @synchronized (pool) {
                if (pool.count < 8)
                    [pool addObject:data];
            }
        }
    }];
}

// The prefix lets Metal keep the original first vertex and base vertex.
// Earlier slices may occupy that address space, but this draw never reads it.
static id<MTLBuffer> reservePageRange(NSUInteger bytes, NSUInteger prefix, NSUInteger *offset) {
    NSUInteger extent = prefix + bytes;
    if (extent > LargePage) {
        *offset = prefix;
        return sharedBuffer(extent);
    }
    unsigned kind = extent > SmallPage;
    NSUInteger cursor = MAX(writeCursor[kind], prefix);
    if (!writingPage[kind] || cursor + bytes > writingPage[kind].length) {
        writingPage[kind] = acquirePage(kind);
        cursor = prefix;
    }
    *offset = cursor;
    writeCursor[kind] = (cursor + bytes + 255) & ~(NSUInteger)255;
    return writingPage[kind];
}

static id<MTLBuffer> reserveStream(NSUInteger bytes, NSUInteger prefix, NSUInteger *offset) {
    stats.streamBytes += bytes;
    stats.slices++;
    return reservePageRange(bytes, prefix, offset);
}

static id<MTLBuffer> copyStream(const void *src, NSUInteger bytes, NSUInteger prefix, NSUInteger *offset) {
    id<MTLBuffer> data = reserveStream(bytes, prefix, offset);
    memcpy((uint8_t *)data.contents + *offset, src, bytes);
    return data;
}
