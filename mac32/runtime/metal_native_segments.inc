// Startup lookups are immutable. Only archiveQueue mutates the manifest.
// Never append to the file Metal is reading or serialize a writer twice.
static NSDictionary *startupBinaries;
static NSMutableDictionary *archiveNames;
static NSMutableArray *pendingVariants;
static NSMutableSet *attemptedVariants;
static unsigned savedBinaryCount;
enum { VariantsPerArchive = 32 };

static NSString *variantID(NSString *programName, NSData *layout) {
    NSData *digest = digestForLayouts(layout);
    NSString *suffix = [[NSString alloc] initWithData:digest encoding:NSASCIIStringEncoding];
    return [programName stringByAppendingString:suffix];
}

static NSURL *segmentURL(NSString *identifier) {
    NSString *leaf = [NSString stringWithFormat:@"part-%@.metallib", identifier];
    return [archiveURL.URLByDeletingLastPathComponent URLByAppendingPathComponent:leaf];
}

static void indexSegments(NSDictionary *files, BOOL legacy) {
    NSMutableDictionary *opened = [NSMutableDictionary dictionary];
    NSMutableDictionary *byPipeline = [NSMutableDictionary dictionary];
    archiveNames = [NSMutableDictionary dictionary];
    pendingVariants = [NSMutableArray array];
    attemptedVariants = [NSMutableSet set];
    for (NSString *name in priorRecipes) {
        for (NSData *key in priorRecipes[name]) {
            NSString *identifier = variantID(name, key);
            NSString *file = legacy ? @"base" : files[identifier];
            if (![file isKindOfClass:NSString.class])
                continue;
            id<MTLBinaryArchive> binary = readArchive;
            if (![file isEqual:@"base"]) {
                NSUUID *uuid = [[NSUUID alloc] initWithUUIDString:file];
                if (!uuid)
                    continue;
                binary = opened[file];
                if (!binary) {
                    MTLBinaryArchiveDescriptor *desc = [MTLBinaryArchiveDescriptor new];
                    desc.url = segmentURL(uuid.UUIDString);
                    binary = [gpu newBinaryArchiveWithDescriptor:desc error:NULL];
                    if (binary)
                        opened[file] = binary;
                }
            }
            if (binary) {
                archiveNames[identifier] = file;
                byPipeline[@[name, key]] = binary;
            }
        }
    }
    startupBinaries = [byPipeline copy];
    fprintf(stderr, "[metal-cache] parts=%lu indexed=%lu layouts=%u\n",
            (unsigned long)opened.count, (unsigned long)startupBinaries.count, recipeCount);
}

static id<MTLBinaryArchive> lookupBinary(NSString *name, NSData *key) {
    if (!asyncMetal)
        return readArchive;
    if (!name || !key)
        return nil;
    return startupBinaries[@[name, key]];
}

static void enqueueVariant(NSString *name, NSData *key, MTLRenderPipelineDescriptor *descriptor) {
    NSString *identifier = variantID(name, key);
    if (archiveNames[identifier] || [attemptedVariants containsObject:identifier])
        return;
    NSArray *known = savedRecipes[name] ?: @[];
    if (![known containsObject:key]) {
        if (recipeCount >= MaxRecipes || known.count >= MaxVariants)
            return;
        savedRecipes[name] = [known arrayByAddingObject:key];
        recipeCount++;
    }
    [attemptedVariants addObject:identifier];
    [pendingVariants addObject:@[identifier, descriptor]];
    scheduleSave(2);
}

// A failed pack may leave a writer empty. Split only encoding failures,
// never filesystem errors. Layouts remain useful for prewarming either way.
static BOOL packSegment(NSArray *items, BOOL *canSplit) {
    NSError *issue = nil;
    MTLBinaryArchiveDescriptor *desc = [MTLBinaryArchiveDescriptor new];
    id<MTLBinaryArchive> writer = [gpu newBinaryArchiveWithDescriptor:desc error:&issue];
    if (!writer) {
        logCacheError("create-part", issue);
        return NO;
    }
    for (NSArray *item in items) {
        if (![writer addRenderPipelineFunctionsWithDescriptor:item[1] error:&issue]) {
            logCacheError("add-part", issue);
            *canSplit = YES;
            return NO;
        }
    }
    NSString *file = NSUUID.UUID.UUIDString;
    NSURL *url = segmentURL(file);
    // The part is invisible to readers until the manifest is atomically
    // replaced. Reject unreadable output before adding it to that manifest.
    NSFileManager *fm = NSFileManager.defaultManager;
    if (![writer serializeToURL:url error:&issue]) {
        logCacheError("pack-part", issue);
        *canSplit = [issue.domain isEqual:@"MTLBinaryArchiveDomain"] && issue.code == 3;
        [fm removeItemAtURL:url error:NULL];
        return NO;
    }
    desc.url = url;
    if (![fm attributesOfItemAtPath:url.path error:&issue].fileSize ||
        ![gpu newBinaryArchiveWithDescriptor:desc error:&issue]) {
        logCacheError("read-part", issue);
        [fm removeItemAtURL:url error:NULL];
        return NO;
    }
    for (NSArray *item in items)
        archiveNames[item[0]] = file;
    savedBinaryCount += (unsigned)items.count;
    return YES;
}

static void saveSegment(NSArray *items, unsigned *attempts) {
    if (!*attempts || !items.count)
        return;
    (*attempts)--;
    BOOL split = NO;
    @autoreleasepool {
        if (packSegment(items, &split) || !split || items.count == 1)
            return;
    }
    NSUInteger mid = items.count / 2;
    saveSegment([items subarrayWithRange:NSMakeRange(0, mid)], attempts);
    saveSegment([items subarrayWithRange:NSMakeRange(mid, items.count - mid)], attempts);
}

static void publishSegments(void) {
    NSUInteger count = pendingVariants.count;
    savedBinaryCount = 0;
    for (NSUInteger i = 0; i < count; i += VariantsPerArchive) {
        NSUInteger length = MIN((NSUInteger)VariantsPerArchive, count - i);
        unsigned attempts = 15;
        saveSegment([pendingVariants subarrayWithRange:NSMakeRange(i, length)], &attempts);
    }
    [pendingVariants removeAllObjects];
    BOOL saved = replaceLayouts();
    fprintf(stderr, "[metal-cache] variants=%u saved=%d binary=%d packed=%u layout_only=%lu retry=%u\n",
            recipeCount, saved, saved && archiveNames.count == recipeCount, savedBinaryCount,
            (unsigned long)(recipeCount - archiveNames.count), cacheRetries);
    if (!saved && cacheRetries < 3) {
        scheduleSave(1u << cacheRetries);
        cacheRetries++;
    } else {
        cacheRetries = 0;
    }
}
