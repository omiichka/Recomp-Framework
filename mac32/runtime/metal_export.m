#define GL_SILENCE_DEPRECATION
#import <Foundation/Foundation.h>
#import <dispatch/dispatch.h>
#import <OpenGL/gl3.h>
#import "metal_present.h"
#import "metal_live.h"
#import "metal_state.h"

// Capture at link time. Shader names can be recycled, and glShaderSource may have been rewritten by the runtime.
static NSArray *linked_stages(GLuint program) {
    GLint count = 0;
    glGetProgramiv(program, GL_ATTACHED_SHADERS, &count);
    if (count < 1)
        return nil;
    NSMutableData *storage = [NSMutableData dataWithLength:(NSUInteger)count * sizeof(GLuint)];
    GLuint *shaders = storage.mutableBytes;
    GLsizei returned = 0;
    glGetAttachedShaders(program, count, &returned, shaders);
    NSMutableArray *stages = [NSMutableArray array];
    for (GLsizei i = 0; i < returned; i++) {
        GLint type = 0;
        GLint length = 0;
        glGetShaderiv(shaders[i], GL_SHADER_TYPE, &type);
        glGetShaderiv(shaders[i], GL_SHADER_SOURCE_LENGTH, &length);
        if (length <= 1)
            return nil;
        NSMutableData *data = [NSMutableData dataWithLength:(NSUInteger)length];
        GLsizei written = 0;
        glGetShaderSource(shaders[i], length, &written, data.mutableBytes);
        NSString *source = [[NSString alloc] initWithBytes:data.bytes length:written encoding:NSUTF8StringEncoding];
        if (!source || written == 0)
            return nil;
        [stages addObject:@{@"type": @(type), @"source": source, @"shader": @(shaders[i])}];
    }
    return stages;
}

static NSArray *program_inputs(GLuint program, BOOL attributes) {
    GLint count = 0;
    GLint capacity = 0;
    glGetProgramiv(program, attributes ? GL_ACTIVE_ATTRIBUTES : GL_ACTIVE_UNIFORMS, &count);
    glGetProgramiv(program, attributes ? GL_ACTIVE_ATTRIBUTE_MAX_LENGTH : GL_ACTIVE_UNIFORM_MAX_LENGTH, &capacity);
    NSMutableArray *inputs = [NSMutableArray array];
    if (capacity <= 0)
        return inputs;
    NSMutableData *storage = [NSMutableData dataWithLength:(NSUInteger)capacity];
    GLchar *name = storage.mutableBytes;
    for (GLuint i = 0; i < (GLuint)count; i++) {
        GLenum type = 0;
        GLint size = 0;
        GLint location = -1;
        if (attributes) {
            glGetActiveAttrib(program, i, capacity, NULL, &size, &type, name);
            location = glGetAttribLocation(program, name);
        } else {
            glGetActiveUniform(program, i, capacity, NULL, &size, &type, name);
            location = glGetUniformLocation(program, name);
        }
        NSMutableDictionary *entry = [@{@"name": @(name), @"type": @(type), @"size": @(size),
                                         @"location": @(location)} mutableCopy];
        if (!attributes) {
            GLint block = -1;
            glGetActiveUniformsiv(program, 1, &i, GL_UNIFORM_BLOCK_INDEX, &block);
            if (block >= 0) {
                entry[@"block"] = @(block);
                GLint offset = 0;
                glGetActiveUniformsiv(program, 1, &i, GL_UNIFORM_OFFSET, &offset);
                entry[@"offset"] = @(offset);
            }
        }
        [inputs addObject:entry];
    }
    return inputs;
}

// Retain the successful link record even if the application has since detached its shaders.
static NSMutableDictionary<NSNumber *, NSString *> *program_files;
static NSString *session;

static BOOL pass_sources_ready(NSString *vert, NSString *frag) {
    return vert.length && frag.length && ![frag containsString:@"gl_FragCoord"] &&
           ![frag containsString:@"gl_FragDepth"] && ![frag containsString:@"gl_FrontFacing"] &&
           ![frag containsString:@"gl_Sample"] && ![frag containsString:@"dFdy"] &&
           ![vert containsString:@"gl_ClipDistance"];
}

static NSMutableSet *pass_candidates;
static void remember_candidate(GLuint program, NSArray *stages) {
    if (stages.count != 2)
        return;
    NSString *vert = nil;
    NSString *frag = nil;
    for (NSDictionary *stage in stages) {
        if ([stage[@"type"] intValue] == GL_VERTEX_SHADER)
            vert = stage[@"source"];
        if ([stage[@"type"] intValue] == GL_FRAGMENT_SHADER)
            frag = stage[@"source"];
    }
    if (pass_sources_ready(vert, frag)) {
        if (!pass_candidates)
            pass_candidates = [NSMutableSet set];
        [pass_candidates addObject:@(program)];
    }
}

