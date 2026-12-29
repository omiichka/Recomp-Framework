// One scaler belongs to the presenter's serial command queue. It never uses
// the legacy MetalFX path's ring, layer or GL context.
API_AVAILABLE(macos(13.0))
@interface RT32Spatial : NSObject
- (id<MTLTexture>)scale:(id<MTLTexture>)source
                  width:(NSUInteger)width
                 height:(NSUInteger)height
                 target:(id<MTLTexture>)target
               commands:(id<MTLCommandBuffer>)commands;
@end

@implementation RT32Spatial {
    id<MTLFXSpatialScaler> _scaler;
    id<MTLTexture> _output;
    id<MTLTexture> _input;
    NSUInteger _width, _height, _outWidth, _outHeight;
}

- (void)resize:(id<MTLTexture>)source width:(NSUInteger)width height:(NSUInteger)height {
    _scaler = nil;
    _input = nil;
    _output = nil;
    _width = source.width;
    _height = source.height;
    _outWidth = width;
    _outHeight = height;
    if (![MTLFXSpatialScalerDescriptor supportsDevice:source.device])
        return;
    MTLFXSpatialScalerDescriptor *desc = [MTLFXSpatialScalerDescriptor new];
    desc.inputWidth = _width;
    desc.inputHeight = _height;
    desc.outputWidth = width;
    desc.outputHeight = height;
    desc.colorTextureFormat = source.pixelFormat;
    desc.outputTextureFormat = source.pixelFormat;
    desc.colorProcessingMode = MTLFXSpatialScalerColorProcessingModePerceptual;
    id<MTLFXSpatialScaler> scaler = [desc newSpatialScalerWithDevice:source.device];
    if (!scaler)
        return;
    _scaler = scaler;
}

- (id<MTLTexture>)scale:(id<MTLTexture>)source
                  width:(NSUInteger)width
                 height:(NSUInteger)height
                 target:(id<MTLTexture>)target
               commands:(id<MTLCommandBuffer>)commands {
    if (source.width >= width || source.height >= height || source.pixelFormat != MTLPixelFormatBGRA8Unorm)
        return nil;
    if (_width != source.width || _height != source.height || _outWidth != width || _outHeight != height)
        [self resize:source width:width height:height];
    if (!_scaler)
        return nil;
    if ((_scaler.colorTextureUsage & source.usage) != _scaler.colorTextureUsage) {
        if (!_input) {
            MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:source.pixelFormat
                                                                                          width:_width
                                                                                         height:_height
                                                                                      mipmapped:NO];
            desc.storageMode = MTLStorageModePrivate;
            desc.usage = _scaler.colorTextureUsage | MTLTextureUsageShaderRead;
            _input = [source.device newTextureWithDescriptor:desc];
        }
        if (!_input)
            return nil;
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        if (!blit)
            return nil;
        [blit copyFromTexture:source toTexture:_input];
        [blit endEncoding];
        source = _input;
    }
    _scaler.colorTexture = source;
    // A compatible full-size drawable can receive the exact same MetalFX
    // output directly. Never retain a drawable in the reusable scaler.
    MTLTextureUsage required = _scaler.outputTextureUsage;
    BOOL direct = target && !target.framebufferOnly && target.storageMode == MTLStorageModePrivate &&
                  target.textureType == MTLTextureType2D && target.sampleCount == 1 &&
                  target.width == width && target.height == height &&
                  target.pixelFormat == source.pixelFormat && (target.usage & required) == required;
    // A direct frame needs no intermediate texture at display resolution.
    if (!direct && !_output) {
        MTLTextureDescriptor *image = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:source.pixelFormat
                                                                                       width:width height:height mipmapped:NO];
        image.usage = required | MTLTextureUsageShaderRead;
        image.storageMode = MTLStorageModePrivate;
        _output = [source.device newTextureWithDescriptor:image];
        if (!_output)
            return nil;
    }
    id<MTLTexture> output = direct ? target : _output;
    _scaler.outputTexture = output;
    [_scaler encodeToCommandBuffer:commands];
    if (direct)
        _scaler.outputTexture = _output;
    return output;
}
@end
