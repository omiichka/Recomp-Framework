#define GL_SILENCE_DEPRECATION
#import <Foundation/Foundation.h>
#import <OpenGL/gl3.h>
#import "metal_present.h"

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

void rt32_export_program(unsigned int program, const char *directory) {
    @autoreleasepool {
        static unsigned sequence;
        [program_files removeObjectForKey:@(program)];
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
    }
}

// A one-draw snapshot. Never bind a guest buffer as GL_ARRAY_BUFFER or GL_ELEMENT_ARRAY_BUFFER here.
// The copy target lets us leave the game's VAO and uniform binding points alone.
static NSData *buffer_slice(GLuint buffer, uint64_t start, uint64_t length) {
    if (!buffer || !length || length > (32u << 20))
        return nil;
    glBindBuffer(GL_COPY_READ_BUFFER, buffer);
    GLint64 bytes = 0;
    GLint mapped = 0;
    glGetBufferParameteri64v(GL_COPY_READ_BUFFER, GL_BUFFER_SIZE, &bytes);
    glGetBufferParameteriv(GL_COPY_READ_BUFFER, GL_BUFFER_MAPPED, &mapped);
    if (mapped || bytes <= 0 || start >= (uint64_t)bytes || length > (uint64_t)bytes - start)
        return nil;
    NSMutableData *copy = [NSMutableData dataWithLength:(NSUInteger)length];
    glGetBufferSubData(GL_COPY_READ_BUFFER, (GLintptr)start, (GLsizeiptr)length, copy.mutableBytes);
    return copy;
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
    for (int i = 0; i < count; i++)
        indices[i] -= low;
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

static NSDictionary *vertex_stream(GLuint index, GLuint first, GLuint vertices, NSUInteger *budget) {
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
    NSData *source = buffer_slice(buffer, offset + skip, bytes);
    if (!source)
        return nil;
    NSMutableData *packed = [NSMutableData dataWithLength:(NSUInteger)width * vertices];
    for (GLuint i = 0; i < vertices; i++)
        memcpy((uint8_t *)packed.mutableBytes + i * width, (const uint8_t *)source.bytes + (size_t)i * stride, width);
    *budget -= packed.length;
    return @{@"location": @(index), @"type": @(type), @"components": @(size),
             @"normalized": @(vertex_parameter(index, GL_VERTEX_ATTRIB_ARRAY_NORMALIZED)),
             @"integer": @(vertex_parameter(index, GL_VERTEX_ATTRIB_ARRAY_INTEGER)),
             @"data": [packed base64EncodedStringWithOptions:0]};
}

static NSArray *uniform_blocks(GLuint program) {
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
                                @"block": @(i), @"data": [bytes base64EncodedStringWithOptions:0]}];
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
        NSDictionary *stream = vertex_stream(i, first, vertices, &budget);
        if (stream)
            [streams addObject:stream];
    }
    if (!streams.count)
        return nil;
    GLint viewport[4];
    glGetIntegerv(GL_VIEWPORT, viewport);
    return @{@"version": @1, @"link": program_files[@(program)], @"first": @(first),
             @"vertices": @(vertices), @"indices": [indices base64EncodedStringWithOptions:0],
             @"streams": streams, @"blocks": uniform_blocks(program),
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

static NSDictionary *capture_image(GLint texture, NSUInteger *remaining) {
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
        NSUInteger bytes = (NSUInteger)w * h * (wide ? 8 : 4);
        if (bytes > *remaining - pixels.length)
            return nil;
        NSUInteger start = pixels.length;
        [pixels increaseLengthBy:bytes];
        glGetTexImage(GL_TEXTURE_2D, level, GL_RGBA, wide ? GL_HALF_FLOAT : GL_UNSIGNED_BYTE,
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
    if (![pixels writeToFile:[session stringByAppendingPathComponent:file] options:NSDataWritingAtomic error:&error]) {
        NSLog(@"[metal] cannot save image: %@", error);
        return nil;
    }
    *remaining -= pixels.length;
    return @{@"file": file, @"width": @(width), @"height": @(height), @"levels": @(levels), @"encoding": encoding,
             @"swizzle": @[@(swizzle[0]), @(swizzle[1]), @(swizzle[2]), @(swizzle[3])]};
}

static NSDictionary *capture_material(GLuint program) {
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

    NSUInteger remaining = 96u << 20;
    NSMutableDictionary *images = [NSMutableDictionary dictionary];
    NSMutableDictionary *samples = [NSMutableDictionary dictionary];
    for (NSDictionary *uniform in program_inputs(program, NO)) {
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
                NSDictionary *image = capture_image(texture, &remaining);
                if (image)
                    images[key] = image;
            }
        }
        if (!images[key])
            continue;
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
    if (finished || frame != selected_frame || (selected_draw && draw != selected_draw) ||
        mode != GL_TRIANGLES || (!selected_draw && count < 96))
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
        if (material && !strcmp(material, "1"))
            record[@"material"] = capture_material(program);
        NSError *error = nil;
        NSData *json = [NSJSONSerialization dataWithJSONObject:record options:0 error:&error];
        NSString *file = [session stringByAppendingPathComponent:@"geometry.rt32"];
        if (![json writeToFile:file options:NSDataWritingAtomic error:&error])
            NSLog(@"[metal] cannot save draw: %@", error);
        else
            fprintf(stderr, "[metal] frame %u draw %u: %s\n", frame, draw, file.fileSystemRepresentation);
    }
}