void rt32_export_program(unsigned int program, const char *directory) {
    @autoreleasepool {
        static unsigned sequence;
        [program_files removeObjectForKey:@(program)];
        [pass_candidates removeObject:@(program)];
        static BOOL disabled;
        if (disabled)
            return;
        NSError *error = nil;
        if (!session) {
            NSString *root = [NSString stringWithUTF8String:directory];
            session = [root stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
            if (!session || ![NSFileManager.defaultManager createDirectoryAtPath:session
                                                    withIntermediateDirectories:YES attributes:nil error:&error]) {
                NSLog(@"[metal] cannot create capture directory: %@", error);
                disabled = YES;
                return;
            }
        }
        if (!program_files)
            program_files = [NSMutableDictionary dictionary];
        NSArray *stages = linked_stages(program);
        if (!stages.count)
            return;
        NSDictionary *record = @{@"version": @1, @"program": @(program), @"stages": stages,
                                 @"attributes": program_inputs(program, YES), @"uniforms": program_inputs(program, NO)};
        NSString *file = [NSString stringWithFormat:@"%06u-%u.json", ++sequence, program];
        NSData *bytes = [NSJSONSerialization dataWithJSONObject:record options:0 error:&error];
        if (![bytes writeToFile:[session stringByAppendingPathComponent:file] options:NSDataWritingAtomic error:&error]) {
            NSLog(@"[metal] capture disabled: %@", error);
            disabled = YES;
            return;
        }
        program_files[@(program)] = file.stringByDeletingPathExtension;
        const char *route = getenv("RT32_METAL_PASS");
        if (route && !strcmp(route, "capture"))
            remember_candidate(program, stages);
    }
}

// A one-draw snapshot. Never bind a guest buffer as GL_ARRAY_BUFFER or GL_ELEMENT_ARRAY_BUFFER here.
// The copy target lets us leave the game's VAO and uniform binding points alone.
static NSData *read_window(GLuint buffer, uint64_t start, uint64_t length,
                           NSMutableDictionary *window, NSUInteger *delta) {
    if (!buffer || !length || length > (32u << 20))
        return nil;
    glBindBuffer(GL_COPY_READ_BUFFER, buffer);
    GLint64 bytes = 0;
    GLint mapped = 0;
    glGetBufferParameteri64v(GL_COPY_READ_BUFFER, GL_BUFFER_SIZE, &bytes);
    glGetBufferParameteriv(GL_COPY_READ_BUFFER, GL_BUFFER_MAPPED, &mapped);
    if (mapped || bytes <= 0 || start >= (uint64_t)bytes || length > (uint64_t)bytes - start)
        return nil;
    uint64_t begin = start;
    uint64_t end = start + length;
    if (window) {
        // Adjacent attributes often refer to the same interleaved records.
        // Keep only one read, scoped to this snapshot so GL names can be reused.
        NSData *prior = window[@"data"];
        uint64_t origin = [window[@"begin"] unsignedLongLongValue];
        if (prior && [window[@"buffer"] unsignedIntValue] == buffer && start >= origin &&
            end - origin <= prior.length) {
            *delta = (NSUInteger)(start - origin);
            return prior;
        }
        // Include neighboring fields even if reflection lists the last one first.
        if (length <= (8u << 20)) {
            begin = start > 256 ? start - 256 : 0;
            end = MIN(end + 256, (uint64_t)bytes);
        }
        *delta = (NSUInteger)(start - begin);
    }
    NSMutableData *copy = [NSMutableData dataWithLength:(NSUInteger)(end - begin)];
    glGetBufferSubData(GL_COPY_READ_BUFFER, (GLintptr)begin, (GLsizeiptr)copy.length, copy.mutableBytes);
    if (window) {
        window[@"begin"] = @(begin);
        window[@"buffer"] = @(buffer);
        window[@"data"] = copy;
    }
    return copy;
}

static NSData *buffer_slice(GLuint buffer, uint64_t start, uint64_t length) {
    return read_window(buffer, start, length, nil, NULL);
}

// A compact local index space keeps a small draw from pulling in the entire streaming ring buffer.
static NSData *mesh_indices(int count, GLenum type, GLuint offset, GLint base, GLuint *first, GLuint *vertices) {
    unsigned width = type == GL_UNSIGNED_SHORT ? 2 : type == GL_UNSIGNED_INT ? 4 : type == GL_UNSIGNED_BYTE ? 1 : 0;
    if (!width || count <= 0 || count > 3000000 || count % 3 || glIsEnabled(GL_PRIMITIVE_RESTART))
        return nil;
    GLint buffer = 0;
    glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &buffer);
    NSData *source = buffer_slice(buffer, offset, (uint64_t)count * width);
    if (!source)
        return nil;
    NSMutableData *output = [NSMutableData dataWithLength:(NSUInteger)count * sizeof(uint32_t)];
    uint32_t *indices = output.mutableBytes;
    uint32_t low = UINT32_MAX;
    uint32_t high = 0;
    for (int i = 0; i < count; i++) {
        uint32_t raw = 0;
        memcpy(&raw, (const uint8_t *)source.bytes + i * width, width);
        int64_t value = (int64_t)raw + base;
        if (value < 0 || value > UINT32_MAX)
            return nil;
        indices[i] = (uint32_t)value;
        low = MIN(low, indices[i]);
        high = MAX(high, indices[i]);
    }
    if (high - low >= 1000000)
        return nil;
    if (low) {
        for (int i = 0; i < count; i++)
            indices[i] -= low;
    }
    *first = low;
    *vertices = high - low + 1;
    return output;
}

static int scalar_size(GLenum type) {
    switch (type) {
        case GL_BYTE:
        case GL_UNSIGNED_BYTE: return 1;
        case GL_HALF_FLOAT:
        case GL_SHORT:
        case GL_UNSIGNED_SHORT: return 2;
        case GL_FLOAT:
        case GL_INT:
        case GL_UNSIGNED_INT: return 4;
        default: return 0;
    }
}

static GLint vertex_parameter(GLuint index, GLenum parameter) {
    GLint value = 0;
    glGetVertexAttribiv(index, parameter, &value);
    return value;
}

static NSDictionary *read_vertex_stream(GLuint index, GLuint first, GLuint vertices, NSUInteger *budget,
                                        BOOL binary, NSMutableDictionary *window) {
    GLint buffer = vertex_parameter(index, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING);
    GLint type = vertex_parameter(index, GL_VERTEX_ATTRIB_ARRAY_TYPE);
    GLint size = vertex_parameter(index, GL_VERTEX_ATTRIB_ARRAY_SIZE);
    GLint stride = vertex_parameter(index, GL_VERTEX_ATTRIB_ARRAY_STRIDE);
    int width = scalar_size(type) * size;
    if (!buffer || size < 1 || size > 4 || width <= 0 || stride < 0)
        return nil;
    if (!stride)
        stride = width;
    void *pointer = NULL;
    glGetVertexAttribPointerv(index, GL_VERTEX_ATTRIB_ARRAY_POINTER, &pointer);
    uint64_t offset = (uintptr_t)pointer;
    uint64_t skip = (uint64_t)first * stride;
    uint64_t bytes = (uint64_t)(vertices - 1) * stride + width;
    if (offset > UINT64_MAX - skip || (uint64_t)width * vertices > *budget)
        return nil;
    NSUInteger delta = 0;
    NSData *source = read_window(buffer, offset + skip, bytes, stride == width ? nil : window, &delta);
    if (!source)
        return nil;
    NSData *packed = source;
    if (stride != width || source.length != (NSUInteger)width * vertices) {
        NSMutableData *compact = [NSMutableData dataWithLength:(NSUInteger)width * vertices];
        for (GLuint i = 0; i < vertices; i++)
            memcpy((uint8_t *)compact.mutableBytes + (NSUInteger)i * width,
                   (const uint8_t *)source.bytes + delta + (size_t)i * stride, width);
        packed = compact;
    }
    *budget -= packed.length;
    return @{@"location": @(index), @"type": @(type), @"components": @(size),
             @"normalized": @(vertex_parameter(index, GL_VERTEX_ATTRIB_ARRAY_NORMALIZED)),
             @"integer": @(vertex_parameter(index, GL_VERTEX_ATTRIB_ARRAY_INTEGER)),
             @"data": binary ? packed : (id)[packed base64EncodedStringWithOptions:0]};
}

