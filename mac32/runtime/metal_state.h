#pragma once
#include <stdlib.h>
#include <string.h>
#import <Metal/Metal.h>

// Input state lives for exactly one draw or one run. Only fields that affect
// pipeline creation belong in RT32ColorKey. All fields are zero-initialized.
typedef struct {
    MTLColorWriteMask mask;
    BOOL blend;
    MTLBlendOperation rgb, alpha;
    MTLBlendFactor srcRGB, dstRGB, srcAlpha, dstAlpha;
    MTLPixelFormat attachment;
} RT32ColorKey;

typedef struct {
    MTLCompareFunction compare;
    uint32_t readMask;
    uint32_t reference;
} RT32StencilFace;

typedef struct {
    RT32ColorKey color;
    float constant[4];
    MTLWinding winding;
    MTLCullMode cull;
    MTLScissorRect scissor;
    BOOL depth, stencil;
    MTLCompareFunction depthCompare;
    RT32StencilFace front, back;
} RT32DrawState;

static inline BOOL rt32_extended_state(void) {
#ifdef RT32_METAL_GROUPS
    static int enabled = -1;
    if (enabled < 0) {
        const char *value = getenv("RT32_METAL_STATE");
        enabled = value && !strcmp(value, "1");
    }
    return enabled;
#else
    return NO;
#endif
}
