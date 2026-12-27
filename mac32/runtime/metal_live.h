#pragma once

// Called only for an explicitly enabled preview, on the GL render thread.
int rt32_live_disabled(void);
void rt32_live_link(unsigned program, int linked);
void rt32_live_draw(unsigned frame, unsigned draw, unsigned mode, int count,
                    unsigned type, unsigned offset, int base);
#ifdef __OBJC__
#import <Metal/Metal.h>
void rt32_live_submit(NSDictionary *snapshot);
id<MTLTexture> rt32_live_encode(id<MTLCommandBuffer> commands, unsigned frame);
#endif
