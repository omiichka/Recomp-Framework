// Guest rows use the lower edge as row zero. Keep that order in Metal
// storage and invert clip Y in the vertex translation, then flip once at present.
typedef struct {
    GLenum min, mag, wrap[3], compareMode, compare;
    float lodMin, lodMax, anisotropy;
} MTFilter;

@interface MTImage : NSObject {
@public
    id<MTLTexture> tex;
    uint64_t colorVersion;
    GLenum target, format;
    MTFilter filter;
    id<MTLSamplerState> sampling;
    int maxLevel;
#ifdef RT32_METAL_TEXTURE_LEVELS
    unsigned baseLevel;
    uint32_t writtenLevels;
#endif
    MTLTextureSwizzleChannels swizzle;
    id<MTLTexture> view;
}
@end
@implementation MTImage
- (instancetype)init {
    if ((self = [super init])) {
        filter.min = GL_NEAREST_MIPMAP_LINEAR;
        filter.mag = GL_LINEAR;
        filter.lodMax = 1000;
        filter.compare = GL_LEQUAL;
        maxLevel = 1000;
        swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed,MTLTextureSwizzleGreen,
                                                 MTLTextureSwizzleBlue,MTLTextureSwizzleAlpha);
    }
    return self;
}
@end

typedef struct {
    GLuint name, level, layer;
} MTAttachment;
@interface MTTarget : NSObject {
@public
    MTAttachment colors[8], depth, stencil;
    int read, draw[8];
}
@end
@implementation MTTarget
- (instancetype)init {
    if ((self = [super init]))
        for (int i = 1; i < 8; i++)
            draw[i] = -1;
    return self;
}
@end

// Only full level-zero copies propagate a version. All other writes
// invalidate any known equivalence, including writes to a different mip.
static uint64_t nextColorVersion;
static void changedImage(MTImage *im) {
    if (reduceTraffic && im)
        im->colorVersion = ++nextColorVersion;
}

static MTTarget *readTarget, *drawTarget, *windowTarget;
static GLuint currentUnit, renderbuffer, samplerUnits[32];
static GLuint imageUnits[32][6];
static unsigned unpackAlign = 4, packAlign = 4, unpackRow, unpackRows, unpackX, unpackY;

static int targetIndex(GLenum target) {
    switch (target) {
    case GL_TEXTURE_2D: return 0;
    case GL_TEXTURE_CUBE_MAP: return 1;
    case GL_TEXTURE_3D: return 2;
    case GL_TEXTURE_2D_ARRAY: return 3;
    case GL_TEXTURE_2D_MULTISAMPLE: return 4;
    case GL_TEXTURE_BUFFER: return 5;
    default:
        if (target >= GL_TEXTURE_CUBE_MAP_POSITIVE_X && target <= GL_TEXTURE_CUBE_MAP_NEGATIVE_Z)
            return 1;
        stopMetal([NSString stringWithFormat:@"Texture target 0x%x", target]);
    }
}
static MTImage *objectFor(NSMutableDictionary *pool, GLuint name) {
    NSNumber *key = @(name);
    if (!pool[key])
        pool[key] = [MTImage new];
    return pool[key];
}
// A texture object may be deleted and recreated with the same name.
// Invalidate all cached slots on deletion, before dropping its owner.
static MTImage *unitImages[32][6], *unitSamplers[32];
static unsigned unitImageNames[32][6], unitSamplerNames[32];

static MTImage *textureForUnit(unsigned unit, unsigned target) {
    unsigned name = imageUnits[unit][target];
    if (!batchMode)
        return images[@(name)];
    if (unitImageNames[unit][target] != name || !unitImages[unit][target]) {
        unitImageNames[unit][target] = name;
        unitImages[unit][target] = images[@(name)];
    }
    return unitImages[unit][target];
}

static MTImage *samplerForUnit(unsigned unit, MTImage *fallback) {
    unsigned name = samplerUnits[unit];
    if (!name)
        return fallback;
    if (!batchMode)
        return objectFor(samplers, name);
    if (unitSamplerNames[unit] != name || !unitSamplers[unit]) {
        unitSamplerNames[unit] = name;
        unitSamplers[unit] = objectFor(samplers, name);
    }
    return unitSamplers[unit];
}

static MTImage *imageFor(GLenum target) {
    GLuint name = target == GL_RENDERBUFFER ? renderbuffer : imageUnits[currentUnit][targetIndex(target)];
    return objectFor(images, name);
}
static unsigned cubeSlice(GLenum target) {
    return target >= GL_TEXTURE_CUBE_MAP_POSITIVE_X && target <= GL_TEXTURE_CUBE_MAP_NEGATIVE_Z
        ? target - GL_TEXTURE_CUBE_MAP_POSITIVE_X : 0;
}

