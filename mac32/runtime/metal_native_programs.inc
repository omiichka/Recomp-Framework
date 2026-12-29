#include "metal_compiler_bytes.h"
#import <dispatch/dispatch.h>

#ifdef RT32_METAL_PARALLEL_SHADERS
static const BOOL parallelShaders = YES;
#else
static const BOOL parallelShaders = NO;
#endif

// A program can be relinked while an old immutable translation is pending.
@interface MTPairJob : NSObject {
@public
    dispatch_group_t ready;
    NSDictionary *result;
    uint64_t elapsed;
    BOOL counted;
}
@end
@implementation MTPairJob
@end

typedef struct {
    unsigned location, guest;
} MTInputSlot;
typedef struct {
    unsigned slot, index, length;
    BOOL plain;
} MTBlockSlot;
typedef struct {
    unsigned slot, target, location;
} MTTextureSlot;
typedef struct {
    unsigned blockCount, textureCount;
    MTBlockSlot blocks[15];
    MTTextureSlot textures[16];
} MTStageLayout;
@interface MTStageBuild : NSObject {
@public
    dispatch_group_t ready;
    id<MTLFunction> function;
    NSString *failure;
}
@end
@implementation MTStageBuild
@end
@interface MTGuestShader : NSObject {
@public
    GLenum type;
    NSString *source;
}
@end
@implementation MTGuestShader
@end
@interface MTProgram : NSObject {
@public
    MTGuestShader *vs, *fs;
    NSMutableDictionary *attributes, *outputs, *pipelines, *locations, *values, *blockIndices;
    NSDictionary *stages[2];
    MTStageBuild *builds[2];
    unsigned bufferPoints[64];
    unsigned generation;
    MTPairJob *pending;
    MTInputSlot inputs[16];
    unsigned inputCount;
    MTStageLayout layout[2];
    unsigned textureUnits[64];
    NSMutableDictionary *warm;
    NSString *cacheID;
    NSData *recentKey;
    id<MTLRenderPipelineState> recentPSO;
    NSMutableDictionary *boundAttributes;
}
@end
@implementation MTProgram
- (instancetype)init {
    if ((self = [super init])) {
        attributes = [NSMutableDictionary dictionary];
        boundAttributes = [NSMutableDictionary dictionary];
        outputs = [NSMutableDictionary dictionary];
        pipelines = [NSMutableDictionary dictionary];
        locations = [NSMutableDictionary dictionary];
        blockIndices = [NSMutableDictionary dictionary];
        values = [NSMutableDictionary dictionary];
    }
    return self;
}
@end
static MTProgram *program;
static unsigned programsLinked;
enum { PairWorkers = 3, PairBacklog = 12 };
static NSTask *compilers[PairWorkers];
static NSFileHandle *writers[PairWorkers];
static FILE *readers[PairWorkers];
static NSMutableDictionary *functionsBySource;

static NSDictionary *requestPair(NSDictionary *input, unsigned lane) {
    NSTask *compiler = compilers[lane];
    if (!compiler) {
        compiler = [NSTask new];
        compiler.executableURL = [NSURL fileURLWithPath:@"/usr/bin/python3"];
        NSString *script = [[NSString alloc] initWithBytes:metal_compiler_py length:metal_compiler_py_len
                                                 encoding:NSUTF8StringEncoding];
        compiler.arguments = @[@"-I", @"-u", @"-c", script, parallelShaders ? @"parallel" : @"serial"];
        NSPipe *send = [NSPipe pipe];
        NSPipe *receive = [NSPipe pipe];
        compiler.standardInput = send;
        compiler.standardOutput = receive;
        NSError *error = nil;
        if (![compiler launchAndReturnError:&error])
            stopMetal(error.description);
        compilers[lane] = compiler;
        writers[lane] = send.fileHandleForWriting;
        readers[lane] = fdopen(dup(receive.fileHandleForReading.fileDescriptor), "r");
        if (!readers[lane])
            stopMetal(@"Shader worker pipe unavailable");
    }
    NSMutableData *message = [[NSJSONSerialization dataWithJSONObject:input options:0 error:nil] mutableCopy];
    [message appendBytes:"\n" length:1];
    NSError *issue = nil;
    if (![writers[lane] writeData:message error:&issue])
        stopMetal(issue.description);
    char *line = NULL;
    size_t size = 0;
    ssize_t n = getline(&line, &size, readers[lane]);
    if (n <= 0)
        stopMetal(@"Shader worker stopped");
    NSData *response = [NSData dataWithBytesNoCopy:line length:n freeWhenDone:YES];
    NSDictionary *json = [NSJSONSerialization JSONObjectWithData:response options:0 error:&issue];
    if (!json || json[@"error"]) {
        fprintf(stderr,"[metal-link] failed in shader worker %u\n",lane);
        stopMetal(json[@"error"] ?: issue.description);
    }
    return json;
}

