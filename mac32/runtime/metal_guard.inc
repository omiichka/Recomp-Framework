// Validation is local to this process. Do not persist approvals across
// relinks or promote a comparison that touched no visible pixels.
static NSMutableDictionary *guard_history;
static NSArray *guard_pending;
static unsigned guard_accepted;
static unsigned guard_rejected;

void rt32_guard_relink(unsigned program) {
    for (NSArray *key in guard_history.allKeys) {
        if ([key[0] unsignedIntValue] == program)
            [guard_history removeObjectForKey:key];
    }
}

static NSArray *guard_key(NSDictionary *packet) {
    NSNumber *program = @(pass_value(GL_CURRENT_PROGRAM));
    NSMutableArray *layout = [NSMutableArray array];
    NSDictionary *streams = packet[@"streams"];
    for (NSNumber *slot in [streams.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
        NSDictionary *s = streams[slot];
        [layout addObject:@[slot, s[@"type"], s[@"components"], s[@"normalized"], s[@"integer"]]];
    }
    return @[program, packet[@"definition"][@"directory"], packet[@"drawState"],
             packet[@"width"], packet[@"height"], [layout copy]];
}

// Return negative to keep GL, positive to compare, zero to replace.
static int guard_decision(NSDictionary *packet) {
    NSArray *key = guard_key(packet);
    if (!guard_history)
        guard_history = [NSMutableDictionary dictionary];
    NSNumber *record = guard_history[key];
    if (!record && guard_history.count >= 256)
        return -1;
    int count = record.intValue;
    if (count < 0)
        return -1;
    if (count < 3 || count >= 122) {
        guard_pending = key;
        return 1;
    }
    guard_history[key] = @(count + 1);
    return 0;
}

static void guard_result(BOOL valid, unsigned affected, unsigned different) {
    NSArray *key = guard_pending;
    guard_pending = nil;
    if (!key)
        return;
    if (!valid || different) {
        guard_history[key] = @(-1);
        guard_rejected++;
        fprintf(stderr, "[metal-guard] program %u blocked, %u differing pixels, %u blocked states\n",
                [key[0] unsignedIntValue], different, guard_rejected);
        return;
    }
    if (!affected)
        return;
    int count = [guard_history[key] intValue];
    if (count >= 122)
        count = 2;
    else if (count == 2) {
        guard_accepted++;
        fprintf(stderr, "[metal-guard] program %u passed, %u approved states\n",
                [key[0] unsignedIntValue], guard_accepted);
    }
    guard_history[key] = @(count + 1);
}