static NSDictionary *vertex_stream(GLuint index, GLuint first, GLuint vertices, NSUInteger *budget, BOOL binary) {
    return read_vertex_stream(index, first, vertices, budget, binary, nil);
}

static NSArray *uniform_blocks(GLuint program, BOOL binary) {
    GLint count = 0;
    glGetProgramiv(program, GL_ACTIVE_UNIFORM_BLOCKS, &count);
    NSMutableArray *blocks = [NSMutableArray array];
    for (GLuint i = 0; i < (GLuint)count; i++) {
        GLint slot = 0;
        GLint length = 0;
        GLint capacity = 0;
        glGetActiveUniformBlockiv(program, i, GL_UNIFORM_BLOCK_BINDING, &slot);
        glGetActiveUniformBlockiv(program, i, GL_UNIFORM_BLOCK_DATA_SIZE, &length);
        glGetActiveUniformBlockiv(program, i, GL_UNIFORM_BLOCK_NAME_LENGTH, &capacity);
        if (capacity < 1 || length <= 0 || length > 1048576)
            continue;
        NSMutableData *name = [NSMutableData dataWithLength:(NSUInteger)capacity];
        glGetActiveUniformBlockName(program, i, capacity, NULL, name.mutableBytes);
        GLint buffer = 0;
        GLint64 start = 0;
        GLint64 available = 0;
        glGetIntegeri_v(GL_UNIFORM_BUFFER_BINDING, slot, &buffer);
        glGetInteger64i_v(GL_UNIFORM_BUFFER_START, slot, &start);
        glGetInteger64i_v(GL_UNIFORM_BUFFER_SIZE, slot, &available);
        if (start < 0 || (available && available < length))
            continue;
        NSData *bytes = buffer_slice(buffer, start, length);
        if (bytes)
            [blocks addObject:@{@"name": [NSString stringWithUTF8String:name.bytes], @"binding": @(slot),
                                @"block": @(i), @"data": binary ? bytes : (id)[bytes base64EncodedStringWithOptions:0]}];
    }
    return blocks;
}

static NSDictionary *snapshot(GLint program, int count, GLenum type, GLuint offset, GLint base) {
    GLuint first = 0;
    GLuint vertices = 0;
    NSData *indices = mesh_indices(count, type, offset, base, &first, &vertices);
    if (!indices)
        return nil;
    NSMutableArray *streams = [NSMutableArray array];
    GLint limit = 0;
    glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, &limit);
    NSUInteger budget = 48u << 20;
    for (GLuint i = 0; i < (GLuint)limit; i++) {
        if (!vertex_parameter(i, GL_VERTEX_ATTRIB_ARRAY_ENABLED))
            continue;
        NSDictionary *stream = vertex_stream(i, first, vertices, &budget, NO);
        if (stream)
            [streams addObject:stream];
    }
    if (!streams.count)
        return nil;
    GLint viewport[4];
    glGetIntegerv(GL_VIEWPORT, viewport);
    return @{@"version": @1, @"link": program_files[@(program)], @"first": @(first),
             @"vertices": @(vertices), @"indices": [indices base64EncodedStringWithOptions:0],
             @"streams": streams, @"blocks": uniform_blocks(program, NO),
             @"viewport": @[@(viewport[0]), @(viewport[1]), @(viewport[2]), @(viewport[3])]};
}

// Store large pixel uploads beside the draw. Keep the geometry record usable even if an image is unsupported.
static GLint sampling_parameter(GLuint sampler, GLenum key) {
    GLint value = 0;
    if (sampler)
        glGetSamplerParameteriv(sampler, key, &value);
    else
        glGetTexParameteriv(GL_TEXTURE_2D, key, &value);
    return value;
}

static GLint level_parameter(GLint level, GLenum key) {
    GLint value = 0;
    glGetTexLevelParameteriv(GL_TEXTURE_2D, level, key, &value);
    return value;
}

static BOOL is_srgb(GLint format) {
    // Compressed sRGB S3TC formats are extension tokens in the core profile.
    return format == GL_SRGB || format == GL_SRGB_ALPHA || format == GL_SRGB8 ||
           format == GL_SRGB8_ALPHA8 || (format >= 0x8C4C && format <= 0x8C4F);
}

static NSDictionary *capture_image(GLint texture, NSUInteger *remaining, BOOL live) {
    GLint base = 0;
    GLint last = 0;
    glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, &base);
    glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, &last);
    if (base < 0 || last < base || base > 14)
        return nil;
    GLint width = level_parameter(base, GL_TEXTURE_WIDTH);
    GLint height = level_parameter(base, GL_TEXTURE_HEIGHT);
    if (width <= 0 || height <= 0 || width > 8192 || height > 8192)
        return nil;
    GLint format = level_parameter(base, GL_TEXTURE_INTERNAL_FORMAT);
    GLint channel = level_parameter(base, GL_TEXTURE_RED_TYPE);
    if (channel != GL_UNSIGNED_NORMALIZED && channel != GL_FLOAT && channel != GL_SIGNED_NORMALIZED)
        return nil;
    if (level_parameter(base, GL_TEXTURE_DEPTH_SIZE))
        return nil;
    // Convert compressed formats with GL. Keep signed and HDR values out of the unsigned normalization path.
    BOOL wide = channel != GL_UNSIGNED_NORMALIZED || level_parameter(base, GL_TEXTURE_RED_SIZE) > 8;
    NSString *encoding = wide ? @"rgba16f" : (is_srgb(format) ? @"srgb8" : @"rgba8");
    GLenum read_format = GL_RGBA;
    GLenum read_type = wide ? GL_HALF_FLOAT : GL_UNSIGNED_BYTE;
    unsigned pixel_size = wide ? 8 : 4;
    if (live && rt32_extended_state()) {
        // Preserve the driver's raw channel count. Metal supplies zero in absent
        // color channels and one for missing alpha before applying the swizzle.
        switch (format) {
            case GL_R8:
            case GL_R16F:
            case GL_R32F:
                read_format = GL_RED;
                break;
            case GL_RG8:
            case GL_RG16F:
            case GL_RG32F:
                read_format = GL_RG;
                break;
        }
        if (format == GL_R32F || format == GL_RG32F || format == GL_RGBA32F)
            read_type = GL_FLOAT;
        unsigned channels = read_format == GL_RED ? 1 : read_format == GL_RG ? 2 : 4;
        pixel_size = channels * (read_type == GL_FLOAT ? 4 : wide ? 2 : 1);
        if (channels != 4 || read_type == GL_FLOAT) {
            NSString *prefix = channels == 1 ? @"r" : channels == 2 ? @"rg" : @"rgba";
            encoding = [prefix stringByAppendingString:read_type == GL_FLOAT ? @"32f" : wide ? @"16f" : @"8"];
        }
    }
    GLint swizzle[4] = { GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA };
    glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_RGBA, swizzle);
    NSMutableData *pixels = [NSMutableData data];
    int levels = 0;
    int w = width;
    int h = height;
    for (GLint level = base; level <= last; level++) {
        if (level_parameter(level, GL_TEXTURE_WIDTH) != w || level_parameter(level, GL_TEXTURE_HEIGHT) != h ||
            level_parameter(level, GL_TEXTURE_INTERNAL_FORMAT) != format)
            break;
        NSUInteger bytes = (NSUInteger)w * h * pixel_size;
        if (bytes > *remaining - pixels.length)
            return nil;
        NSUInteger start = pixels.length;
        [pixels increaseLengthBy:bytes];
        glGetTexImage(GL_TEXTURE_2D, level, read_format, read_type,
                      (uint8_t *)pixels.mutableBytes + start);
        levels++;
        if (w == 1 && h == 1)
            break;
        w = MAX(1, w / 2);
        h = MAX(1, h / 2);
    }
    if (!levels)
        return nil;
    NSString *file = [NSString stringWithFormat:@"image-%u.bin", (GLuint)texture];
    NSError *error = nil;
    if (!live && ![pixels writeToFile:[session stringByAppendingPathComponent:file] options:NSDataWritingAtomic error:&error]) {
        NSLog(@"[metal] cannot save image: %@", error);
        return nil;
    }
    *remaining -= pixels.length;
    return @{@"file": file, @"bytes": live ? pixels : (id)[NSNull null], @"width": @(width), @"height": @(height), @"levels": @(levels), @"encoding": encoding,
             @"swizzle": @[@(swizzle[0]), @(swizzle[1]), @(swizzle[2]), @(swizzle[3])]};
}