static MTLPixelFormat pixelFormat(GLenum f) {
    switch (f) {
    case GL_R8_SNORM: return MTLPixelFormatR8Snorm;
    case GL_RG8_SNORM: return MTLPixelFormatRG8Snorm;
    case GL_RGB8_SNORM: case GL_RGBA8_SNORM: return MTLPixelFormatRGBA8Snorm;
    case GL_R16_SNORM: return MTLPixelFormatR16Snorm;
    case GL_RG16_SNORM: return MTLPixelFormatRG16Snorm;
    case GL_RGB16_SNORM: case GL_RGBA16_SNORM: return MTLPixelFormatRGBA16Snorm;
    case GL_ALPHA: case GL_ALPHA8: return MTLPixelFormatA8Unorm;
    case GL_LUMINANCE: case GL_LUMINANCE8: case GL_RED: case GL_R8: return MTLPixelFormatR8Unorm;
    case GL_RG: case GL_RG8: case GL_LUMINANCE_ALPHA: return MTLPixelFormatRG8Unorm;
    case GL_R16: return MTLPixelFormatR16Unorm;
    case GL_RG16: return MTLPixelFormatRG16Unorm;
    case GL_R16F: return MTLPixelFormatR16Float;
    case GL_RG16F: return MTLPixelFormatRG16Float;
    case GL_RGBA16F: return MTLPixelFormatRGBA16Float;
    case GL_RGBA16: return MTLPixelFormatRGBA16Unorm;
    case GL_R32F: return MTLPixelFormatR32Float;
    case GL_RG32F: return MTLPixelFormatRG32Float;
    case GL_RGBA32F: return MTLPixelFormatRGBA32Float;
    case GL_R11F_G11F_B10F: return MTLPixelFormatRG11B10Float;
    case GL_RGB10_A2: return MTLPixelFormatRGB10A2Unorm;
    case GL_SRGB8: case GL_SRGB8_ALPHA8: return MTLPixelFormatBGRA8Unorm_sRGB;
    case GL_RGB: case GL_RGBA: case GL_RGB8: case GL_RGBA8: case GL_BGRA: return MTLPixelFormatBGRA8Unorm;
    case GL_DEPTH_COMPONENT: case GL_DEPTH_COMPONENT16: case GL_DEPTH_COMPONENT24:
    case GL_DEPTH_COMPONENT32: case GL_DEPTH_COMPONENT32F: return MTLPixelFormatDepth32Float;
    case GL_DEPTH_STENCIL: case GL_DEPTH24_STENCIL8: case GL_DEPTH32F_STENCIL8:
        return MTLPixelFormatDepth32Float_Stencil8;
    case GL_STENCIL_INDEX8: return MTLPixelFormatStencil8;
    case 0x83F0: case 0x83F1: return MTLPixelFormatBC1_RGBA;
    case 0x83F2: return MTLPixelFormatBC2_RGBA;
    case 0x83F3: return MTLPixelFormatBC3_RGBA;
    case 0x8C4C: case 0x8C4D: return MTLPixelFormatBC1_RGBA_sRGB;
    case 0x8C4E: return MTLPixelFormatBC2_RGBA_sRGB;
    case 0x8C4F: return MTLPixelFormatBC3_RGBA_sRGB;
    case 0x8DBB: return MTLPixelFormatBC4_RUnorm;
    case 0x8DBC: return MTLPixelFormatBC4_RSnorm;
    case 0x8DBD: return MTLPixelFormatBC5_RGUnorm;
    case 0x8DBE: return MTLPixelFormatBC5_RGSnorm;
    default: stopMetal([NSString stringWithFormat:@"Unsupported internal format 0x%x", f]);
    }
}

#ifdef RT32_METAL_TEXTURE_LEVELS
// Reserving a mip chain does not populate it. In particular a screen-space
// lookup table may be rendered at level zero only. Large UV derivatives at
// color edges must not select unwritten levels through a separate sampler.
static void markLevelWritten(MTImage *im, unsigned level) {
    if (!im || level >= 32)
        return;
    uint32_t bit = 1u << level;
    if (!(im->writtenLevels & bit)) {
        im->writtenLevels |= bit;
        im->view = nil;
    }
}

static NSRange visibleLevels(MTImage *im) {
    NSUInteger count = im->tex.mipmapLevelCount;
    if (count <= 1)
        return NSMakeRange(0, count);
    NSUInteger base = MIN((NSUInteger)im->baseLevel, count - 1);
    NSUInteger last = MIN((NSUInteger)MAX(0, im->maxLevel), count - 1);
    last = MAX(last, base);
    // Mips can stream in from coarse to fine. Use the first contiguous
    // resident range while finer levels are still missing.
    NSUInteger first = base;
    while (first <= last && !(im->writtenLevels & (1u << first)))
        first++;
    if (first > last)
        return NSMakeRange(base, 1);
    NSUInteger end = first + 1;
    while (end <= last && (im->writtenLevels & (1u << end)))
        end++;
    return NSMakeRange(first, end - first);
}
#endif

