// The guest imports keep their original ABI. Only Metal objects cross into
// the driver. Guest constants are integer values from the mac32 calling convention.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import "metal_native.h"
#import "metal_present.h"
#include "metal_guest_tokens.h"
#include "host/time.h"
#include "host/hash.h"
#import <dispatch/dispatch.h>
#include "rt.h"
#include "tables.h"
#include "game32.h"
#undef C
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The guest render thread has no Cocoa event loop to drain autoreleased
// objects for it. Scope temporary Foundation objects to each guest import.
#define ENTRY(name) \
    static inline void native_##name(CPU *c); \
    void I__gl##name(CPU *c) { \
        @autoreleasepool { native_##name(c); } \
    } \
    static inline void native_##name(CPU *c)
#define ALIAS(name,base) ENTRY(name) { I__gl##base(c); }
#define OUT(i,x) do { if (ARG(i)) wr32(ARG(i), (uint32_t)(x)); } while (0)
#define RETURN(x) do { c->eax = (uint32_t)(x); return; } while (0)

float gl_win_scale = 1, gl_win_off_x, gl_win_off_y;
volatile int gl_engine_w, gl_engine_h;
volatile float host_gpu_ms;
extern volatile float host_hud_ms, host_hud_worst;

static id<MTLDevice> gpu;
static id<MTLCommandQueue> queue;
static CAMetalLayer *surface;
static RT32MetalPresenter *presenter;
static id<MTLCommandBuffer> commands;
static id<MTLRenderCommandEncoder> encoder;
static id<MTLTexture> outputImage;
static BOOL flipX, flipY, linearFilter, logFrames;
static unsigned draws, clears, uploads, stateChanges;
// Texture uploads are accounted for separately from CPU buffer copies.
static uint64_t uploadBytes;
static BOOL fastBuffers;
#ifdef RT32_METAL_BATCH
static const BOOL batchMode = YES;
#else
static const BOOL batchMode = NO;
#endif
typedef struct {
    uint64_t fullBytes, otherBytes, streamBytes, mappedBytes;
    uint64_t translationNs, functionWaitNs, pipelineNs;
    uint64_t syncNs, drawableNs, drawNs, pairWaitNs, submitNs;
    unsigned syncCount, passes, stateSkips, offsetChanges, warmHits, warmQueued, pairQueued;
    unsigned fullCopies, slices, pageAllocations, pageReuses;
    unsigned pairHits, diskHits, translations, functionBuilds;
} MTFrameStats;
static MTFrameStats stats;
static GLuint nextName = 1;
static NSMutableDictionary *buffers, *images, *targets, *arrays, *shaders, *programs;
static NSMutableDictionary *samplers, *depthStates, *fences, *queries, *strings;
static NSMutableDictionary *boundBuffers;
static NSMutableArray *extensions;

uint32_t gl_total_vram(void) {
    // Limit the reported working set to a positive signed guest byte count.
    uint64_t bytes = gpu.recommendedMaxWorkingSetSize;
    return (uint32_t)MIN(bytes ?: 1024ull*1024*1024, 2047ull*1024*1024);
}
static uint32_t guestError;

static void stopMetal(NSString *reason) __attribute__((noreturn));
static void stopMetal(NSString *reason) {
    fprintf(stderr, "[metal-fatal] %s\n", reason.UTF8String);
    fflush(stderr);
    exit(1);
}

#include "metal_native_stream.inc"
#include "metal_native_schedule.inc"

// Only adjacent uploads share an encoder. Every other encoder and every
// submit obtains its command buffer through batch(), the ordering barrier.
static id<MTLBlitCommandEncoder> textureUploads;
static id<MTLCommandBuffer> batch(void) {
    if (textureUploads) {
        [textureUploads endEncoding];
        textureUploads = nil;
    }
    if (!commands) {
        if (scheduleMetal)
            acquireFrameSlot();
        commands = [queue commandBuffer];
        if (!commands)
            stopMetal(@"Could not allocate scene command buffer");
        commands.label = @"mac32 scene";
    }
    return commands;
}

static void endPass(void) {
    if (clearPending)
        flushPendingClear();
    [encoder endEncoding];
    encoder = nil;
    if (asyncMetal && visibilityPage)
        finishVisibilityPage();
    if (scheduleMetal) {
        visibilityPage = nil;
        nextVisibility = 0;
    }
}