static GLfloat sampling_float(GLuint sampler, GLenum key) {
    GLfloat value = 0;
    if (sampler)
        glGetSamplerParameterfv(sampler, key, &value);
    else
        glGetTexParameterfv(GL_TEXTURE_2D, key, &value);
    return value;
}

static NSDictionary *capture_material(GLuint program, NSSet *wanted) {
    GLint active = 0;
    GLint pbo = 0;
    GLint unit_count = 0;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &pbo);
    glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &unit_count);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    // glGetTexImage must use a tightly packed destination regardless of the game's readback state.
    const GLenum keys[] = { GL_PACK_ALIGNMENT, GL_PACK_ROW_LENGTH, GL_PACK_SKIP_ROWS, GL_PACK_SKIP_PIXELS,
                            GL_PACK_IMAGE_HEIGHT, GL_PACK_SKIP_IMAGES, GL_PACK_SWAP_BYTES, GL_PACK_LSB_FIRST };
    GLint saved[sizeof keys / sizeof keys[0]];
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) {
        glGetIntegerv(keys[i], &saved[i]);
        glPixelStorei(keys[i], i == 0 ? 1 : 0);
    }

    NSUInteger remaining = (wanted ? 16u : 96u) << 20;
    NSMutableDictionary *images = [NSMutableDictionary dictionary];
    NSMutableDictionary *samples = [NSMutableDictionary dictionary];
    for (NSDictionary *uniform in program_inputs(program, NO)) {
        if (wanted && ![wanted containsObject:uniform[@"name"]])
            continue;
        if ([uniform[@"type"] intValue] != GL_SAMPLER_2D || [uniform[@"size"] intValue] != 1)
            continue;
        GLint location = [uniform[@"location"] intValue];
        if (location < 0)
            continue;
        GLint unit = -1;
        glGetUniformiv(program, location, &unit);
        if (unit < 0 || unit >= unit_count)
            continue;
        glActiveTexture(GL_TEXTURE0 + unit);
        GLint texture = 0;
        GLint sampler = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
        glGetIntegerv(GL_SAMPLER_BINDING, &sampler);
        if (!texture || sampling_parameter(sampler, GL_TEXTURE_COMPARE_MODE) != GL_NONE)
            continue;
        NSString *key = [NSString stringWithFormat:@"%u", (GLuint)texture];
        if (!images[key]) {
            @autoreleasepool {
                NSDictionary *image = capture_image(texture, &remaining, wanted != nil);
                if (image)
                    images[key] = image;
            }
        }
        if (!images[key])
            continue;
        if (wanted && rt32_extended_state()) {
            float low = sampling_float(sampler, GL_TEXTURE_MIN_LOD);
            float high = sampling_float(sampler, GL_TEXTURE_MAX_LOD);
            if (sampling_float(sampler, GL_TEXTURE_LOD_BIAS) != 0 || high < 0 || low > high)
                continue;
            GLint min = sampling_parameter(sampler, GL_TEXTURE_MIN_FILTER);
            if (min != GL_LINEAR && min != GL_NEAREST) {
                GLint maxLevel = 0;
                GLint base = 0;
                glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, &maxLevel);
                glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, &base);
                NSDictionary *image = images[key];
                int extent = MAX([image[@"width"] intValue], [image[@"height"] intValue]);
                int needed = 1;
                while (extent > 1 && needed <= maxLevel - base) {
                    extent >>= 1;
                    needed++;
                }
                if ([image[@"levels"] intValue] < needed)
                    continue;
            }
            samples[uniform[@"name"]] = @{@"image": key, @"unit": @(unit), @"minLod": @(MAX(0.f, low)),
                                          @"maxLod": @(high), @"minFilter": @(min),
                                          @"wrapS": @(sampling_parameter(sampler, GL_TEXTURE_WRAP_S)),
                                          @"wrapT": @(sampling_parameter(sampler, GL_TEXTURE_WRAP_T)),
                                          @"magFilter": @(sampling_parameter(sampler, GL_TEXTURE_MAG_FILTER))};
            continue;
        }
        samples[uniform[@"name"]] = @{@"image": key, @"unit": @(unit),
                                     @"wrapS": @(sampling_parameter(sampler, GL_TEXTURE_WRAP_S)),
                                     @"wrapT": @(sampling_parameter(sampler, GL_TEXTURE_WRAP_T)),
                                     @"minFilter": @(sampling_parameter(sampler, GL_TEXTURE_MIN_FILTER)),
                                     @"magFilter": @(sampling_parameter(sampler, GL_TEXTURE_MAG_FILTER))};
    }
    glActiveTexture((GLenum)active);
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++)
        glPixelStorei(keys[i], saved[i]);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, (GLuint)pbo);
    return @{@"images": images, @"samples": samples};
}

static BOOL pass_capture;
static BOOL pass_captured;

