// One record spans all scene submits, including early commits for queries,
// and the separate presentation command buffer on the same Metal queue.
typedef struct {
    double start, end;
} MTGPUInterval;

@interface MTFrameClock : NSObject {
@public
    dispatch_group_t pending;
    unsigned submitted, valid;
    double busyMs, firstStart, lastEnd, presentMs;
    double sceneEnd, presentStart, presentEnd;
    NSMutableData *intervals;
}
@end
@implementation MTFrameClock
@end

static int compareGPUStarts(const void *left, const void *right) {
    const MTGPUInterval *a = left;
    const MTGPUInterval *b = right;
    return (a->start > b->start) - (a->start < b->start);
}

// A later buffer may start before its predecessor finishes. Count the
// union of timestamp intervals, excluding both overlap and idle gaps.
// This is elapsed coverage, not a measure of shader-core utilization.
static double coveredGPUTime(MTFrameClock *clock) {
    if (!clock->valid)
        return -1;
    if (!clock->intervals)
        return clock->busyMs;
    MTGPUInterval *ranges = clock->intervals.mutableBytes;
    qsort(ranges, clock->valid, sizeof *ranges, compareGPUStarts);
    double end = 0;
    double seconds = 0;
    for (unsigned i = 0; i < clock->valid; i++) {
        double begin = MAX(end, ranges[i].start);
        if (ranges[i].end > begin)
            seconds += ranges[i].end - begin;
        end = MAX(end, ranges[i].end);
    }
    return seconds * 1000;
}

static MTFrameClock *frameClock;
static unsigned latestGPUFrame;
static double latestGPUTime = -1;

static void trackGPU(id<MTLCommandBuffer> work, BOOL finalPass) {
    if (!frameClock) {
        frameClock = [MTFrameClock new];
        frameClock->pending = dispatch_group_create();
        if (reduceTraffic)
            frameClock->intervals = [NSMutableData dataWithCapacity:4 * sizeof(MTGPUInterval)];
    }
    MTFrameClock *clock = frameClock;
    dispatch_group_t completed = scheduleMetal ? trackCompletion(finalPass) : nil;
    clock->submitted++;
    dispatch_group_enter(clock->pending);
    [work addCompletedHandler:^(id<MTLCommandBuffer> done) {
        checkCommands(done);
        if (completed)
            dispatch_group_leave(completed);
        double start = done.GPUStartTime;
        double end = done.GPUEndTime;
        if (start > 0 && end > start) {
            @synchronized (clock) {
                if (!clock->valid || start < clock->firstStart)
                    clock->firstStart = start;
                clock->lastEnd = MAX(clock->lastEnd, end);
                clock->busyMs += (end - start) * 1000;
                if (clock->intervals) {
                    MTGPUInterval interval = {start, end};
                    [clock->intervals appendBytes:&interval length:sizeof interval];
                }
                if (finalPass) {
                    clock->presentMs = (end - start) * 1000;
                    clock->presentStart = start;
                    clock->presentEnd = end;
                } else {
                    clock->sceneEnd = MAX(clock->sceneEnd, end);
                }
                clock->valid++;
            }
        }
        dispatch_group_leave(clock->pending);
    }];
}

static void publishGPU(unsigned frame, BOOL report) {
    MTFrameClock *clock = frameClock;
    frameClock = nil;
    if (!clock)
        return;
    // Publish only after every scene and presentation submit has entered
    // this group. No more work can be appended to it after this point.
    if (scheduleMetal) {
        inFlight[frameSlot] = clock->pending;
        frameSlot = (frameSlot + 1) % FrameLimit;
    }
    static dispatch_queue_t reports;
    if (!reports)
        reports = dispatch_queue_create("mac32.gpu.times", DISPATCH_QUEUE_SERIAL);
    dispatch_group_notify(clock->pending, reports, ^{
        double ms = coveredGPUTime(clock);
        double span = clock->valid ? (clock->lastEnd - clock->firstStart) * 1000 : -1;
        @synchronized ([MTFrameClock class]) {
            if (frame > latestGPUFrame && clock->valid) {
                latestGPUTime = ms;
                latestGPUFrame = frame;
            }
        }
        if (report && clock->intervals) {
            double tail = MAX(0.0, clock->presentEnd - MAX(clock->sceneEnd, clock->presentStart)) * 1000;
            fprintf(stderr, "[metal-gpu] frame=%u gpu_ms=%.3f span_ms=%.3f present_ms=%.3f "
                    "timed=%u submits=%u sum_ms=%.3f present_tail_ms=%.3f\n",
                    frame, ms, span, clock->presentMs, clock->valid, clock->submitted,
                    clock->busyMs, tail);
        } else if (report)
            fprintf(stderr, "[metal-gpu] frame=%u gpu_ms=%.3f span_ms=%.3f present_ms=%.3f timed=%u submits=%u\n",
                    frame, ms, span, clock->presentMs, clock->valid, clock->submitted);
    });
}

static void waitForWork(id<MTLCommandBuffer> work) {
    uint64_t before = host_uptime_ns();
    [work waitUntilCompleted];
    stats.syncNs += host_uptime_ns() - before;
    stats.syncCount++;
}
