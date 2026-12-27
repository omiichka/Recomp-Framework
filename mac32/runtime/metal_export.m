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

void rt32_export_program(unsigned int program, const char *directory) {
    @autoreleasepool {
        static unsigned sequence;
        static NSString *session;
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
        }
    }
}
