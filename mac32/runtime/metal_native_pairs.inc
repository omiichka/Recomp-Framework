// One process per serial queue. Only that queue touches its request pipe
// and getline stream. Workers never mutate guest programs or frame counters.
static dispatch_queue_t lanes[PairWorkers];
static dispatch_semaphore_t pairRoom;
static NSMutableArray<MTProgram *> *linking;
static NSCache *pairCache;
static unsigned nextLane;

static void startPairWorkers(void) {
    linking = [NSMutableArray array];
    pairCache = [NSCache new];
    pairCache.countLimit = 1024;
    pairRoom = dispatch_semaphore_create(PairBacklog);
    for (unsigned i = 0; i < PairWorkers; i++)
        lanes[i] = dispatch_queue_create("mac32.shader.pair", DISPATCH_QUEUE_SERIAL);
}

static MTPairJob *enqueuePair(NSDictionary *input) {
    if (!pairRoom)
        startPairWorkers();
    NSArray *key = @[input[@"vert"], input[@"frag"], input[@"outputs"]];
    MTPairJob *job = [pairCache objectForKey:key];
    if (job) {
        stats.pairHits++;
        return job;
    }
    uint64_t before = host_uptime_ns();
    dispatch_semaphore_wait(pairRoom, DISPATCH_TIME_FOREVER);
    stats.pairWaitNs += host_uptime_ns() - before;
    unsigned lane = nextLane++ % PairWorkers;
    job = [MTPairJob new];
    job->ready = dispatch_group_create();
    [pairCache setObject:job forKey:key];
    stats.pairQueued++;
    dispatch_group_async(job->ready, lanes[lane], ^{
        @autoreleasepool {
            uint64_t start = host_uptime_ns();
            job->result = requestPair(input, lane);
            job->elapsed = host_uptime_ns() - start;
            dispatch_semaphore_signal(pairRoom);
        }
    });
    return job;
}

// Uniform locations and block indices are guest handles, not Metal slots.
// Reserve handles for simple declarations queried immediately after linking.
// Unknown names and preprocessor-dependent layouts require actual reflection.
static void reserveHandles(MTProgram *p, NSString *source) {
    static NSRegularExpression *comments, *declarations, *directives;
    if (!comments) {
        comments = [NSRegularExpression regularExpressionWithPattern:@"(?s:/\\*.*?\\*/)|//[^\\n]*"
                                                             options:0 error:NULL];
        directives = [NSRegularExpression regularExpressionWithPattern:@"(?m)^\\s*#\\s*(if|ifdef|ifndef|include)\\b"
                                                               options:0 error:NULL];
        declarations = [NSRegularExpression regularExpressionWithPattern:
            @"\\buniform\\s+(?:(?:lowp|mediump|highp)\\s+)?(?:[iu]?sampler\\w+\\s+(\\w+)\\s*;|(\\w+)\\s*\\{)"
                                                               options:0 error:NULL];
    }
    NSString *clean = [comments stringByReplacingMatchesInString:source options:0
                              range:NSMakeRange(0,source.length) withTemplate:@" "];
    NSRange all = NSMakeRange(0, clean.length);
    if ([directives firstMatchInString:clean options:0 range:all])
        return;
    for (NSTextCheckingResult *match in [declarations matchesInString:clean options:0 range:all]) {
        NSRange sampler = [match rangeAtIndex:1];
        if (sampler.location != NSNotFound) {
            locationFor(p, [clean substringWithRange:sampler]);
        } else {
            NSString *name = [clean substringWithRange:[match rangeAtIndex:2]];
            if (!p->blockIndices[name] && p->blockIndices.count < 64)
                p->blockIndices[name] = @(p->blockIndices.count);
        }
    }
}

static void prepareWarmPipelines(MTProgram *p);
static void prepareLayout(MTProgram *p);

static void acceptPair(MTProgram *p, NSDictionary *pair) {
    reflectStage(p, 0, pair[@"vert"]);
    reflectStage(p, 1, pair[@"frag"]);
    prepareLayout(p);
    if (batchMode)
        prepareWarmPipelines(p);
}

static void finishPair(MTProgram *p) {
    MTPairJob *job = p->pending;
    if (!job)
        return;
    uint64_t start = host_uptime_ns();
    dispatch_group_wait(job->ready, DISPATCH_TIME_FOREVER);
    stats.pairWaitNs += host_uptime_ns() - start;
    if (!job->counted) {
        stats.translationNs += job->elapsed;
        if ([job->result[@"cache_hit"] boolValue])
            stats.diskHits++;
        else
            stats.translations++;
        job->counted = YES;
    }
    p->pending = nil;
    acceptPair(p, job->result);
}

// Poll without waiting. Preparing finished programs during loading allows
// Metal to compile their functions while later pairs are still translating.
static void drainPairs(void) {
    for (NSUInteger i = linking.count; i > 0; i--) {
        MTProgram *p = linking[i - 1];
        MTPairJob *job = p->pending;
        if (job && dispatch_group_wait(job->ready, DISPATCH_TIME_NOW))
            continue;
        if (job)
            finishPair(p);
        [linking removeObjectAtIndex:i - 1];
    }
}