static void allocateImage(MTImage *im, GLenum target, GLenum format, unsigned w, unsigned h,
                          unsigned z, unsigned samples) {
    if (!scheduleMetal)
        endPass();
    MTLPixelFormat pixel = pixelFormat(format);
    BOOL cube = target != GL_RENDERBUFFER && targetIndex(target) == 1;
    if (im->tex && im->tex.width == w && im->tex.height == h && im->format == format &&
        im->tex.sampleCount == MAX(1u,samples) && im->tex.depth == (target == GL_TEXTURE_3D ? z : 1) &&
        im->tex.arrayLength == (target == GL_TEXTURE_2D_ARRAY ? z : 1) &&
        (im->target == target || (cube && im->tex.textureType == MTLTextureTypeCube)))
        return;
    if (scheduleMetal)
        endPass();
    im->target = target;
    im->format = format;
    BOOL compressed = (format >= 0x83F0 && format <= 0x83F3) || (format >= 0x8C4C && format <= 0x8C4F) ||
                      (format >= 0x8DBB && format <= 0x8DBE);
    MTLTextureDescriptor *d = [MTLTextureDescriptor new];
    d.textureType = cube ? MTLTextureTypeCube : target == GL_TEXTURE_3D ? MTLTextureType3D :
                    target == GL_TEXTURE_2D_ARRAY ? MTLTextureType2DArray :
                    samples > 1 ? MTLTextureType2DMultisample : MTLTextureType2D;
    d.width = w;
    d.height = h;
    d.depth = target == GL_TEXTURE_3D ? z : 1;
    d.arrayLength = target == GL_TEXTURE_2D_ARRAY ? z : 1;
    d.pixelFormat = pixel;
    d.sampleCount = MAX(samples, 1u);
    d.storageMode = MTLStorageModePrivate;
    // Every view here retains its parent pixel format. Leave private
    // targets eligible for the GPU's lossless texture compression.
    d.usage = MTLTextureUsageShaderRead;
    if (!reduceTraffic)
        d.usage |= MTLTextureUsagePixelFormatView;
    if (!compressed && pixel != MTLPixelFormatA8Unorm)
        d.usage |= MTLTextureUsageRenderTarget;
    if (samples <= 1 && target != GL_RENDERBUFFER)
        d.mipmapLevelCount = 1 + (unsigned)floor(log2(MAX(MAX(w,h),d.depth)));
    im->view = nil;
#ifdef RT32_METAL_TEXTURE_LEVELS
    im->writtenLevels = 0;
#endif
    changedImage(im);
    im->tex = [gpu newTextureWithDescriptor:d];
    if (!im->tex)
        stopMetal([NSString stringWithFormat:@"Texture creation failed %ux%ux%u format=0x%x", w,h,z,format]);
}

static unsigned unitBytes(MTLPixelFormat f) {
    switch (f) {
    case MTLPixelFormatR8Snorm: return 1;
    case MTLPixelFormatRG8Snorm: case MTLPixelFormatR16Snorm: return 2;
    case MTLPixelFormatRGBA8Snorm: case MTLPixelFormatRG16Snorm: return 4;
    case MTLPixelFormatRGBA16Snorm: return 8;
    case MTLPixelFormatR8Unorm: case MTLPixelFormatA8Unorm: case MTLPixelFormatStencil8: return 1;
    case MTLPixelFormatRG8Unorm: case MTLPixelFormatR16Float: case MTLPixelFormatR16Unorm: return 2;
    case MTLPixelFormatRGBA16Float: case MTLPixelFormatRGBA16Unorm: case MTLPixelFormatRG32Float:
    case MTLPixelFormatBC1_RGBA: case MTLPixelFormatBC1_RGBA_sRGB:
    case MTLPixelFormatBC4_RUnorm: case MTLPixelFormatBC4_RSnorm: return 8;
    case MTLPixelFormatBC2_RGBA: case MTLPixelFormatBC2_RGBA_sRGB: case MTLPixelFormatBC3_RGBA:
    case MTLPixelFormatBC3_RGBA_sRGB: case MTLPixelFormatBC5_RGUnorm: case MTLPixelFormatBC5_RGSnorm:
    case MTLPixelFormatRGBA32Float: return 16;
    default: return 4;
    }
}

// Preserve signed normalized components. Three-channel formats use RGBA
// storage because Metal has no three-channel SNORM pixel format.
static float signedUploadComponent(const uint8_t *src, GLenum kind) {
    switch (kind) {
    case GL_BYTE: return *(const int8_t *)src / 127.0f;
    case GL_UNSIGNED_BYTE:
    case GL_UNSIGNED_INT_8_8_8_8_REV: return *src / 255.0f;
    case GL_SHORT: {
        int16_t v;
        memcpy(&v, src, sizeof v);
        return v / 32767.0f;
    }
    case GL_UNSIGNED_SHORT: {
        uint16_t v;
        memcpy(&v, src, sizeof v);
        return v / 65535.0f;
    }
    case GL_HALF_FLOAT: {
        __fp16 v;
        memcpy(&v, src, sizeof v);
        return v;
    }
    case GL_FLOAT: {
        float v;
        memcpy(&v, src, sizeof v);
        return v;
    }
    case GL_INT: {
        int32_t v;
        memcpy(&v, src, sizeof v);
        return (float)(v / 2147483647.0);
    }
    case GL_UNSIGNED_INT: {
        uint32_t v;
        memcpy(&v, src, sizeof v);
        return (float)(v / 4294967295.0);
    }
    default:
        stopMetal([NSString stringWithFormat:@"SNORM upload type 0x%x", kind]);
    }
}

