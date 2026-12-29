#pragma once
#import <QuartzCore/CAMetalLayer.h>
BOOL mt_start(CAMetalLayer *layer);
BOOL mt_flipped_layer(void);
void mt_flush_pipeline_cache(void);
void mt_resize(int width, int height);
void mt_present(unsigned frame);
BOOL mt_used_fx(void);