void rt32_export_draw(unsigned frame, unsigned draw, unsigned mode, int count, unsigned index_type,
                      unsigned offset, int base_vertex) {
    static unsigned selected_frame;
    static unsigned selected_draw;
    static BOOL configured;
    static BOOL finished;
    if (!configured) {
        configured = YES;
        const char *spec = getenv("RT32_METAL_DRAW");
        if (!spec || sscanf(spec, "%u:%u", &selected_frame, &selected_draw) < 1 || !selected_frame)
            finished = YES;
    }
    if (finished || (pass_capture ? frame < selected_frame : frame != selected_frame) ||
        (selected_draw && draw != selected_draw) ||
        mode != GL_TRIANGLES || (!pass_capture && !selected_draw && count < 96))
        return;
    @autoreleasepool {
        GLint program = 0;
        glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        if (!program_files[@(program)])
            return;
        GLint previous = 0;
        glGetIntegerv(GL_COPY_READ_BUFFER, &previous);
        NSMutableDictionary *record = [snapshot(program, count, index_type, offset, base_vertex) mutableCopy];
        glBindBuffer(GL_COPY_READ_BUFFER, (GLuint)previous);
        if (!record)
            return;
        finished = YES;
        record[@"frame"] = @(frame);
        record[@"draw"] = @(draw);
        const char *material = getenv("RT32_METAL_MATERIAL");
        if (pass_capture || (material && !strcmp(material, "1")))
            record[@"material"] = capture_material(program, nil);
        NSError *error = nil;
        NSData *json = [NSJSONSerialization dataWithJSONObject:record options:0 error:&error];
        NSString *file = [session stringByAppendingPathComponent:@"geometry.rt32"];
        if (![json writeToFile:file options:NSDataWritingAtomic error:&error])
            NSLog(@"[metal] cannot save draw: %@", error);
        else {
            pass_captured = pass_capture;
            fprintf(stderr, "[metal] frame %u draw %u: %s\n", frame, draw, file.fileSystemRepresentation);
        }
    }
}

// Live inspection is independent of file capture. Keep all GL reads inside the guest draw, before UE3
// can recycle its streaming buffers. Only Metal objects and immutable snapshots reach presentation.
static NSMutableDictionary *live_catalog;
static NSMutableDictionary *live_definitions;
static NSMutableDictionary *live_programs;
static unsigned live_interval = 15;
static unsigned live_number;
static unsigned live_position;
static BOOL live_wire;
static BOOL live_enabled;

static unsigned live_option(const char *name, unsigned fallback, unsigned maximum) {
    const char *text = getenv(name);
    if (!text || !*text)
        return fallback;
    char *end = NULL;
    unsigned long value = strtoul(text, &end, 10);
    return *end || value > maximum ? fallback : (unsigned)value;
}

#include "metal_metrics.inc"

static NSDictionary *read_program(NSString *dir) {
    NSData *json = [NSData dataWithContentsOfFile:[dir stringByAppendingPathComponent:@"bindings.json"]];
    NSDictionary *meta = json ? [NSJSONSerialization JSONObjectWithData:json options:0 error:NULL] : nil;
    if (![meta isKindOfClass:NSDictionary.class] || ![meta[@"metal_binding_model"] isEqual:@"decoration"] ||
        ![meta[@"vert"] isKindOfClass:NSDictionary.class] || ![meta[@"frag"] isKindOfClass:NSDictionary.class])
        return nil;
    NSMutableDictionary *settings = [meta mutableCopy];
    for (NSString *stage in @[@"vert", @"frag"]) {
        NSString *key = [@"linked." stringByAppendingString:stage];
        NSString *source = [NSString stringWithFormat:@"scene.%@.metal", stage];
        settings[key] = [NSString stringWithContentsOfFile:[dir stringByAppendingPathComponent:key]
                                                 encoding:NSUTF8StringEncoding error:NULL];
        settings[source] = [NSString stringWithContentsOfFile:[dir stringByAppendingPathComponent:source]
                                                    encoding:NSUTF8StringEncoding error:NULL];
        if (![settings[key] length] || ![settings[source] length])
            return nil;
    }
    settings[@"directory"] = dir;
    return [settings copy];
}

static void add_program(NSString *dir) {
    NSDictionary *program = read_program(dir);
    if (!program)
        return;
    NSArray *key = @[program[@"linked.vert"], program[@"linked.frag"]];
    if (!live_catalog[key])
        live_catalog[key] = program;
}

static void live_configure(void) {
    const char *mode = getenv("RT32_PRESENT");
    const char *choice = getenv("RT32_METAL_LIVE");
    configure_metrics();
    if (!mode || strcmp(mode, "metal") || !choice || !*choice)
        return;
    live_interval = MAX(1u, live_option("RT32_METAL_INTERVAL", 15, 600));
    live_number = live_option("RT32_METAL_INDEX", 0, 100000);
    live_position = live_option("RT32_METAL_POSITION", 0, 30);
    live_wire = !strcmp(choice, "mesh");
    if (!live_wire) {
        NSString *dir = [NSString stringWithUTF8String:choice];
        if (!dir.isAbsolutePath)
            return;
        live_catalog = [NSMutableDictionary dictionary];
        live_definitions = [NSMutableDictionary dictionary];
        add_program(dir);
#ifdef RT32_METAL_GROUPS
        if (!live_catalog.count && rt32_extended_state()) {
            NSArray *children = [[NSFileManager defaultManager] contentsOfDirectoryAtPath:dir error:NULL];
            for (NSString *name in [children sortedArrayUsingSelector:@selector(compare:)]) {
                if (live_catalog.count >= 128)
                    break;
                @autoreleasepool {
                    add_program([dir stringByAppendingPathComponent:name]);
                }
            }
        }
#endif
        if (!live_catalog.count)
            return;
        fprintf(stderr, "[metal-live] loaded %lu shader pairs\n", (unsigned long)live_catalog.count);
        live_programs = [NSMutableDictionary dictionary];
    }
    live_enabled = YES;
    fprintf(stderr, "[metal-live] %s, minimum interval %u frames\n", live_wire ? "mesh" : "material", live_interval);
}

