// Each encoder owns a fresh page. Metal can clear visibility storage at
// pass boundaries, so a query crossing a blit or clear gets another slot.
enum { VisibilitySlots = 512 };
@interface MTVisibilityPart : NSObject {
@public
    id<MTLBuffer> page;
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
    if (!activeVisibility)
        return nil;
    visibilityPage = sharedBuffer(VisibilitySlots * sizeof(uint64_t));
    memset(visibilityPage.contents, 0, visibilityPage.length);
    queueStats.pages++;
    return visibilityPage;
}

static void encodeVisibility(void) {
    MTVisibilityPart *part = [MTVisibilityPart new];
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
        if (poll) {
            if (!signaled(part->done)) {
                queueStats.pollMisses++;
                return NO;
            }
        } else {
            awaitCompletion(part->done, DISPATCH_TIME_FOREVER, &queueStats.queryNs);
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
        const uint8_t *bytes = part->page.contents;
        if (*(const uint64_t *)(bytes + part->offset)) {
            query->visible = YES;
            break;
        }
    }
    query->tail = nil;
    return query->visible;
}