static void uploadSignedRow(uint8_t *dst, const uint8_t *src, unsigned width, GLenum internal,
                            GLenum format, GLenum kind, unsigned channels, unsigned sourceBytes) {
    unsigned componentSize = internal >= GL_R16_SNORM ? 2 : 1;
    unsigned count = 1 + (internal - GL_R8_SNORM) % 4;
    unsigned stored = count == 3 ? 4 : count;
    BOOL nativeLayout = (count == 1 && format == GL_RED) || (count == 2 && format == GL_RG) ||
                        (count == 4 && format == GL_RGBA);
    if (nativeLayout && ((componentSize == 1 && kind == GL_BYTE) ||
                         (componentSize == 2 && kind == GL_SHORT))) {
        memcpy(dst, src, (size_t)width * sourceBytes);
        return;
    }
    if (kind == GL_UNSIGNED_INT_8_8_8_8_REV && channels != 4)
        stopMetal(@"Packed SNORM input requires four components");
    unsigned step = sourceBytes / channels;
    for (unsigned x = 0; x < width; x++, src += sourceBytes) {
        float rgba[4] = {0, 0, 0, 1};
        for (unsigned i = 0; i < channels; i++) {
            unsigned index = i;
            if ((format == GL_BGR || format == GL_BGRA) && i < 3)
                index = 2 - i;
            else if (format == GL_ALPHA || (format == GL_LUMINANCE_ALPHA && i == 1))
                index = 3;
            else if (format == GL_GREEN)
                index = 1;
            else if (format == GL_BLUE)
                index = 2;
            rgba[index] = signedUploadComponent(src + step*i, kind);
        }
        if (format == GL_LUMINANCE || format == GL_LUMINANCE_ALPHA)
            rgba[1] = rgba[2] = rgba[0];
        if (count == 3)
            rgba[3] = 1;
        for (unsigned i = 0; i < stored; i++, dst += componentSize) {
            float value = fminf(1.0f, fmaxf(-1.0f, rgba[i]));
            if (componentSize == 1)
                *(int8_t *)dst = (int8_t)lrintf(value * 127.0f);
            else {
                int16_t word = (int16_t)lrintf(value * 32767.0f);
                memcpy(dst, &word, sizeof word);
            }
        }
    }
}