static NSDictionary *compilePair(NSDictionary *input) {
    // BindFragDataLocation can mutate outputs on a later relink. Freeze
    // that part of the key before it enters the cache.
    static NSCache *links;
    if (parallelShaders && !links) {
        links = [NSCache new];
        links.countLimit = 256;
    }
    NSArray *key = @[input[@"vert"], input[@"frag"], [input[@"outputs"] copy]];
    NSDictionary *pair = [links objectForKey:key];
    if (pair) {
        stats.pairHits++;
        return pair;
    }
    uint64_t start = host_uptime_ns();
    pair = requestPair(input, 0);
    stats.translationNs += host_uptime_ns() - start;
    if ([pair[@"cache_hit"] boolValue])
        stats.diskHits++;
    else
        stats.translations++;
    [links setObject:pair forKey:key];
    return pair;
}

static MTStageBuild *buildStage(NSString *source, unsigned stage) {
    if (!functionsBySource)
        functionsBySource = [NSMutableDictionary dictionary];
    MTStageBuild *job = functionsBySource[source];
    if (job)
        return job;

    job = [MTStageBuild new];
    job->ready = dispatch_group_create();
    NSString *entry = stage ? @"scene_frag" : @"scene_vert";
    MTLCompileOptions *options = [MTLCompileOptions new];
    options.fastMathEnabled = NO;
    options.preserveInvariance = YES;
    stats.functionBuilds++;
    if (parallelShaders) {
        dispatch_group_enter(job->ready);
        [gpu newLibraryWithSource:source options:options completionHandler:^(id<MTLLibrary> library, NSError *error) {
            job->function = [library newFunctionWithName:entry];
            if (!job->function)
                job->failure = error.description ?: @"Missing translated entry point";
            dispatch_group_leave(job->ready);
        }];
    } else {
        NSError *issue = nil;
        uint64_t start = host_uptime_ns();
        id<MTLLibrary> library = [gpu newLibraryWithSource:source options:options error:&issue];
        job->function = [library newFunctionWithName:entry];
        stats.functionWaitNs += host_uptime_ns() - start;
        if (!job->function)
            stopMetal(issue.description ?: @"Missing translated entry point");
    }
    functionsBySource[source] = job;
    return job;
}

static id<MTLFunction> stageFunction(MTStageBuild *job) {
    if (parallelShaders) {
        uint64_t start = host_uptime_ns();
        dispatch_group_wait(job->ready, DISPATCH_TIME_FOREVER);
        stats.functionWaitNs += host_uptime_ns() - start;
        if (!job->function)
            stopMetal(job->failure);
    }
    return job->function;
}

static NSNumber *locationFor(MTProgram *p, NSString *name) {
    if (!p->locations[name])
        p->locations[name] = @(p->locations.count);
    return p->locations[name];
}

static void reflectStage(MTProgram *p, unsigned stage, NSDictionary *info) {
    p->stages[stage] = info;
    p->builds[stage] = buildStage(info[@"msl"], stage);
    if (!stage)
        for (NSDictionary *a in info[@"inputs"])
            if (!p->attributes[a[@"name"]])
                p->attributes[a[@"name"]] = a[@"location"];
    for (NSDictionary *tex in info[@"textures"])
        locationFor(p,tex[@"name"]);
    for (NSDictionary *block in info[@"ubos"]) {
        NSString *name = block[@"name"];
        if ([name isEqual:@"RT32Plain"]) {
            for (NSDictionary *member in info[@"types"][block[@"type"]][@"members"])
                locationFor(p,member[@"name"]);
        } else if (!p->blockIndices[name]) {
            if (p->blockIndices.count >= 64)
                stopMetal(@"Uniform block table full");
            p->blockIndices[name] = @(p->blockIndices.count);
        }
    }
}

#include "metal_native_pairs.inc"