static void checkCommands(id<MTLCommandBuffer> completed) {
    if (completed.error)
        stopMetal(completed.error.description);
}

#include "metal_native_timing.inc"

// Scheduled fences hold a completion group, so they never pin a drawable
// or retain all the resources from the last command buffer.
static id submit(BOOL wait) {
    if (scheduleMetal && !commands && lastCompletion) {
        queueStats.empty++;
        if (wait)
            awaitCompletion(lastCompletion, DISPATCH_TIME_FOREVER, &queueStats.finishNs);
        return lastCompletion;
    }
    endPass();
    id<MTLCommandBuffer> work = batch();
    if (batchMode) {
        trackGPU(work, NO);
    } else {
        [work addCompletedHandler:^(id<MTLCommandBuffer> done) {
            checkCommands(done);
            host_gpu_ms = (float)((done.GPUEndTime - done.GPUStartTime) * 1000);
        }];
    }
    retirePages(work);
    uint64_t before = host_uptime_ns();
    [work commit];
    stats.submitNs += host_uptime_ns() - before;
    commands = nil;
    streamBatch++;
    if (scheduleMetal) {
        if (wait)
            awaitCompletion(lastCompletion, DISPATCH_TIME_FOREVER, &queueStats.finishNs);
        return lastCompletion;
    }
    if (wait)
        waitForWork(work);
    return work;
}

id<MTLCommandQueue> mt_scene_queue(void) {
    return queue;
}
static BOOL layerFlip;
BOOL mt_flipped_layer(void) {
    return layerFlip;
}

BOOL mt_used_fx(void) {
    return presenter.usedMetalFX;
}

@interface MTGuestBuffer : NSObject {
@public
    uint32_t address, length, mapOffset, mapLength, access;
    id<MTLBuffer> snapshot;
    BOOL mapped, streaming, explicitAppleFlush;
    unsigned dirtyStart, dirtyEnd;
    // The active stream pages own this slice until submit. Never dereference
    // it after the batch number changes, even when the buffer was untouched.
    __unsafe_unretained id<MTLBuffer> uniformPage;
    uint64_t uniformBatch;
    NSUInteger uniformOffset, uniformSize;
}
@end
@implementation MTGuestBuffer
- (void)dealloc {
    if (address)
        gfree(address);
}
@end

// Copy small streaming ranges through ordered blits. The CPU never edits a
// GPU allocation already referenced by an earlier draw. Replacing the whole
// store can instead drop its reference and let Metal retain in-flight versions.
static void changed(MTGuestBuffer *b, unsigned start, unsigned size) {
    b->uniformBatch = 0;
    if (!size || !b->snapshot)
        return;
    // A mapped streaming store is read directly from guest memory when a
    // draw specifies its footprint. Keep no stale fallback snapshot.
    if (b->streaming || size >= b->length/2 || b->length < 65536 || (b->length & 3)) {
        b->snapshot = nil;
        b->dirtyEnd = 0;
        return;
    }
    unsigned end = (start+size+3u)&~3u;
    start &= ~3u;
    b->dirtyStart = b->dirtyEnd ? MIN(start,b->dirtyStart) : start;
    b->dirtyEnd = MAX(b->dirtyEnd, MIN(b->length,end));
}
static id<MTLBuffer> freeze(MTGuestBuffer *b) {
    if (!b || !b->length)
        return nil;
    if (!b->snapshot) {
        b->snapshot = [gpu newBufferWithBytes:G2H(b->address) length:b->length options:MTLResourceStorageModeShared];
        if (!b->snapshot)
            stopMetal(@"Buffer allocation failed");
        b->dirtyEnd = 0;
        stats.fullCopies++;
        stats.fullBytes += b->length;
    } else if (b->dirtyEnd) {
        unsigned n = b->dirtyEnd-b->dirtyStart;
        NSUInteger sourceOffset = 0;
        const void *source = G2H(b->address+b->dirtyStart);
        id<MTLBuffer> data;
        if (fastBuffers)
            data = copyStream(source, n, 0, &sourceOffset);
        else
            data = [gpu newBufferWithBytes:source length:n options:MTLResourceStorageModeShared];
        if (!data)
            stopMetal(@"Buffer upload allocation failed");
        endPass();
        id<MTLBlitCommandEncoder> blit = [batch() blitCommandEncoder];
        [blit copyFromBuffer:data sourceOffset:sourceOffset toBuffer:b->snapshot destinationOffset:b->dirtyStart size:n];
        [blit endEncoding];
        if (!fastBuffers)
            stats.otherBytes += n;
        b->dirtyEnd = 0;
    }
    return b->snapshot;
}

