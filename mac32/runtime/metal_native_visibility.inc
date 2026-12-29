// Each encoder owns a fresh page. Metal can clear visibility storage at
// pass boundaries, so a query crossing a blit or clear gets another slot.
enum { VisibilitySlots = 512 };
#include "metal_native_query_page.inc"

@interface MTVisibilityPart : NSObject {
@public
    id<MTLBuffer> page;
    MTQueryPage *snapshot;
    NSUInteger offset;
    dispatch_group_t done;
    MTVisibilityPart *previous;
}
@end
@implementation MTVisibilityPart
@end

@interface MTVisibilityQuery : NSObject {
@public
    MTVisibilityPart *tail;
    BOOL visible;
}
@end
@implementation MTVisibilityQuery
@end

static id<MTLBuffer> beginVisibilityPage(void) {
    // A visibility buffer must be attached before opening the encoder.
    // Anticipate the last query depth target to avoid a full store/reload
    // of the scene just to enable the first visibility slot.
    BOOL anticipate = !asyncMetal && reduceTraffic && queryDepthName && drawTarget->depth.name == queryDepthName;
    if (!activeVisibility && !anticipate)
        return nil;
    visibilityPage = asyncMetal ? acquireVisibility() : sharedBuffer(VisibilitySlots * sizeof(uint64_t));
    memset(visibilityPage.contents, 0, visibilityPage.length);
    queueStats.pages++;
    return visibilityPage;
}

static void encodeVisibility(void) {
    if (reduceTraffic)
        queryDepthName = drawTarget->depth.name;
    MTVisibilityPart *part = [MTVisibilityPart new];
    if (asyncMetal)
        part->snapshot = openQueries;
    else
        part->page = visibilityPage;
    part->offset = nextVisibility;
    part->done = sceneCompletion();
    part->previous = activeVisibility->tail;
    activeVisibility->tail = part;
    [encoder setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:nextVisibility];
    nextVisibility += sizeof(uint64_t);
}

static void beginVisibility(GLuint name) {
    currentQuery = name;
    activeVisibility = [MTVisibilityQuery new];
    if (!encoder)
        return;
    if (!visibilityPage || nextVisibility >= visibilityPage.length) {
        endPass();
        return;
    }
    if (!nextVisibility)
        traffic.joinedQueries++;
    queueStats.sharedPass++;
    encodeVisibility();
}

static void endVisibility(void) {
    if (!activeVisibility)
        return;
    if (encoder)
        [encoder setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
    if (activeVisibility->tail && activeVisibility->tail->done == pendingScene)
        encodedQueries++;
    queries[@(currentQuery)] = activeVisibility;
    activeVisibility = nil;
}

static BOOL visibilityResult(GLuint name, BOOL poll) {
    MTVisibilityQuery *query = queries[@(name)];
    if (!query)
        return NO;
    if (poll)
        queueStats.polls++;
    else
        queueStats.reads++;

    // A guest may poll in a loop before presenting. Commit once to let
    // the GPU make progress without waiting for it on the polling path.
    if (query->tail && query->tail->done == pendingScene) {
        queueStats.forced++;
        submit(NO);
    }
    unsigned before = stats.syncCount;
    for (MTVisibilityPart *part = query->tail; part; part = part->previous) {
        dispatch_group_t ready = part->snapshot ? part->snapshot->ready : part->done;
        if (poll) {
            if (!signaled(ready)) {
                queueStats.pollMisses++;
                return NO;
            }
        } else {
            awaitCompletion(ready, DISPATCH_TIME_FOREVER, &queueStats.queryNs);
            if (part->snapshot) {
                traffic.pageReads++;
                if (!signaled(part->done))
                    traffic.earlyReads++;
            }
        }
    }
    if (poll)
        return YES;
    if (stats.syncCount == before)
        queueStats.ready++;
    else
        queueStats.queryWaits++;

    // Preserve the existing Boolean result across all parts. Retain the
    // answer for repeated reads, freeing the backing pages after first use.
    for (MTVisibilityPart *part = query->tail; part; part = part->previous) {
        NSUInteger slot = part->offset / sizeof(uint64_t);
        const uint64_t *legacy = part->page.contents;
        if (part->snapshot ? part->snapshot->values[slot] : legacy[slot]) {
            query->visible = YES;
            break;
        }
    }
    query->tail = nil;
    return query->visible;
}
