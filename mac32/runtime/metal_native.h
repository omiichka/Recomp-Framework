#pragma once
#import <QuartzCore/CAMetalLayer.h>
BOOL mt_start(CAMetalLayer *layer);
void mt_resize(int width, int height);
void mt_present(unsigned frame);
BOOL mt_used_fx(void);
