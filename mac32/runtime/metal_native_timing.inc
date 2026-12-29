// One record spans all scene submits, including early commits for queries,
// and the separate presentation command buffer on the same Metal queue.
@interface MTFrameClock : NSObject {
@public
    dispatch_group_t pending;
    unsigned submitted, valid;
    double busyMs, firstStart, lastEnd, presentMs;
}
@end
@implementation MTFrameClock
@end

static MTFrameClock *frameClock;
static unsigned latestGPUFrame;
static double latestGPUTime = -1;

static void trackGPU(id<MTLCommandBuffer> work, BOOL finalPass) {
    if (!frameClock) {
        frameClock = [MTFrameClock new];
        frameClock->pending = dispatch_group_create();
    }
    MTFrameClock *clock = frameClock;
    clock->submitted++;
    dispatch_group_enter(clock->pending);
    [work addCompletedHandler:^(id<MTLCommandBuffer> done) {
        checkCommands(done);
        double start = done.GPUStartTime;
        double end = done.GPUEndTime;
        if (start > 0 && end > start) {
            @synchronized (clock) {
                if (!clock->valid || start < clock->firstStart)
                    clock->firstStart = start;
                clock->lastEnd = MAX(clock->lastEnd, end);
                clock->busyMs += (end - start) * 1000;
                if (finalPass)
                    clock->presentMs = (end - start) * 1000;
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
    static dispatch_queue_t reports;
    if (!reports)
        reports = dispatch_queue_create("mac32.gpu.times", DISPATCH_QUEUE_SERIAL);
    dispatch_group_notify(clock->pending, reports, ^{
        double ms = clock->valid ? clock->busyMs : -1;
        double span = clock->valid ? (clock->lastEnd - clock->firstStart) * 1000 : -1;
        @synchronized ([MTFrameClock class]) {
            if (frame > latestGPUFrame && clock->valid) {
                latestGPUTime = ms;
                latestGPUFrame = frame;
            }
        }
        if (report)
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