typedef struct {
    GLuint buffer, offset, stride, count, type, divisor;
    BOOL enabled, normalized, integer;
} MTAttribute;

@interface MTVertexArray : NSObject {
@public
    MTAttribute fields[16];
    GLuint indices;
}
@end
@implementation MTVertexArray
@end
static MTVertexArray *vao;
static GLuint uniformPoints[64];

static GLuint bufferName(GLenum target) {
    if (target == GL_ELEMENT_ARRAY_BUFFER)
        return vao->indices;
    return [boundBuffers[@(target)] unsignedIntValue];
}

// Guest names are sparse. Cache only the working set, invalidate on delete.
static MTGuestBuffer *recentBuffers[512];
static unsigned recentNames[512];

static MTGuestBuffer *guestBuffer(unsigned name) {
    unsigned slot = name & 511;
    if (batchMode && recentNames[slot] == name && recentBuffers[slot])
        return recentBuffers[slot];
    MTGuestBuffer *buffer = buffers[@(name)];
    if (batchMode && buffer) {
        recentNames[slot] = name;
        recentBuffers[slot] = buffer;
    }
    return buffer;
}

static MTGuestBuffer *bound(GLenum target) {
    MTGuestBuffer *b = guestBuffer(bufferName(target));
    if (!b)
        stopMetal([NSString stringWithFormat:@"No buffer bound for target 0x%x", target]);
    return b;
}

static void bindBuffer(GLenum target, GLuint name) {
    if (name && !guestBuffer(name))
        buffers[@(name)] = [MTGuestBuffer new];
    if (target == GL_ELEMENT_ARRAY_BUFFER)
        vao->indices = name;
    else
        boundBuffers[@(target)] = @(name);
}

ENTRY(BindBuffer) {
    bindBuffer(ARG(0), ARG(1));
}
ENTRY(BindBufferBase) {
    if (ARG(0) != GL_UNIFORM_BUFFER || ARG(1) >= 64)
        stopMetal(@"Unsupported indexed buffer target");
    uniformPoints[ARG(1)] = ARG(2);
    bindBuffer(ARG(0), ARG(2));
}
ENTRY(BufferData) {
    MTGuestBuffer *b = bound(ARG(0));
    b->uniformBatch = 0;
    b->streaming = fastBuffers && b->address && b->length == ARG(1);
    if (b->address)
        gfree(b->address);
    b->length = ARG(1);
    b->address = b->length ? gmalloc(b->length) : 0;
    if (b->length && !b->address)
        stopMetal(@"Guest buffer heap exhausted");
    if (ARG(2) && b->length)
        memcpy(G2H(b->address), G2H(ARG(2)), b->length);
    b->snapshot = nil;
    b->dirtyEnd = 0;
    b->mapped = NO;
}
static void checkRange(MTGuestBuffer *b, unsigned offset, unsigned size) {
    if (offset > b->length || size > b->length - offset)
        stopMetal(@"Guest buffer range exceeds storage");
}
ENTRY(BufferSubData) {
    MTGuestBuffer *b = bound(ARG(0));
    checkRange(b, ARG(1), ARG(2));
    memcpy(G2H(b->address + ARG(1)), G2H(ARG(3)), ARG(2));
    if (fastBuffers && b->snapshot && ARG(2) &&
        (ARG(0) == GL_UNIFORM_BUFFER || ARG(2) >= b->length/2))
        b->streaming = YES;
    changed(b,ARG(1),ARG(2));
}
static uint32_t mapBuffer(GLenum target, unsigned off, unsigned n, unsigned flags) {
    MTGuestBuffer *b = bound(target);
    checkRange(b, off, n);
    if (b->mapped || !n)
        return 0;
    // A first write to a static mesh can still use a persistent snapshot.
    // Rewritten stores and unsynchronized maps use draw-local slices.
    if (flags & GL_MAP_WRITE_BIT) {
        b->uniformBatch = 0;
        stats.mappedBytes += n;
        BOOL wholeWrite = b->snapshot && n >= b->length/2 && !(flags & GL_MAP_FLUSH_EXPLICIT_BIT);
        if (fastBuffers && (wholeWrite || (flags & GL_MAP_UNSYNCHRONIZED_BIT)))
            b->streaming = YES;
    }
    b->mapped = YES;
    b->mapOffset = off;
    b->mapLength = n;
    b->access = flags;
    return b->address + off;
}
ENTRY(MapBuffer) {
    MTGuestBuffer *b = bound(ARG(0));
    unsigned flags = ARG(1) == GL_READ_ONLY ? GL_MAP_READ_BIT : GL_MAP_WRITE_BIT;
    if (b->explicitAppleFlush)
        flags |= GL_MAP_FLUSH_EXPLICIT_BIT;
    RETURN(mapBuffer(ARG(0), 0, b->length, flags));
}
ENTRY(MapBufferRange) {
    RETURN(mapBuffer(ARG(0), ARG(1), ARG(2), ARG(3)));
}
ENTRY(FlushMappedBufferRange) {
    MTGuestBuffer *b = bound(ARG(0));
    if (!b->mapped || ARG(1) > b->mapLength || ARG(2) > b->mapLength - ARG(1))
        stopMetal(@"Bad mapped flush");
    changed(b,b->mapOffset+ARG(1),ARG(2));
}
ENTRY(UnmapBuffer) {
    MTGuestBuffer *b = bound(ARG(0));
    if (!b->mapped)
        RETURN(0);
    if ((b->access & GL_MAP_WRITE_BIT) && !(fastBuffers && (b->access & GL_MAP_FLUSH_EXPLICIT_BIT)))
        changed(b,b->mapOffset,b->mapLength);
    b->mapped = NO;
    RETURN(1);
}