static void upload(CPU *c, BOOL sub, BOOL compressed, BOOL volume) {
    GLenum target = ARG(0);
    unsigned level = ARG(1);
    unsigned pos = sub ? (volume ? 5 : 4) : 3;
    unsigned x = sub ? ARG(2) : 0;
    unsigned y = sub ? ARG(3) : 0;
    unsigned z = sub && volume ? ARG(4) : 0;
    unsigned w = ARG(pos), h = ARG(pos+1), depth = volume ? ARG(pos+2) : 1;
    pos += volume ? 3 : 2;
    if (!sub)
        pos++;
    GLenum format = sub || !compressed ? ARG(pos++) : ARG(2);
    unsigned kind = ARG(pos++);
    unsigned pointer = ARG(pos);
    if (!w || !h || !depth)
        return;
    MTImage *im = imageFor(target);
    if (!sub && !level)
        allocateImage(im, target, ARG(2), w, h, depth, 1);
    else if (!sub && !im->tex && level < 15) {
        // Streaming textures can arrive smallest mip first.
        allocateImage(im,target,ARG(2),w<<level,h<<level,target == GL_TEXTURE_3D ? depth<<level : depth,1);
    }
    GLuint pbo = bufferName(GL_PIXEL_UNPACK_BUFFER);
    if (!pointer && !pbo)
        return;
    id<MTLTexture> tex = im->tex;
    if (!tex || level >= tex.mipmapLevelCount || x+w > MAX(1ul,tex.width >> level) ||
        y+h > MAX(1ul,tex.height >> level))
        stopMetal(@"Texture upload outside the allocated mip chain");
    unsigned rows = compressed ? (h+3)/4 : h;
    unsigned bpp = unitBytes(tex.pixelFormat);
    unsigned line = (compressed ? (w+3)/4 : w) * bpp;
    unsigned channels = format == GL_RGBA || format == GL_BGRA ? 4 : format == GL_RGB || format == GL_BGR ? 3 :
                        format == GL_RG || format == GL_LUMINANCE_ALPHA ? 2 : 1;
    unsigned sourceBytes = compressed ? 0 : kind == GL_UNSIGNED_BYTE || kind == GL_BYTE ? channels :
                           kind == GL_FLOAT ? channels*4 :
                           kind == GL_HALF_FLOAT || kind == GL_UNSIGNED_SHORT || kind == GL_SHORT ? channels*2 : 4;
    BOOL signedStorage = im->format >= GL_R8_SNORM && im->format <= GL_RGBA16_SNORM;
    if (signedStorage && compressed)
        stopMetal(@"Compressed upload to an uncompressed SNORM texture");
    if (signedStorage && (kind == GL_INT || kind == GL_UNSIGNED_INT))
        sourceBytes = channels * 4;
    unsigned pitch = compressed ? line : ((unpackRow ?: w)*sourceBytes + unpackAlign-1) & ~(unpackAlign-1);
    unsigned skip = compressed ? 0 : unpackY*pitch + unpackX*sourceBytes;
    unsigned plane = (compressed ? rows : (unpackRows ?: rows))*pitch;
    if (compressed && (uint64_t)plane*depth > kind)
        stopMetal(@"Short compressed image");
    if (pbo) {
        MTGuestBuffer *b = bound(GL_PIXEL_UNPACK_BUFFER);
        checkRange(b, pointer, skip+(depth-1)*plane+(rows-1)*pitch+(compressed ? line : w*sourceBytes));
        pointer += b->address;
    }
    const uint8_t *src = G2H(pointer+skip);
    unsigned aligned = (line+255u)&~255u;
    NSUInteger stagingBytes = (NSUInteger)aligned * rows * depth;
    NSUInteger stagingOffset = 0;
    id<MTLBuffer> staging;
    if (reduceTraffic && stagingBytes <= LargePage) {
        // Keep texture and geometry byte counts distinct, while sharing
        // their aligned bump allocator and GPU completion lifetime.
        staging = reservePageRange(stagingBytes, 0, &stagingOffset);
        traffic.stagedUploads++;
        traffic.stagedBytes += stagingBytes;
    } else {
        staging = sharedBuffer(stagingBytes);
    }
    if (!staging)
        stopMetal(@"Staging allocation failed");
    uint8_t *baseOut = (uint8_t *)staging.contents + stagingOffset;
    BOOL conversion = signedStorage || (!compressed && bpp == 4 &&
        (kind == GL_UNSIGNED_BYTE || kind == GL_UNSIGNED_INT_8_8_8_8_REV) &&
        (format == GL_RGBA || format == GL_RGB || format == GL_BGR)) ||
        (!compressed && kind == GL_FLOAT && bpp == channels*2);
    for (unsigned k = 0; k < depth; k++) {
        if (reduceTraffic && !conversion && (compressed || sourceBytes == bpp) &&
            pitch == line && line == aligned) {
            memcpy(baseOut + (NSUInteger)k * rows * aligned, src + (NSUInteger)k * plane,
                   (NSUInteger)rows * line);
            continue;
        }
        for (unsigned row = 0; row < rows; row++) {
            const uint8_t *in = src+k*plane+row*pitch;
            uint8_t *out = baseOut + ((NSUInteger)k * rows + row) * aligned;
            if (signedStorage) {
                uploadSignedRow(out, in, w, im->format, format, kind, channels, sourceBytes);
            } else if (!compressed && bpp == 4 && (kind == GL_UNSIGNED_BYTE || kind == GL_UNSIGNED_INT_8_8_8_8_REV) &&
                (format == GL_RGBA || format == GL_RGB || format == GL_BGR)) {
                for (unsigned j = 0; j < w; j++, in += sourceBytes, out += 4) {
                    out[0] = in[format == GL_BGR ? 0 : 2];
                    out[1] = in[1];
                    out[2] = in[format == GL_BGR ? 2 : 0];
                    out[3] = format == GL_RGBA ? in[3] : 255;
                }
            } else if (!compressed && kind == GL_FLOAT && bpp == channels*2) {
                for (unsigned j = 0; j < w*channels; j++)
                    ((__fp16 *)out)[j] = ((const float *)in)[j];
            } else if (compressed || sourceBytes == bpp)
                memcpy(out,in,line);
            else
                stopMetal([NSString stringWithFormat:@"Image conversion 0x%x/0x%x to 0x%x", format,kind,im->format]);
        }
    }
    endPass();
    id<MTLBlitCommandEncoder> blit = textureUploads;
    if (!blit) {
        blit = [batch() blitCommandEncoder];
        if (!blit)
            stopMetal(@"Could not begin texture upload");
        if (reduceTraffic) {
            textureUploads = blit;
            traffic.uploadEncoders++;
        }
    }
    changedImage(im);
    BOOL array = target == GL_TEXTURE_2D_ARRAY;
    for (unsigned i = 0; i < (array ? depth : 1); i++)
        [blit copyFromBuffer:staging sourceOffset:stagingOffset+(NSUInteger)i*aligned*rows sourceBytesPerRow:aligned
         sourceBytesPerImage:volume && !array ? aligned*rows : 0 sourceSize:MTLSizeMake(w,h,array ? 1 : depth)
         toTexture:tex destinationSlice:array ? z+i : cubeSlice(target) destinationLevel:level
         destinationOrigin:MTLOriginMake(x,y,array ? 0 : z)];
    if (!reduceTraffic)
        [blit endEncoding];
#ifdef RT32_METAL_TEXTURE_LEVELS
    markLevelWritten(im, level);
#endif
    uploads++;
    uploadBytes += (uint64_t)line*rows*depth;
    // Loading screens may upload thousands of mips without presenting.
    // Bound the staging memory retained by unsubmitted command buffers.
    static NSUInteger pending;
    pending += stagingBytes;
    if (pending >= 32u*1024*1024) {
        submit(NO);
        pending = 0;
    }
}
ENTRY(TexImage2D) { upload(c, NO, NO, NO); }
ENTRY(TexImage3D) { upload(c, NO, NO, YES); }
ENTRY(TexSubImage2D) { upload(c, YES, NO, NO); }
ENTRY(TexSubImage3D) { upload(c, YES, NO, YES); }
ENTRY(CompressedTexImage2D) { upload(c, NO, YES, NO); }
ENTRY(CompressedTexImage3D) { upload(c, NO, YES, YES); }
ENTRY(CompressedTexSubImage2D) { upload(c, YES, YES, NO); }
ENTRY(CompressedTexSubImage3D) { upload(c, YES, YES, YES); }
ENTRY(GenTextures) { generate(c); }
ENTRY(GenSamplers) { generate(c); }
ENTRY(GenRenderbuffers) { generate(c); }
ENTRY(GenFramebuffers) { generate(c); }
ENTRY(DeleteTextures) {
    endPass();
    if (batchMode) {
        for (unsigned unit = 0; unit < 32; unit++)
            for (unsigned target = 0; target < 6; target++)
                unitImages[unit][target] = nil;
    }
    discard(c, images);
}
ENTRY(DeleteRenderbuffers) { endPass(); discard(c, images); }
ENTRY(DeleteSamplers) {
    if (batchMode) {
        for (unsigned unit = 0; unit < 32; unit++)
            unitSamplers[unit] = nil;
    }
    discard(c, samplers);
}
ENTRY(DeleteFramebuffers) { endPass(); discard(c, targets); }
ENTRY(ActiveTexture) {
    if (ARG(0)-GL_TEXTURE0 >= 32)
        stopMetal(@"Texture unit exceeds guest limit");
    currentUnit = ARG(0)-GL_TEXTURE0;
}
ENTRY(BindTexture) { imageUnits[currentUnit][targetIndex(ARG(0))] = ARG(1); }
ENTRY(BindSampler) {
    if (ARG(0) < 32)
        samplerUnits[ARG(0)] = ARG(1);
}
ENTRY(GenerateMipmap) {
    endPass();
    changedImage(imageFor(ARG(0)));
    id<MTLBlitCommandEncoder> blit = [batch() blitCommandEncoder];
#ifdef RT32_METAL_TEXTURE_LEVELS
    MTImage *im = imageFor(ARG(0));
    if (!im || !im->tex || im->tex.mipmapLevelCount < 2) {
        [blit endEncoding];
        return;
    }
    NSUInteger first = MIN((NSUInteger)im->baseLevel, im->tex.mipmapLevelCount - 1);
    NSUInteger last = MIN((NSUInteger)MAX(im->maxLevel, 0), im->tex.mipmapLevelCount - 1);
    if (last > first) {
        id<MTLTexture> tex = im->tex;
        if (first || last + 1 != tex.mipmapLevelCount) {
            NSUInteger slices = tex.textureType == MTLTextureTypeCube ? 6 : tex.arrayLength;
            tex = [tex newTextureViewWithPixelFormat:tex.pixelFormat textureType:tex.textureType
                          levels:NSMakeRange(first, last - first + 1) slices:NSMakeRange(0, slices)];
            if (!tex)
                stopMetal(@"Could not restrict generated mip range");
        }
        [blit generateMipmapsForTexture:tex];
        for (NSUInteger level = first; level <= last; level++)
            markLevelWritten(im, (unsigned)level);
    }
#else
    [blit generateMipmapsForTexture:imageFor(ARG(0))->tex];
#endif
    [blit endEncoding];
}
ENTRY(TexImage2DMultisample) {
    allocateImage(imageFor(ARG(0)), ARG(0), ARG(2), ARG(3), ARG(4), 1, ARG(1));
}
ENTRY(PixelStorei) {
    switch (ARG(0)) {
    case GL_UNPACK_ALIGNMENT: unpackAlign = ARG(1); break;
    case GL_PACK_ALIGNMENT: packAlign = ARG(1); break;
    case GL_UNPACK_ROW_LENGTH: unpackRow = ARG(1); break;
    case GL_UNPACK_IMAGE_HEIGHT: unpackRows = ARG(1); break;
    case GL_UNPACK_SKIP_PIXELS: unpackX = ARG(1); break;
    case GL_UNPACK_SKIP_ROWS: unpackY = ARG(1); break;
    }
}
static MTLSamplerAddressMode addressMode(GLenum mode) {
    switch (mode) {
    case GL_CLAMP_TO_BORDER: return MTLSamplerAddressModeClampToBorderColor;
    case GL_CLAMP: case GL_CLAMP_TO_EDGE: return MTLSamplerAddressModeClampToEdge;
    case GL_MIRRORED_REPEAT: return MTLSamplerAddressModeMirrorRepeat;
    default: return MTLSamplerAddressModeRepeat;
    }
}
static MTLCompareFunction compareFunction(GLenum f) {
    return f >= GL_NEVER && f <= GL_ALWAYS ? (MTLCompareFunction)(f-GL_NEVER) : MTLCompareFunctionAlways;
}
static id<MTLSamplerState> samplingState(MTImage *im) {
    if (im->sampling)
        return im->sampling;
    MTFilter f = im->filter;
    MTLSamplerDescriptor *s = [MTLSamplerDescriptor new];
    s.sAddressMode = addressMode(f.wrap[0]);
    s.tAddressMode = addressMode(f.wrap[1]);
    s.rAddressMode = addressMode(f.wrap[2]);
    s.magFilter = f.mag == GL_LINEAR ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    if (f.min == GL_LINEAR || f.min == GL_LINEAR_MIPMAP_LINEAR || f.min == GL_LINEAR_MIPMAP_NEAREST)
        s.minFilter = MTLSamplerMinMagFilterLinear;
    if (f.min == GL_LINEAR_MIPMAP_LINEAR || f.min == GL_NEAREST_MIPMAP_LINEAR)
        s.mipFilter = MTLSamplerMipFilterLinear;
    if (f.min == GL_LINEAR_MIPMAP_NEAREST || f.min == GL_NEAREST_MIPMAP_NEAREST)
        s.mipFilter = MTLSamplerMipFilterNearest;
    if (f.compareMode == GL_COMPARE_REF_TO_TEXTURE)
        s.compareFunction = compareFunction(f.compare);
    s.lodMinClamp = MAX(0,f.lodMin);
#ifdef RT32_METAL_TEXTURE_LEVELS
    // LOD clamps belong to the sampler. Base/max level belong to the
    // texture, even when the game overrides its sampler on a texture unit.
    s.lodMaxClamp = MAX(s.lodMinClamp, f.lodMax);
#else
    s.lodMaxClamp = MAX(s.lodMinClamp, MIN(f.lodMax,im->maxLevel));
#endif
    s.maxAnisotropy = MAX(1, MIN(16,f.anisotropy));
    im->sampling = [gpu newSamplerStateWithDescriptor:s];
    return im->sampling;
}
static MTLTextureSwizzle swizzleComponent(GLenum v) {
    switch (v) {
    case GL_ONE: return MTLTextureSwizzleOne;
    case GL_RED: return MTLTextureSwizzleRed;
    case GL_GREEN: return MTLTextureSwizzleGreen;
    case GL_BLUE: return MTLTextureSwizzleBlue;
    case GL_ALPHA: return MTLTextureSwizzleAlpha;
    default: return MTLTextureSwizzleZero;
    }
}
static id<MTLTexture> sampledImage(MTImage *im) {
    if (im->view)
        return im->view;
    id<MTLTexture> tex = im->tex;
    MTLTextureSwizzleChannels s = im->swizzle;
    NSRange levels = NSMakeRange(0, tex.mipmapLevelCount);
#ifdef RT32_METAL_TEXTURE_LEVELS
    levels = visibleLevels(im);
#endif
    BOOL identity = s.red == MTLTextureSwizzleRed && s.green == MTLTextureSwizzleGreen &&
                    s.blue == MTLTextureSwizzleBlue && s.alpha == MTLTextureSwizzleAlpha;
    if (identity && !levels.location && levels.length == tex.mipmapLevelCount)
        return tex;
    NSUInteger slices = tex.textureType == MTLTextureTypeCube ? 6 : tex.arrayLength;
    if (identity)
        im->view = [tex newTextureViewWithPixelFormat:tex.pixelFormat textureType:tex.textureType
                              levels:levels slices:NSMakeRange(0,slices)];
    else
        im->view = [tex newTextureViewWithPixelFormat:tex.pixelFormat textureType:tex.textureType
                              levels:levels slices:NSMakeRange(0,slices) swizzle:s];
    if (!im->view)
        stopMetal(@"Could not create sampled texture view");
    return im->view;
}
static void parameter(MTImage *im, GLenum param, float v) {
    im->sampling = nil;
    if (param >= GL_TEXTURE_SWIZZLE_R && param <= GL_TEXTURE_SWIZZLE_A)
        im->view = nil;
    switch (param) {
    case GL_TEXTURE_SWIZZLE_R: im->swizzle.red = swizzleComponent(v); break;
    case GL_TEXTURE_SWIZZLE_G: im->swizzle.green = swizzleComponent(v); break;
    case GL_TEXTURE_SWIZZLE_B: im->swizzle.blue = swizzleComponent(v); break;
    case GL_TEXTURE_SWIZZLE_A: im->swizzle.alpha = swizzleComponent(v); break;
    case GL_TEXTURE_MIN_FILTER: im->filter.min = v; break;
    case GL_TEXTURE_MAG_FILTER: im->filter.mag = v; break;
    case GL_TEXTURE_WRAP_S: im->filter.wrap[0] = v; break;
    case GL_TEXTURE_WRAP_T: im->filter.wrap[1] = v; break;
    case GL_TEXTURE_WRAP_R: im->filter.wrap[2] = v; break;
    case GL_TEXTURE_COMPARE_MODE: im->filter.compareMode = v; break;
    case GL_TEXTURE_COMPARE_FUNC: im->filter.compare = v; break;
    case GL_TEXTURE_MIN_LOD: im->filter.lodMin = v; break;
    case GL_TEXTURE_MAX_LOD: im->filter.lodMax = v; break;
#ifdef RT32_METAL_TEXTURE_LEVELS
    case GL_TEXTURE_BASE_LEVEL:
        im->baseLevel = (unsigned)MAX(0.0f, v);
        im->view = nil;
        break;
#endif
    case GL_TEXTURE_MAX_LEVEL:
        im->maxLevel = v;
        im->view = nil;
        break;
    case 0x84FE: im->filter.anisotropy = v; break;
    }
}
ENTRY(TexParameteri) { parameter(imageFor(ARG(0)), ARG(1), (int)ARG(2)); }
ENTRY(TexParameterf) { parameter(imageFor(ARG(0)), ARG(1), ARGF(2)); }
ENTRY(TexParameteriv) {
    if (ARG(1) == GL_TEXTURE_SWIZZLE_RGBA) {
        for (unsigned i = 0; i < 4; i++)
            parameter(imageFor(ARG(0)),GL_TEXTURE_SWIZZLE_R+i,rd32(ARG(2)+4*i));
    } else
        parameter(imageFor(ARG(0)),ARG(1),(int)rd32(ARG(2)));
}
ENTRY(TexParameterfv) { parameter(imageFor(ARG(0)), ARG(1), rdf(ARG(2))); }
ENTRY(SamplerParameteri) { parameter(objectFor(samplers, ARG(0)), ARG(1), (int)ARG(2)); }
ENTRY(SamplerParameterf) { parameter(objectFor(samplers, ARG(0)), ARG(1), ARGF(2)); }
ENTRY(SamplerParameterfv) { parameter(objectFor(samplers, ARG(0)), ARG(1), rdf(ARG(2))); }
ENTRY(BindRenderbuffer) { renderbuffer = ARG(1); }
ENTRY(RenderbufferStorage) { allocateImage(imageFor(ARG(0)), ARG(0), ARG(1), ARG(2), ARG(3), 1, 1); }
ENTRY(RenderbufferStorageMultisample) {
    allocateImage(imageFor(ARG(0)), ARG(0), ARG(2), ARG(3), ARG(4), 1, ARG(1));
}
ENTRY(BindFramebuffer) {
    NSNumber *key = @(ARG(1));
    if (!targets[key])
        targets[key] = [MTTarget new];
    MTTarget *t = targets[key];
    if (ARG(0) != GL_READ_FRAMEBUFFER && t != drawTarget) {
        // Hand off a large group at an existing pass boundary, at most
        // once per frame. Never split the middle of a visibility query.
        if (scheduleMetal && encodedQueries >= (reduceTraffic ? 1u : 32u) && !queueStats.early && !activeVisibility) {
            queueStats.early++;
            submit(NO);
        } else {
            endPass();
        }
        drawTarget = t;
    }
    if (ARG(0) != GL_DRAW_FRAMEBUFFER)
        readTarget = t;
}
static BOOL sameAttachment(MTAttachment a, MTAttachment b);

