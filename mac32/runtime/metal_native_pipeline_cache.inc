// Lookups use an immutable startup archive. All mutation and serialization
// use a second archive on one background queue.
static id<MTLBinaryArchive> readArchive, writeArchive;
static NSURL *archiveURL, *recipesURL;
static NSDictionary *priorRecipes;
static NSMutableDictionary *savedRecipes;
static dispatch_queue_t archiveQueue, warmQueue;
static BOOL saveScheduled;
static unsigned recipeCount;
enum { MaxRecipes = 4096, MaxVariants = 32 };

static NSString *programFingerprint(MTProgram *p) {
    HostSha256 hash;
    host_sha256_start(&hash);
    for (unsigned stage = 0; stage < 2; stage++) {
        NSData *bytes = [p->stages[stage][@"msl"] dataUsingEncoding:NSUTF8StringEncoding];
        uint64_t size = bytes.length;
        host_sha256_add(&hash, &size, sizeof size);
        host_sha256_add(&hash, bytes.bytes, bytes.length);
    }
    char hex[65];
    host_sha256_finish(&hash, hex);
    return [NSString stringWithUTF8String:hex];
}

static NSData *digestForLayouts(NSData *bytes) {
    HostSha256 hash;
    host_sha256_start(&hash);
    host_sha256_add(&hash, bytes.bytes, bytes.length);
    char hex[65];
    host_sha256_finish(&hash, hex);
    return [NSData dataWithBytes:hex length:64];
}

// Do not pass incomplete or corrupted layout records to Metal.
static NSDictionary *loadRecipes(void) {
    NSDictionary *disk = [NSDictionary dictionaryWithContentsOfURL:recipesURL];
    NSData *bytes = disk[@"layouts"];
    if (![bytes isKindOfClass:NSData.class] || bytes.length > 16*1024*1024 ||
        ![digestForLayouts(bytes) isEqual:disk[@"digest"]])
        return @{};
    id stored = [NSPropertyListSerialization propertyListWithData:bytes options:0 format:NULL error:NULL];
    if (![stored isKindOfClass:NSDictionary.class])
        return @{};
    NSMutableDictionary *result = [NSMutableDictionary dictionary];
    for (NSString *name in stored) {
        NSArray *items = stored[name];
        if (![items isKindOfClass:NSArray.class] || items.count > MaxVariants)
            continue;
        NSMutableArray *keys = [NSMutableArray array];
        for (NSData *key in items) {
            if (recipeCount >= MaxRecipes)
                break;
            if ([key isKindOfClass:NSData.class] && key.length == sizeof(MTPipelineKey)) {
                [keys addObject:key];
                recipeCount++;
            }
        }
        if (keys.count)
            result[name] = [keys copy];
    }
    return [result copy];
}

static void openPipelineCache(void) {
    if (getenv("RT32_NO_PIPELINE_CACHE"))
        return;
    NSFileManager *fm = NSFileManager.defaultManager;
    NSURL *root = [fm URLsForDirectory:NSCachesDirectory inDomains:NSUserDomainMask].firstObject;
    if (!root)
        return;
    NSOperatingSystemVersion os = NSProcessInfo.processInfo.operatingSystemVersion;
    NSString *folder = [NSString stringWithFormat:@"Recomp-Framework/pso-v1-%llx-%ld.%ld-%zu",
                        (unsigned long long)gpu.registryID, (long)os.majorVersion, (long)os.minorVersion,
                        sizeof(MTPipelineKey)];
    NSURL *dir = [root URLByAppendingPathComponent:folder isDirectory:YES];
    NSError *issue = nil;
    if (![fm createDirectoryAtURL:dir withIntermediateDirectories:YES attributes:nil error:&issue]) {
        fprintf(stderr, "[metal-cache] unavailable: %s\n", issue.localizedDescription.UTF8String);
        return;
    }
    archiveURL = [dir URLByAppendingPathComponent:@"scene.metallib"];
    recipesURL = [dir URLByAppendingPathComponent:@"layouts.plist"];
    MTLBinaryArchiveDescriptor *desc = [MTLBinaryArchiveDescriptor new];
    if ([fm fileExistsAtPath:archiveURL.path]) {
        desc.url = archiveURL;
        readArchive = [gpu newBinaryArchiveWithDescriptor:desc error:&issue];
        if (!readArchive) {
            fprintf(stderr, "[metal-cache] stale archive: %s\n", issue.localizedDescription.UTF8String);
            desc.url = nil;
        }
    }
    writeArchive = [gpu newBinaryArchiveWithDescriptor:desc error:&issue];
    priorRecipes = loadRecipes();
    savedRecipes = [priorRecipes mutableCopy];
    archiveQueue = dispatch_queue_create("mac32.pipelines.save", DISPATCH_QUEUE_SERIAL);
    warmQueue = dispatch_queue_create("mac32.pipelines.warm", DISPATCH_QUEUE_SERIAL);
    fprintf(stderr, "[metal-cache] archive=%d writable=%d variants=%u\n",
            readArchive != nil, writeArchive != nil, recipeCount);
}

