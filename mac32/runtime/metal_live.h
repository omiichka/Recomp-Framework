#pragma once

// Called only for an explicitly enabled preview, on the GL render thread.
int rt32_live_disabled(void);
void rt32_live_link(unsigned program, int linked);
void rt32_live_draw(unsigned frame, unsigned draw, unsigned mode, int count,
                    unsigned type, unsigned offset, int base);
// Render-thread routes. A skipped or rejected candidate falls through to the guest draw.
enum { RT32_GL_DRAW, RT32_COMPARE_DRAW, RT32_REPLACED_DRAW };
#ifdef RT32_METAL_GROUPS
enum { RT32_DEFERRED_DRAW = RT32_REPLACED_DRAW + 1, RT32_UPDATE_PLANES };
extern _Thread_local unsigned rt32_group_size;
void rt32_finish_group_locked(void);
extern _Thread_local unsigned rt32_present_source_fbo;
static inline void rt32_forget_present_source(void) {
    rt32_present_source_fbo = 0;
}
void rt32_flush_group(void);
#else
static inline void rt32_flush_group(void) {
}
#endif
int rt32_route_draw(unsigned frame, unsigned draw, unsigned mode, int count,
                    unsigned type, unsigned offset, int base);
int rt32_extra_draw(unsigned mode, int count, unsigned type, unsigned offset, int base);
void rt32_extra_compare(void);
void rt32_compare_after_draw(unsigned frame, unsigned draw);
int rt32_pass_eligible(void);
void rt32_pass_frame(unsigned frame, unsigned draws, int direct, int spatial);
#ifdef __OBJC__
#import <Metal/Metal.h>
int rt32_pass_bridge(NSDictionary *packet, BOOL compare);
BOOL rt32_encode_color(id<MTLCommandBuffer> commands, NSDictionary *packet, id<MTLTexture> color);
void rt32_live_submit(NSDictionary *snapshot);
id<MTLTexture> rt32_live_encode(id<MTLCommandBuffer> commands, unsigned frame);
#endif