static void attach(GLenum target, GLenum point, GLuint name, GLuint level, GLuint layer) {
    MTTarget *t = target == GL_READ_FRAMEBUFFER ? readTarget : drawTarget;
    MTAttachment a = {name,level,layer};
    BOOL color = point >= GL_COLOR_ATTACHMENT0 && point < GL_COLOR_ATTACHMENT0 + 8;
    BOOL depth = point == GL_DEPTH_ATTACHMENT || point == GL_DEPTH_STENCIL_ATTACHMENT;
    BOOL stencil = point == GL_STENCIL_ATTACHMENT || point == GL_DEPTH_STENCIL_ATTACHMENT;
    unsigned index = point - GL_COLOR_ATTACHMENT0;
    BOOL changed = (color && !sameAttachment(t->colors[index], a)) ||
                   (depth && !sameAttachment(t->depth, a)) ||
                   (stencil && !sameAttachment(t->stencil, a));
    if (!scheduleMetal || (t == drawTarget && changed))
        endPass();
    else if (encoder)
        queueStats.keptPass++;
    if (color)
        t->colors[index] = a;
    if (depth)
        t->depth = a;
    if (stencil)
        t->stencil = a;
}
ENTRY(FramebufferTexture2D) { attach(ARG(0),ARG(1),ARG(3),ARG(4),cubeSlice(ARG(2))); }
ENTRY(FramebufferTextureLayer) { attach(ARG(0),ARG(1),ARG(2),ARG(3),ARG(4)); }
ENTRY(FramebufferRenderbuffer) { attach(ARG(0),ARG(1),ARG(3),0,0); }
static int colorIndex(unsigned token) {
    if (token == GL_NONE)
        return -1;
    return token >= GL_COLOR_ATTACHMENT0 && token < GL_COLOR_ATTACHMENT0+8 ? token-GL_COLOR_ATTACHMENT0 : 0;
}
ENTRY(ReadBuffer) { readTarget->read = colorIndex(ARG(0)); }
static void setDrawSlots(const int slots[8]) {
    if (scheduleMetal && !memcmp(drawTarget->draw, slots, sizeof drawTarget->draw)) {
        if (encoder)
            queueStats.keptPass++;
        return;
    }
    endPass();
    memcpy(drawTarget->draw, slots, sizeof drawTarget->draw);
}
ENTRY(DrawBuffer) {
    int slots[8] = {colorIndex(ARG(0)), -1, -1, -1, -1, -1, -1, -1};
    setDrawSlots(slots);
}
ENTRY(DrawBuffers) {
    int slots[8];
    for (unsigned i = 0; i < 8; i++)
        slots[i] = i < ARG(0) ? colorIndex(rd32(ARG(1)+4*i)) : -1;
    setDrawSlots(slots);
}