static void savePipelines(void) {
    saveScheduled = NO;
    NSData *bytes = [NSPropertyListSerialization dataWithPropertyList:savedRecipes
                       format:NSPropertyListBinaryFormat_v1_0 options:0 error:NULL];
    BOOL saved = NO;
    if (bytes) {
        NSDictionary *disk = @{@"layouts":bytes, @"digest":digestForLayouts(bytes)};
        saved = [disk writeToURL:recipesURL atomically:YES];
    }
    NSURL *tmp = [archiveURL.URLByDeletingLastPathComponent URLByAppendingPathComponent:NSUUID.UUID.UUIDString];
    NSError *issue = nil;
    BOOL binary = writeArchive && [writeArchive serializeToURL:tmp error:&issue];
    if (binary)
        binary = rename(tmp.fileSystemRepresentation, archiveURL.fileSystemRepresentation) == 0;
    if (!binary)
        [NSFileManager.defaultManager removeItemAtURL:tmp error:NULL];
    fprintf(stderr, "[metal-cache] variants=%u saved=%d binary=%d\n", recipeCount, saved, binary);
}

static void rememberPipeline(NSString *name, NSData *key, MTLRenderPipelineDescriptor *desc) {
    if (!archiveQueue || !name)
        return;
    MTLRenderPipelineDescriptor *copy = [desc copy];
    copy.binaryArchives = @[];
    dispatch_async(archiveQueue, ^{
        @autoreleasepool {
            NSArray *known = savedRecipes[name] ?: @[];
            BOOL exists = [known containsObject:key];
            if (exists && readArchive)
                return;
            if (!exists) {
                if (recipeCount >= MaxRecipes || known.count >= MaxVariants)
                    return;
                savedRecipes[name] = [known arrayByAddingObject:key];
                recipeCount++;
            }
            if (writeArchive) {
                NSError *issue = nil;
                if (![writeArchive addRenderPipelineFunctionsWithDescriptor:copy error:&issue])
                    fprintf(stderr, "[metal-cache] archive failed: %s\n", issue.localizedDescription.UTF8String);
            }
            if (!saveScheduled) {
                saveScheduled = YES;
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), archiveQueue, ^{
                    @autoreleasepool {
                        savePipelines();
                    }
                });
            }
        }
    });
}

static id<MTLRenderPipelineState> makePipeline(MTLRenderPipelineDescriptor *desc, NSError **issue) {
    if (readArchive) {
        desc.binaryArchives = @[readArchive];
        id<MTLRenderPipelineState> state = [gpu newRenderPipelineStateWithDescriptor:desc error:issue];
        if (state)
            return state;
        desc.binaryArchives = @[];
    }
    return [gpu newRenderPipelineStateWithDescriptor:desc error:issue];
}

@interface MTWarmJob : NSObject {
@public
    BOOL claimed;
    dispatch_group_t ready;
    id<MTLRenderPipelineState> state;
}
@end
@implementation MTWarmJob
@end

static void prepareWarmPipelines(MTProgram *p) {
    if (!warmQueue)
        return;
    p->cacheID = programFingerprint(p);
    NSArray *keys = priorRecipes[p->cacheID];
    if (!keys.count)
        return;
    p->warm = [NSMutableDictionary dictionary];
    MTStageBuild *vertex = p->builds[0];
    MTStageBuild *fragment = p->builds[1];
    for (NSData *key in keys) {
        MTWarmJob *job = [MTWarmJob new];
        job->ready = dispatch_group_create();
        p->warm[key] = job;
        stats.warmQueued++;
        dispatch_async(warmQueue, ^{
            @autoreleasepool {
                dispatch_group_wait(vertex->ready, DISPATCH_TIME_FOREVER);
                dispatch_group_wait(fragment->ready, DISPATCH_TIME_FOREVER);
                if (!vertex->function || !fragment->function)
                    return;
                @synchronized (job) {
                    if (job->claimed)
                        return;
                    job->claimed = YES;
                    dispatch_group_enter(job->ready);
                }
                MTPipelineKey layout;
                memcpy(&layout, key.bytes, sizeof layout);
                MTLRenderPipelineDescriptor *desc = pipelineDescriptor(layout, vertex->function, fragment->function);
                NSError *issue = nil;
                job->state = makePipeline(desc, &issue);
                dispatch_group_leave(job->ready);
            }
        });
    }
}

// Foreground draws overtake queued prewarms. Only join an already running
// job for this exact shader pair and vertex/attachment/blending layout.
static id<MTLRenderPipelineState> takeWarmPipeline(MTProgram *p, NSData *key) {
    MTWarmJob *job = p->warm[key];
    if (!job)
        return nil;
    [p->warm removeObjectForKey:key];
    @synchronized (job) {
        if (!job->claimed) {
            job->claimed = YES;
            return nil;
        }
    }
    uint64_t start = host_uptime_ns();
    dispatch_group_wait(job->ready, DISPATCH_TIME_FOREVER);
    stats.pipelineNs += host_uptime_ns() - start;
    if (job->state)
        stats.warmHits++;
    return job->state;
}
