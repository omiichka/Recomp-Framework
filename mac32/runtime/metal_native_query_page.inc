// One event closes a complete pass, never an individual draw. Only the
// render thread encodes work. The listener publishes immutable CPU results.
static id<MTLSharedEvent> queryEvent;
static MTLSharedEventListener *queryListener;
static uint64_t eventValue;
static NSMutableArray<id<MTLBuffer>> *idleVisibility;

@interface MTQueryPage : NSObject {
@public
    dispatch_group_t ready;
    uint8_t values[VisibilitySlots];
}
@end
@implementation MTQueryPage
@end
static MTQueryPage *openQueries;

static id<MTLBuffer> acquireVisibility(void) {
    if (!idleVisibility) {
        idleVisibility = [NSMutableArray array];
        queryEvent = [gpu newSharedEvent];
        if (queryEvent) {
            dispatch_queue_t notify = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
            queryListener = [[MTLSharedEventListener alloc] initWithDispatchQueue:notify];
        }
    }
    id<MTLBuffer> buffer = nil;
    @synchronized (idleVisibility) {
        buffer = idleVisibility.lastObject;
        if (buffer)
            [idleVisibility removeLastObject];
    }
    if (buffer)
        traffic.reusedPages++;
    else
        buffer = sharedBuffer(VisibilitySlots * sizeof(uint64_t));
    openQueries = [MTQueryPage new];
    openQueries->ready = dispatch_group_create();
    dispatch_group_enter(openQueries->ready);
    return buffer;
}

static void publishQueries(MTQueryPage *page, id<MTLBuffer> buffer, NSUInteger count) {
    const uint64_t *slots = buffer.contents;
    for (NSUInteger i = 0; i < count; i++)
        page->values[i] = slots[i] != 0;
    dispatch_group_leave(page->ready);
    @synchronized (idleVisibility) {
        if (idleVisibility.count < 8)
            [idleVisibility addObject:buffer];
    }
}

// The result buffer is shared and no later encoder references it. A page
// can be recycled after the copy, even when the guest reads several frames later.
static void finishVisibilityPage(void) {
    MTQueryPage *page = openQueries;
    openQueries = nil;
    id<MTLBuffer> buffer = visibilityPage;
    NSUInteger count = nextVisibility / sizeof(uint64_t);
    if (queryEvent && queryListener) {
        uint64_t point = ++eventValue;
        [queryEvent notifyListener:queryListener atValue:point
                             block:^(id<MTLSharedEvent> event, uint64_t value) {
            publishQueries(page, buffer, count);
        }];
        [commands encodeSignalEvent:queryEvent value:point];
        traffic.querySignals++;
    } else {
        [commands addCompletedHandler:^(id<MTLCommandBuffer> done) {
            checkCommands(done);
            publishQueries(page, buffer, count);
        }];
    }
}