void rt32_live_link(unsigned program, int linked) {
    @autoreleasepool {
        static dispatch_once_t once;
        dispatch_once(&once, ^{
            live_configure();
            if (!live_enabled)
                fprintf(stderr, "[metal-live] needs RT32_PRESENT=metal and mesh or a converted stage 4 folder\n");
        });
        if (!live_enabled || live_wire)
            return;
        if (rt32_guard_enabled())
            rt32_guard_relink(program);
        [live_programs removeObjectForKey:@(program)];
        [live_definitions removeObjectForKey:@(program)];
        if (!linked)
            return;
        NSArray *stages = linked_stages(program);
        if (stages.count != 2)
            return;
        NSString *vert = nil;
        NSString *frag = nil;
        for (NSDictionary *stage in stages) {
            GLenum type = [stage[@"type"] unsignedIntValue];
            if (type == GL_VERTEX_SHADER)
                vert = stage[@"source"];
            if (type == GL_FRAGMENT_SHADER)
                frag = stage[@"source"];
        }
        if (!vert || !frag)
            return;
        NSDictionary *pair = live_catalog[@[vert, frag]];
        if (!pair)
            return;
        live_definitions[@(program)] = pair;
        NSMutableDictionary *locations = [NSMutableDictionary dictionary];
        for (NSDictionary *input in program_inputs(program, YES))
            locations[input[@"name"]] = input[@"location"];
        live_programs[@(program)] = locations;
        fprintf(stderr, "[metal-live] matched GL program %u\n", program);
    }
}

static NSArray *program_textures(NSDictionary *definition) {
    NSArray *fragment = definition[@"frag"][@"textures"] ?: @[];
    NSArray *vertex = definition[@"vert"][@"textures"];
    return vertex.count ? [fragment arrayByAddingObjectsFromArray:vertex] : fragment;
}

static NSDictionary *snapshot_with_window(GLuint program, int count, GLenum type, GLuint offset, GLint base,
                                          NSMutableDictionary *window) {
    GLuint first = 0;
    GLuint vertices = 0;
    NSData *indices = nil;
    if (type == GL_NONE && rt32_extended_state()) {
        // Keep the original first vertex for the vertex-ID guard.
        if (base < 0 || count < 3 || count > 131072 || (uint64_t)base + count > INT32_MAX)
            return nil;
        first = (GLuint)base;
        vertices = (GLuint)count;
        NSMutableData *linear = [NSMutableData dataWithLength:(NSUInteger)count * sizeof(uint32_t)];
        uint32_t *order = linear.mutableBytes;
        for (GLuint i = 0; i < vertices; i++)
            order[i] = i;
        indices = linear;
    } else {
        indices = mesh_indices(count, type, offset, base, &first, &vertices);
    }
    if (!indices || vertices > 131072)
        return nil;
    GLint limit = 0;
    glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, &limit);
    NSUInteger budget = 8u << 20;
    NSMutableDictionary *streams = [NSMutableDictionary dictionary];
    NSDictionary *live_definition = live_definitions[@(program)];
    NSArray *inputs = live_wire ? @[@{@"location": @0}] : live_definition[@"vert"][@"inputs"];
    if (!inputs.count && (!live_definition || !rt32_extended_state()))
        return nil;
    for (NSDictionary *input in inputs) {
        NSNumber *index = live_wire ? @(live_position) : live_programs[@(program)][input[@"name"]];
        if (!index || index.unsignedIntValue >= (GLuint)limit || !input[@"location"])
            return nil;
        GLuint location = index.unsignedIntValue;
        if (!vertex_parameter(location, GL_VERTEX_ATTRIB_ARRAY_ENABLED))
            return nil;
        if (getenv("RT32_METAL_PASS") && vertex_parameter(location, GL_VERTEX_ATTRIB_ARRAY_DIVISOR))
            return nil;
        if (live_wire && (vertex_parameter(location, GL_VERTEX_ATTRIB_ARRAY_TYPE) != GL_FLOAT ||
                          vertex_parameter(location, GL_VERTEX_ATTRIB_ARRAY_SIZE) < 3))
            return nil;
        NSDictionary *stream = read_vertex_stream(location, first, vertices, &budget, YES, window);
        if (!stream)
            return nil;
        streams[input[@"location"]] = stream;
    }
    GLint viewport[4];
    glGetIntegerv(GL_VIEWPORT, viewport);
    if (viewport[2] <= 0 || viewport[3] <= 0)
        return nil;
    NSMutableDictionary *packet = [@{@"indices": indices, @"streams": streams, @"first": @(first),
                                     @"width": @(viewport[2]), @"height": @(viewport[3])} mutableCopy];
    if (!live_wire) {
        packet[@"definition"] = live_definition;
        packet[@"blocks"] = uniform_blocks(program, YES);
        NSArray *textures = program_textures(packet[@"definition"]);
        if (textures.count) {
            NSSet *wanted = [NSSet setWithArray:[textures valueForKey:@"name"]];
            packet[@"material"] = capture_material(program, wanted);
        }
    }
    return packet;
}

static NSDictionary *live_snapshot(GLuint program, int count, GLenum type, GLuint offset, GLint base) {
    return snapshot_with_window(program, count, type, offset, base, nil);
}

void rt32_live_draw(unsigned frame, unsigned draw, unsigned mode, int count,
                    unsigned type, unsigned offset, int base) {
    extern volatile int host_mfx_off;
    static unsigned next;
    static unsigned attempted;
    if (!live_enabled || host_mfx_off || rt32_live_disabled() || frame < next || frame == attempted || mode != GL_TRIANGLES ||
        count < 3 || count > 393216 || (live_number && live_number != draw) ||
        (live_wire && !live_number && count < 96))
        return;
    @autoreleasepool {
        GLint program = 0;
        glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        if (!program || (!live_wire && !live_programs[@(program)]))
            return;
        // Never stall on a succession of readbacks when a layout cannot be translated.
        if (live_wire) {
            GLint limit = 0;
            glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, &limit);
            if (live_position >= (unsigned)limit ||
                !vertex_parameter(live_position, GL_VERTEX_ATTRIB_ARRAY_ENABLED) ||
                vertex_parameter(live_position, GL_VERTEX_ATTRIB_ARRAY_TYPE) != GL_FLOAT ||
                vertex_parameter(live_position, GL_VERTEX_ATTRIB_ARRAY_SIZE) < 3)
                return;
        }
        attempted = frame;
        next = frame + live_interval;
        GLint previous = 0;
        glGetIntegerv(GL_COPY_READ_BUFFER, &previous);
        NSMutableDictionary *packet = [live_snapshot(program, count, type, offset, base) mutableCopy];
        glBindBuffer(GL_COPY_READ_BUFFER, (GLuint)previous);
        if (!packet)
            return;
        packet[@"frame"] = @(frame);
        packet[@"interval"] = @(live_interval);
        rt32_live_submit(packet);
    }
}

