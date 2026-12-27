#pragma once

// Called only for an explicitly enabled preview, on the GL render thread.
int rt32_live_disabled(void);
void rt32_live_link(unsigned program, int linked);
void rt32_live_draw(unsigned frame, unsigned draw, unsigned mode, int count,
                    unsigned type, unsigned offset, int base);
// Render-thread routes. A skipped or rejected candidate falls through to the guest draw.
enum { RT32_GL_DRAW, RT32_COMPARE_DRAW, RT32_REPLACED_DRAW };
int rt32_route_draw(unsigned frame, unsigned draw, unsigned mode, int count,
                    unsigned type, unsigned offset, int base);
void rt32_compare_after_draw(unsigned frame, unsigned draw);
int rt32_pass_eligible(void);
#ifdef __OBJC__
#import <Metal/Metal.h>
int rt32_pass_bridge(NSDictionary *packet, BOOL compare);
BOOL rt32_encode_color(id<MTLCommandBuffer> commands, NSDictionary *packet, id<MTLTexture> color);
void rt32_live_submit(NSDictionary *snapshot);
id<MTLTexture> rt32_live_encode(id<MTLCommandBuffer> commands, unsigned frame);
#endif
