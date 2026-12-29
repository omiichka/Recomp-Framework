// Scheduling is opt-in. Only the render thread edits these counters and
// advances the frame ring. Metal handlers only signal their own groups.
static BOOL scheduleMetal, reduceTraffic, asyncMetal;
static void finishVisibilityPage(void);
static uint64_t streamBatch = 1;
static unsigned queryDepthName;
static BOOL clearPending;
static void flushPendingClear(void);
typedef struct {
    unsigned mergedClears, joinedQueries, stagedUploads, uniformReuses, skippedBlits;
    unsigned uploadEncoders, reusedPages, querySignals, pageReads, earlyReads;
    unsigned omittedAttachments, mergedCopies;
    uint64_t stagedBytes, uniformBytes, copiedPixels, skippedPixels;
} MTTrafficStats;
static MTTrafficStats traffic;

enum { FrameLimit = 3 };
static dispatch_group_t inFlight[FrameLimit];
static unsigned frameSlot;
static dispatch_group_t pendingScene, lastCompletion;
static id<MTLBuffer> visibilityPage;
static NSUInteger nextVisibility;
static unsigned encodedQueries;
@class MTVisibilityQuery;
static MTVisibilityQuery *activeVisibility;

typedef struct {
    unsigned reads, ready, polls, pollMisses, queryWaits, forced, early;
    unsigned pages, sharedPass, keptPass, empty, fencePolls, fenceWaits;
    uint64_t queryNs, fenceNs, finishNs, readbackNs, throttleNs;
} MTQueueStats;
static MTQueueStats queueStats;

static void configureSchedule(void) {
#if defined(RT32_METAL_SCHEDULING) && defined(RT32_METAL_BATCH)
    const char *value = getenv("RT32_METAL_SCHEDULING");
    scheduleMetal = !value || strcmp(value, "0") != 0;
#ifdef RT32_METAL_BANDWIDTH
    const char *bandwidth = getenv("RT32_METAL_BANDWIDTH");
    reduceTraffic = scheduleMetal && (!bandwidth || strcmp(bandwidth, "0") != 0);
#ifdef RT32_METAL_ASYNC
    const char *asyncValue = getenv("RT32_METAL_ASYNC");
    asyncMetal = reduceTraffic && (!asyncValue || strcmp(asyncValue, "0") != 0);
    fprintf(stderr, "[metal-async] enabled=%d\n", asyncMetal);
#endif
    fprintf(stderr, "[metal-bandwidth] enabled=%d\n", reduceTraffic);
#endif
    fprintf(stderr, "[metal-queue] scheduling=%d frame_limit=%u\n",
            scheduleMetal, scheduleMetal ? FrameLimit : 0u);
#endif
}

static BOOL signaled(dispatch_group_t group) {
    return dispatch_group_wait(group, DISPATCH_TIME_NOW) == 0;
}

// A poll never enters this function. Count only waits that encountered
// unfinished work, even if the callback raced the blocking call.
static BOOL awaitCompletion(dispatch_group_t group, dispatch_time_t deadline, uint64_t *elapsed) {
    if (signaled(group))
        return YES;
    uint64_t start = host_uptime_ns();
    long expired = dispatch_group_wait(group, deadline);
    uint64_t duration = host_uptime_ns() - start;
    *elapsed += duration;
    stats.syncNs += duration;
    stats.syncCount++;
    return !expired;
}

static void acquireFrameSlot(void) {
    dispatch_group_t oldest = inFlight[frameSlot];
    if (oldest) {
        awaitCompletion(oldest, DISPATCH_TIME_FOREVER, &queueStats.throttleNs);
        inFlight[frameSlot] = nil;
    }
}

// Queries share one completion per command buffer. The group is entered
// before exposing any slot, including those polled before the first commit.
static dispatch_group_t sceneCompletion(void) {
    if (!pendingScene) {
        pendingScene = dispatch_group_create();
        dispatch_group_enter(pendingScene);
    }
    return pendingScene;
}

static dispatch_group_t trackCompletion(BOOL finalPass) {
    if (finalPass) {
        lastCompletion = dispatch_group_create();
        dispatch_group_enter(lastCompletion);
    } else {
        lastCompletion = sceneCompletion();
        pendingScene = nil;
        encodedQueries = 0;
    }
    return lastCompletion;
}

static void reportSchedule(unsigned frame, BOOL report) {
    if (report) {
        fprintf(stderr, "[metal-sync] frame=%u reads=%u ready=%u polls=%u pending=%u "
                "query_waits=%u query_ms=%.3f query_submits=%u early_submits=%u "
                "query_pages=%u shared_pass=%u kept_pass=%u skipped_submits=%u "
                "fence_polls=%u fence_waits=%u fence_ms=%.3f finish_ms=%.3f "
                "readback_ms=%.3f throttle_ms=%.3f\n",
                frame, queueStats.reads, queueStats.ready, queueStats.polls, queueStats.pollMisses,
                queueStats.queryWaits, queueStats.queryNs / 1e6, queueStats.forced, queueStats.early,
                queueStats.pages, queueStats.sharedPass, queueStats.keptPass, queueStats.empty,
                queueStats.fencePolls, queueStats.fenceWaits, queueStats.fenceNs / 1e6,
                queueStats.finishNs / 1e6, queueStats.readbackNs / 1e6, queueStats.throttleNs / 1e6);
    }
    queueStats = (MTQueueStats){0};
}