// Stage 5. Capture can run without a previously converted program. Compare and replace both require
// the exact linked shader pair and never promote a diagnostic wireframe to a guest draw.
static BOOL pass_supported_inputs(GLuint program) {
    for (NSDictionary *uniform in program_inputs(program, NO)) {
        if (uniform[@"block"] || [uniform[@"location"] intValue] < 0)
            continue;
        if ([uniform[@"type"] intValue] != GL_SAMPLER_2D || [uniform[@"size"] intValue] != 1)
            return NO;
    }
    return YES;
}

static BOOL pass_program_ready(GLuint program) {
    NSDictionary *live_definition = live_definitions[@(program)];
    if (!live_programs[@(program)] || !live_definition || live_wire || rt32_live_disabled())
        return NO;
    return pass_sources_ready(live_definition[@"linked.vert"], live_definition[@"linked.frag"]);
}

static BOOL pass_packet_ready(NSDictionary *packet) {
    if (!packet)
        return NO;
    NSArray *textures = program_textures(packet[@"definition"]);
    for (NSDictionary *texture in textures) {
        if (!packet[@"material"][@"samples"][texture[@"name"]])
            return NO;
    }
    return YES;
}

#ifdef RT32_METAL_GROUPS
// Only the render thread that owns the GL context can issue or drain a run.
// Keep guest offsets, never guest pointers or an open Metal encoder.
enum { group_max_draws = 8 };
typedef struct {
    unsigned frame;
    unsigned first_draw;
    GLuint program;
    GLenum type;
    GLuint offset;
    GLint base;
    unsigned width;
    unsigned total;
    unsigned counts[group_max_draws];
} IndexedGroup;

static _Thread_local IndexedGroup indexed_group;
_Thread_local unsigned rt32_group_size;
static unsigned group_limit;

static unsigned group_index_width(GLenum type) {
    switch (type) {
        case GL_UNSIGNED_BYTE: return 1;
        case GL_UNSIGNED_SHORT: return 2;
        case GL_UNSIGNED_INT: return 4;
        default: return 0;
    }
}

static unsigned configured_group_limit(unsigned budget) {
    if (rt32_plane_updates() || rt32_guard_enabled())
        return 0;
    if (budget < 2 || live_number || getenv("RT32_GL_SAMPLES") || getenv("RT32_CLAMP_R11") ||
        getenv("RT32_TRACE_GL") || getenv("RT32_GL_CHECK"))
        return 0;
    unsigned requested = live_option("RT32_METAL_BATCH", 0, group_max_draws);
    return requested >= 2 ? MIN(requested, budget) : 0;
}

static BOOL group_input_ready(GLuint program) {
    GLint elements = 0;
    glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &elements);
    if (!elements)
        return NO;
    // Transform feedback could write a buffer consumed by a later member.
    GLint varyings = 0;
    glGetProgramiv(program, GL_TRANSFORM_FEEDBACK_VARYINGS, &varyings);
    if (varyings)
        return NO;
    NSDictionary *live_definition = live_definitions[@(program)];
    // Rebasing a whole range must not change shader-visible vertex numbers.
    return ![live_definition[@"scene.vert.metal"] containsString:@"[[vertex_id]]"] &&
           ![live_definition[@"linked.vert"] containsString:@"gl_VertexID"];
}

static BOOL encode_group(const IndexedGroup *group, unsigned draws) {
    GLint previous = 0;
    glGetIntegerv(GL_COPY_READ_BUFFER, &previous);
    // Contiguous indices and an unchanged base let us read one common vertex
    // range, one set of blocks and one material for all member draws.
    NSMutableDictionary *window = [NSMutableDictionary dictionary];
    NSDictionary *snapshot = snapshot_with_window(group->program, (int)group->total, group->type,
                                                 group->offset, group->base, window);
    NSMutableDictionary *packet = [snapshot mutableCopy];
    glBindBuffer(GL_COPY_READ_BUFFER, (GLuint)previous);
    if (!pass_packet_ready(packet))
        return NO;
    if (draws > 1) {
        NSMutableArray *ranges = [NSMutableArray arrayWithCapacity:draws];
        for (unsigned i = 0; i < draws; i++)
            [ranges addObject:@(group->counts[i])];
        packet[@"indexCounts"] = ranges;
    }
    return rt32_pass_bridge(packet, NO) == RT32_REPLACED_DRAW;
}

static void replay_group(const IndexedGroup *group, unsigned draws) {
    uintptr_t offset = group->offset;
    for (unsigned i = 0; i < draws; i++) {
        glDrawElementsBaseVertex(GL_TRIANGLES, (GLsizei)group->counts[i], group->type,
                                 (const void *)offset, group->base);
        offset += (uintptr_t)group->counts[i] * group->width;
    }
}

void rt32_finish_group_locked(void) {
    unsigned draws = rt32_group_size;
    if (!draws)
        return;
    IndexedGroup group = indexed_group;
    rt32_group_size = 0;
    @autoreleasepool {
        extern volatile int host_mfx_off;
        uint64_t start = begin_pass_clock();
        BOOL replaced = !host_mfx_off && encode_group(&group, draws);
        end_pass_clock(start);
        stats.submitted += draws;
        if (replaced)
            stats.replaced += draws;
        else
            stats.rejected += draws;
        if (!replaced)
            replay_group(&group, draws);
        static unsigned groups;
        static unsigned batched;
        static unsigned replayed;
        groups++;
        if (replaced && draws > 1)
            batched += draws;
        if (!replaced)
            replayed += draws;
        if (groups == 1 || groups % 120 == 0)
            fprintf(stderr, "[metal-group] frame %u draw %u: %u groups, %u draws batched, %u GL replays\n",
                    group.frame, group.first_draw, groups, batched, replayed);
    }
}

static BOOL group_can_append(unsigned frame, unsigned draw, GLuint program, GLenum type,
                             GLuint offset, GLint base, unsigned count) {
    const IndexedGroup *group = &indexed_group;
    uint64_t next_offset = (uint64_t)group->offset + (uint64_t)group->total * group->width;
    return group->frame == frame && group->first_draw + rt32_group_size == draw &&
           group->program == program && group->type == type && group->base == base &&
           next_offset == offset && count <= 393216u - group->total;
}

static BOOL enqueue_group(unsigned frame, unsigned draw, GLuint program, GLenum type, GLuint offset,
                          GLint base, unsigned count, BOOL last_attempt) {
    unsigned width = group_index_width(type);
    if (!width || offset % width || (uint64_t)offset + (uint64_t)count * width > UINT32_MAX)
        return NO;
    if (rt32_group_size && !group_can_append(frame, draw, program, type, offset, base, count))
        rt32_finish_group_locked();
    if (!rt32_group_size) {
        if (!group_input_ready(program))
            return NO;
        indexed_group = (IndexedGroup){
            .frame = frame,
            .first_draw = draw,
            .program = program,
            .type = type,
            .offset = offset,
            .base = base,
            .width = width,
        };
    }
    indexed_group.counts[rt32_group_size] = count;
    indexed_group.total += count;
    rt32_group_size++;
    if (rt32_group_size == group_limit || last_attempt)
        rt32_finish_group_locked();
    return YES;
}
#endif