static void generate(CPU *c) {
    for (unsigned i = 0; i < ARG(0); i++)
        wr32(ARG(1) + 4*i, nextName++);
}
static void discard(CPU *c, NSMutableDictionary *pool) {
    for (unsigned i = 0; i < ARG(0); i++)
        [pool removeObjectForKey:@(rd32(ARG(1) + 4*i))];
}
ENTRY(GenBuffers) { generate(c); }
ENTRY(DeleteBuffers) {
    for (unsigned i = 0; i < ARG(0); i++) {
        GLuint name = rd32(ARG(1) + 4*i);
        if (recentNames[name & 511] == name)
            recentBuffers[name & 511] = nil;
        for (NSNumber *key in boundBuffers.allKeys)
            if ([boundBuffers[key] unsignedIntValue] == name)
                [boundBuffers removeObjectForKey:key];
        for (unsigned j = 0; j < 64; j++)
            if (uniformPoints[j] == name)
                uniformPoints[j] = 0;
        if (vao->indices == name)
            vao->indices = 0;
    }
    discard(c, buffers);
}
ENTRY(GenVertexArrays) { generate(c); }
ENTRY(DeleteVertexArrays) {
    discard(c, arrays);
}
ENTRY(BindVertexArray) {
    NSNumber *key = @(ARG(0));
    if (!arrays[key])
        arrays[key] = [MTVertexArray new];
    vao = arrays[key];
}
static MTAttribute *attribute(unsigned index) {
    if (index >= 16)
        stopMetal(@"Vertex attribute index exceeds 15");
    return &vao->fields[index];
}
ENTRY(EnableVertexAttribArray) { attribute(ARG(0))->enabled = YES; }
ENTRY(DisableVertexAttribArray) { attribute(ARG(0))->enabled = NO; }
ENTRY(VertexAttribDivisorARB) { attribute(ARG(0))->divisor = ARG(1); }
static void setAttribute(CPU *c, BOOL integer) {
    MTAttribute *a = attribute(ARG(0));
    a->buffer = bufferName(GL_ARRAY_BUFFER);
    a->count = ARG(1);
    a->type = ARG(2);
    a->normalized = !integer && ARG(3);
    a->integer = integer;
    a->stride = ARG(integer ? 3 : 4);
    a->offset = ARG(integer ? 4 : 5);
}
ENTRY(VertexAttribPointer) { setAttribute(c, NO); }
ENTRY(VertexAttribIPointer) { setAttribute(c, YES); }

#include "metal_native_images.inc"
#include "metal_native_programs.inc"
#include "metal_native_draw.inc"
#include "metal_native_abi.inc"