ENTRY(CreateShader) {
    MTGuestShader *s = [MTGuestShader new];
    s->type = ARG(0);
    shaders[@(nextName)] = s;
    RETURN(nextName++);
}
ENTRY(ShaderSource) {
    MTGuestShader *s = shaders[@(ARG(0))];
    if (!s)
        stopMetal(@"Missing shader handle");
    NSMutableData *text = [NSMutableData data];
    for (unsigned i = 0; i < ARG(1); i++) {
        const char *part = G2H(rd32(ARG(2)+4*i));
        int size = ARG(3) ? (int)rd32(ARG(3)+4*i) : -1;
        [text appendBytes:part length:size < 0 ? strlen(part) : (size_t)size];
    }
    s->source = [[NSString alloc] initWithData:text encoding:NSUTF8StringEncoding];
    if (!s->source)
        stopMetal(@"Non-UTF8 shader source");
}
ENTRY(CompileShader) {
    // Translation needs both linked stages to agree on their interface.
    MTGuestShader *s = shaders[@(ARG(0))];
    if (!s || !s->source.length)
        stopMetal(@"Shader has no source");
}
ENTRY(GetShaderiv) {
    MTGuestShader *s = shaders[@(ARG(0))];
    unsigned value = 0;
    if (s) {
        switch (ARG(1)) {
        case GL_SHADER_TYPE: value = s->type; break;
        case GL_COMPILE_STATUS: value = s->source.length != 0; break;
        case GL_SHADER_SOURCE_LENGTH: value = s->source.length + 1; break;
        }
    }
    OUT(2,value);
}
ENTRY(GetShaderInfoLog) {
    OUT(2,0);
    if (ARG(1) && ARG(3))
        *(char *)G2H(ARG(3)) = 0;
}
ENTRY(DeleteShader) { [shaders removeObjectForKey:@(ARG(0))]; }
ENTRY(CreateProgram) {
    programs[@(nextName)] = [MTProgram new];
    RETURN(nextName++);
}
static MTProgram *getProgram(unsigned handle) {
    MTProgram *p = programs[@(handle)];
    if (!p)
        stopMetal([NSString stringWithFormat:@"Unknown shader program %u",handle]);
    return p;
}
static NSString *symbol(uint32_t address) {
    return [NSString stringWithUTF8String:G2H(address)];
}
ENTRY(AttachShader) {
    MTProgram *p = getProgram(ARG(0));
    MTGuestShader *s = shaders[@(ARG(1))];
    if (!s)
        stopMetal(@"Unknown attached shader");
    if (s->type == GL_VERTEX_SHADER)
        p->vs = s;
    else if (s->type == GL_FRAGMENT_SHADER)
        p->fs = s;
    else
        stopMetal(@"Unsupported shader stage");
}
ENTRY(BindAttribLocation) {
    MTProgram *p = getProgram(ARG(0));
    p->boundAttributes[symbol(ARG(2))] = @(ARG(1));
}
ENTRY(BindFragDataLocation) { getProgram(ARG(0))->outputs[symbol(ARG(2))] = @(ARG(1)); }
ENTRY(LinkProgram) {
    @autoreleasepool {
        MTProgram *p = getProgram(ARG(0));
        if (!p->vs || !p->fs)
            stopMetal(@"Expected a vertex and fragment pair");
        if (batchMode)
            drainPairs();
        NSDictionary *input = @{@"vert":p->vs->source, @"frag":p->fs->source, @"outputs":[p->outputs copy]};
        if (p->pending)
            [linking removeObjectIdenticalTo:p];
        p->attributes = [p->boundAttributes mutableCopy];
        p->recentPSO = nil;
        p->recentKey = nil;
        p->warm = nil;
        p->cacheID = nil;
        memset(p->textureUnits, 0, sizeof p->textureUnits);
        [p->pipelines removeAllObjects];
        [p->locations removeAllObjects];
        [p->values removeAllObjects];
        [p->blockIndices removeAllObjects];
        memset(p->bufferPoints,0,sizeof p->bufferPoints);
        if (batchMode) {
            p->pending = enqueuePair(input);
            reserveHandles(p, input[@"vert"]);
            reserveHandles(p, input[@"frag"]);
            [linking addObject:p];
        } else {
            acceptPair(p, compilePair(input));
        }
        p->generation++;
        programsLinked++;
        if (programsLinked == 1 || !(programsLinked % 100))
            fprintf(stderr, "[metal-link] requested pairs=%u\n",programsLinked);
    }
}
ENTRY(ValidateProgram) {
    if (!getProgram(ARG(0))->generation)
        stopMetal(@"Attempted to validate an unlinked program");
}
ENTRY(UseProgram) { program = ARG(0) ? getProgram(ARG(0)) : nil; }
ENTRY(DeleteProgram) { [programs removeObjectForKey:@(ARG(0))]; }
ENTRY(GetProgramiv) {
    MTProgram *p = getProgram(ARG(0));
    unsigned result = 0;
    if (p->pending && ARG(1) != GL_ATTACHED_SHADERS)
        finishPair(p);
    switch (ARG(1)) {
    case GL_LINK_STATUS: case GL_VALIDATE_STATUS: result = p->generation != 0; break;
    case GL_ACTIVE_UNIFORMS: result = p->locations.count; break;
    case GL_ACTIVE_ATTRIBUTES: result = p->attributes.count; break;
    case GL_ACTIVE_UNIFORM_BLOCKS: result = p->blockIndices.count; break;
    case GL_ATTACHED_SHADERS: result = (p->vs != nil) + (p->fs != nil); break;
    }
    OUT(2,result);
}
ENTRY(GetAttribLocation) {
    MTProgram *p = getProgram(ARG(0));
    NSString *lookup = symbol(ARG(1));
    if (p->pending && !p->attributes[lookup])
        finishPair(p);
    NSNumber *n = p->attributes[lookup];
    RETURN(n ? n.intValue : -1);
}
ENTRY(GetUniformBlockIndex) {
    MTProgram *p = getProgram(ARG(0));
    NSString *lookup = symbol(ARG(1));
    if (p->pending && !p->blockIndices[lookup])
        finishPair(p);
    NSNumber *n = p->blockIndices[lookup];
    RETURN(n ? n.intValue : -1);
}
ENTRY(UniformBlockBinding) {
    if (ARG(1) < 64 && ARG(2) < 64)
        getProgram(ARG(0))->bufferPoints[ARG(1)] = ARG(2);
}
ENTRY(GetUniformLocation) {
    NSString *name = symbol(ARG(1));
    if ([name hasSuffix:@"[0]"])
        name = [name substringToIndex:name.length-3];
    MTProgram *p = getProgram(ARG(0));
    NSString *lookup = name;
    if (p->pending && !p->locations[lookup])
        finishPair(p);
    NSNumber *n = p->locations[lookup];
    RETURN(n ? n.intValue : -1);
}
ENTRY(Uniform1i) {
    if (program && ARG(0) != UINT32_MAX) {
        if (ARG(0) < 64)
            program->textureUnits[ARG(0)] = ARG(1);
        program->values[@(ARG(0))] = @(ARG(1));
    }
}
static void uniformData(CPU *c, unsigned size, BOOL matrix) {
    if (program && ARG(0) < 64 && ARG(1))
        program->textureUnits[ARG(0)] = rd32(ARG(matrix ? 3 : 2));
    if (program && ARG(0) != UINT32_MAX && ARG(1))
        program->values[@(ARG(0))] = [NSData dataWithBytes:G2H(ARG(matrix ? 3 : 2)) length:4ul*size*ARG(1)];
}
ENTRY(Uniform1fv) { uniformData(c,1,NO); }
ENTRY(Uniform2fv) { uniformData(c,2,NO); }
ENTRY(Uniform3fv) { uniformData(c,3,NO); }
ENTRY(Uniform4fv) { uniformData(c,4,NO); }
ENTRY(UniformMatrix2fv) { uniformData(c,4,YES); }
ENTRY(UniformMatrix3fv) { uniformData(c,9,YES); }
ENTRY(UniformMatrix4fv) { uniformData(c,16,YES); }