#ifdef RT32_METAL_GROUPS
// Metal owns color for this call. Keep the guest depth/stencil attachment
// coherent without rewriting the blended result or changing other draw masks.
static void update_guest_planes(GLenum mode, int count, GLenum type, unsigned offset, int base) {
    GLboolean mask[4];
    glGetBooleani_v(GL_COLOR_WRITEMASK, 0, mask);
    glColorMaski(0, GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    if (type == GL_NONE)
        glDrawArrays(mode, base, count);
    else
        glDrawElementsBaseVertex(mode, count, type, (const void *)(uintptr_t)offset, base);
    glColorMaski(0, mask[0], mask[1], mask[2], mask[3]);
}
#endif

int rt32_route_draw(unsigned frame, unsigned draw, unsigned mode, int count,
                    unsigned type, unsigned offset, int base) {
    static BOOL configured;
    static BOOL compare;
    static BOOL replace;
    static unsigned next;
    static unsigned replace_limit = 1;
    static unsigned attempt_frame;
    static unsigned attempts;
    static unsigned accepted;
    static unsigned fallback;
    static unsigned matched;
    static unsigned start = 1;
    static unsigned number;
    extern volatile int host_mfx_off;
    if (!configured) {
        configured = YES;
        configure_metrics();
        const char *route = getenv("RT32_METAL_PASS");
        if (!route)
            return RT32_GL_DRAW;
        pass_capture = !strcmp(route, "capture");
        compare = !strcmp(route, "compare");
        replace = !strcmp(route, "replace");
        if (replace) {
            unsigned limit = live_option("RT32_METAL_DRAWS", 1, 8);
            replace_limit = limit ? limit : 1;
#ifdef RT32_METAL_GROUPS
            group_limit = configured_group_limit(replace_limit);
#endif
        }
        if (pass_capture) {
            const char *spec = getenv("RT32_METAL_DRAW");
            if (!spec || !getenv("RT32_METAL_EXPORT") || sscanf(spec, "%u:%u", &start, &number) < 1 || !start) {
                fprintf(stderr, "[metal-pass] capture needs RT32_METAL_DRAW and RT32_METAL_EXPORT\n");
                pass_capture = NO;
            }
        } else if ((compare || replace) && (!live_enabled || live_wire)) {
            fprintf(stderr, "[metal-pass] use RT32_PRESENT=metal and a converted folder for RT32_METAL_LIVE\n");
            compare = NO;
            replace = NO;
        }
        if (pass_capture || compare || replace)
            fprintf(stderr, "[metal-pass] %s enabled for eligible indexed triangle lists\n", route);
    }
    if ((!pass_capture && !compare && !replace) || pass_captured || host_mfx_off || frame < start ||
        (replace && frame == attempt_frame && attempts >= replace_limit) ||
        frame < next || mode != GL_TRIANGLES || count < 3 || count > 393216 || count % 3 ||
        (pass_capture ? (number && draw != number) : (live_number && draw != live_number)))
        return RT32_GL_DRAW;

    if (replace && cpu_budget_us && stats.cpu_ns >= (uint64_t)cpu_budget_us * 1000) {
        stats.throttled++;
        return RT32_GL_DRAW;
    }
    @autoreleasepool {
        GLint program = 0;
        glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        if (!program)
            return RT32_GL_DRAW;
        if (pass_capture) {
            if (![pass_candidates containsObject:@(program)])
                return RT32_GL_DRAW;
        } else if (!pass_program_ready(program)) {
            stats.unknown++;
            return RT32_GL_DRAW;
        }
        matched++;
        if (!rt32_pass_eligible() || !pass_supported_inputs(program)) {
            stats.unsupported++;
            if (matched == 1 || matched % 2000 == 0)
                fprintf(stderr, "[metal-pass] frame %u draw %u: incompatible state or uniforms, keeping GL\n", frame, draw);
            return RT32_GL_DRAW;
        }
        if (pass_capture) {
            rt32_export_draw(frame, draw, mode, count, type, offset, base);
            return RT32_GL_DRAW;
        }

        // A failed attempt also consumes the budget. Never read every vertex buffer in a busy frame.
        if (compare) {
            next = frame + live_interval;
        } else {
            if (frame != attempt_frame) {
                attempt_frame = frame;
                attempts = 0;
            }
            attempts++;
        }
#ifdef RT32_METAL_GROUPS
        if (replace && group_limit) {
            if (enqueue_group(frame, draw, (GLuint)program, type, offset, base, (unsigned)count,
                              attempts == replace_limit))
                return RT32_DEFERRED_DRAW;
            // Keep the earlier draw ahead of a non-batchable immediate replacement.
            rt32_finish_group_locked();
        }
#endif
        uint64_t clock_start = begin_pass_clock();
        stats.submitted++;
        GLint previous = 0;
        glGetIntegerv(GL_COPY_READ_BUFFER, &previous);
        NSDictionary *packet = live_snapshot(program, count, type, offset, base);
        glBindBuffer(GL_COPY_READ_BUFFER, (GLuint)previous);
        int action = RT32_GL_DRAW;
        if (pass_packet_ready(packet))
            action = rt32_pass_bridge(packet, compare);
#ifdef RT32_METAL_GROUPS
        if (action == RT32_UPDATE_PLANES) {
            stats.assisted++;
            update_guest_planes(mode, count, type, offset, base);
            action = RT32_REPLACED_DRAW;
        }
#endif
        end_pass_clock(clock_start);
        if (action == RT32_REPLACED_DRAW)
            stats.replaced++;
        if (action == RT32_COMPARE_DRAW)
            stats.mirrored++;
        if (action == RT32_GL_DRAW) {
            stats.rejected++;
            fallback++;
            if (fallback == 1 || fallback % 120 == 0)
                fprintf(stderr, "[metal-pass] %u fallbacks, frame %u draw %u program %d\n", fallback, frame, draw, program);
        } else {
            accepted++;
            if (accepted == 1 || accepted % 120 == 0)
                fprintf(stderr, "[metal-pass] %s frame %u draw %u program %d (%u accepted, %u fallbacks)\n",
                        action == RT32_COMPARE_DRAW ? "mirrored" : "replaced", frame, draw, program, accepted, fallback);
        }
        return action;
    }
}