static id<MTLBuffer> plainBlock(NSDictionary *info, NSDictionary *block, NSUInteger *offset) {
    unsigned length = [block[@"block_size"] unsignedIntValue];
    NSUInteger size = MAX(length, 16u);
    id<MTLBuffer> buf;
    if (fastBuffers) {
        buf = reserveStream(size, 0, offset);
    } else {
        buf = sharedBuffer(size);
        stats.otherBytes += size;
    }
    uint8_t *dst = (uint8_t *)buf.contents + *offset;
    memset(dst, 0, size);
    for (NSDictionary *m in info[@"types"][block[@"type"]][@"members"]) {
        id value = program->values[program->locations[m[@"name"]]];
        unsigned off = [m[@"offset"] unsignedIntValue];
        if (!value || off >= length)
            continue;
        if ([value isKindOfClass:NSNumber.class]) {
            if (off+4 <= length)
                *(uint32_t *)(dst+off) = [value unsignedIntValue];
            continue;
        }
        NSData *bytes = value;
        unsigned stride = [m[@"array_stride"] unsignedIntValue];
        unsigned count = [m[@"array"][0] unsignedIntValue];
        unsigned width = count ? (unsigned)bytes.length/count : (unsigned)bytes.length;
        if (!stride)
            stride = width;
        for (unsigned i = 0; width && i+width <= bytes.length && off+width <= length; i += width, off += stride)
            memcpy(dst+off,(const uint8_t *)bytes.bytes+i,width);
    }
    return buf;
}

#include "metal_native_bindings.inc"
