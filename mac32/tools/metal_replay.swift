// Offline mac32 draw replay. No OpenGL context or game process is used by this executable.
import Foundation
import Metal
import CoreGraphics
import ImageIO
import simd

struct ReplayFailure: Error, CustomStringConvertible {
    let description: String
    init(_ message: String) { description = message }
}

struct Stream: Decodable {
    let location, type, components, normalized, integer: Int
    let data: Data
}

struct Block: Decodable {
    let name: String
    let data: Data
}

struct ImageRecord: Decodable {
    let file, encoding: String
    let width, height, levels: Int
    let swizzle: [Int]

    func channel(_ token: Int) throws -> MTLTextureSwizzle {
        switch token {
        case 0: return .zero
        case 1: return .one
        case 0x1903: return .red
        case 0x1904: return .green
        case 0x1905: return .blue
        case 0x1906: return .alpha
        default: throw ReplayFailure("Unsupported channel selector in \(file)")
        }
    }

    func uploadImage(_ device: MTLDevice, directory: URL, remaining: inout Int) throws -> MTLTexture {
        guard (1...8192).contains(width), (1...8192).contains(height), swizzle.count == 4,
              (1...14).contains(levels), max(width, height) >> (levels - 1) != 0,
              file.range(of: #"^image-[0-9]+\.bin$"#, options: .regularExpression) != nil else {
            throw ReplayFailure("Invalid image record")
        }
        let format: MTLPixelFormat
        switch encoding {
        case "rgba8": format = .rgba8Unorm
        case "srgb8": format = .rgba8Unorm_srgb
        case "rgba16f": format = .rgba16Float
        default: throw ReplayFailure("Unknown image encoding \(encoding)")
        }
        let pixelSize = format == .rgba16Float ? 8 : 4
        var expected = 0
        for level in 0..<levels {
            expected += max(1, width >> level) * max(1, height >> level) * pixelSize
        }
        let url = directory.appendingPathComponent(file)
        guard expected <= remaining, try url.resourceValues(forKeys: [.fileSizeKey]).fileSize == expected else {
            throw ReplayFailure("Wrong byte count or texture budget exceeded for \(file)")
        }
        let pixels = try Data(contentsOf: url, options: .mappedIfSafe)
        guard pixels.count == expected else { throw ReplayFailure("Incomplete image \(file)") }
        remaining -= expected
        let info = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: format, width: width,
                                                           height: height, mipmapped: levels > 1)
        info.mipmapLevelCount = levels
        info.storageMode = .shared
        info.usage = .shaderRead
        let channels = try swizzle.map(channel)
        info.swizzle = MTLTextureSwizzleChannels(red: channels[0], green: channels[1],
                                                blue: channels[2], alpha: channels[3])
        guard let texture = device.makeTexture(descriptor: info) else {
            throw ReplayFailure("Cannot allocate \(file)")
        }
        texture.label = file
        pixels.withUnsafeBytes { (bytes: UnsafeRawBufferPointer) in
            var start = 0
            for level in 0..<levels {
                let w = max(1, width >> level)
                let h = max(1, height >> level)
                let stride = w * pixelSize
                texture.replace(region: MTLRegionMake2D(0, 0, w, h), mipmapLevel: level,
                                withBytes: bytes.baseAddress!.advanced(by: start), bytesPerRow: stride)
                start += stride * h
            }
        }
        return texture
    }
}

struct SampleRecord: Decodable {
    let image: String
    let wrapS, wrapT, minFilter, magFilter: Int

    func address(_ token: Int) throws -> MTLSamplerAddressMode {
        switch token {
        case 0x2901: return .repeat
        case 0x812F: return .clampToEdge
        case 0x8370: return .mirrorRepeat
        default: throw ReplayFailure("Unsupported sampler wrap mode \(token)")
        }
    }

    func makeSampler(_ device: MTLDevice) throws -> MTLSamplerState {
        let info = MTLSamplerDescriptor()
        info.sAddressMode = try address(wrapS)
        info.tAddressMode = try address(wrapT)
        switch minFilter {
        case 0x2600, 0x2601: info.mipFilter = .notMipmapped
        case 0x2700, 0x2701: info.mipFilter = .nearest
        case 0x2702, 0x2703: info.mipFilter = .linear
        default: throw ReplayFailure("Unsupported sampler minification filter")
        }
        info.minFilter = (minFilter & 1) == 1 ? .linear : .nearest
        info.magFilter = magFilter == 0x2601 ? .linear : .nearest
        guard let sampler = device.makeSamplerState(descriptor: info) else {
            throw ReplayFailure("Could not create sampler for \(image)")
        }
        return sampler
    }
}

struct Material: Decodable {
    let images: [String: ImageRecord]
    let samples: [String: SampleRecord]
}

struct Draw: Decodable {
    let material: Material?
    let version, frame, draw, first, vertices: Int
    let link: String
    let streams: [Stream]
    let blocks: [Block]
    let indices: Data
    let viewport: [Int]

    func checkedIndices() throws -> [UInt32] {
        guard version == 1, (1...1_000_000).contains(vertices),
              !indices.isEmpty, indices.count <= 12_000_000, indices.count % 12 == 0,
              viewport.count == 4, streams.count <= 31 else {
            throw ReplayFailure("Invalid or unsupported draw record")
        }
        var values = [UInt32](repeating: 0, count: indices.count / 4)
        _ = values.withUnsafeMutableBytes { indices.copyBytes(to: $0) }
        guard values.allSatisfy({ $0 < UInt32(vertices) }) else {
            throw ReplayFailure("Index exceeds captured vertex range")
        }
        return values
    }
}

struct Bindings: Decodable {
    struct Attribute: Decodable {
        let name: String
        let location: Int
    }
    struct Resource: Decodable {
        let name: String
        let binding: Int
        let block_size: Int
    }
    struct TextureResource: Decodable {
        let type, name: String
        let binding: Int
        let array: [Int]?
    }
    struct Output: Decodable {
        let location: Int?
    }
    struct Stage: Decodable {
        let textures: [TextureResource]?
        let outputs: [Output]?
        let inputs: [Attribute]?
        let ubos: [Resource]?
    }
    let attributes: [Attribute]
    let metal_binding_model: String
    let vert: Stage
    let frag: Stage?
}

let diagnostic = """
#include <metal_stdlib>
using namespace metal;
struct Point { float3 xyz [[attribute(0)]]; };
vertex float4 object_vertex(Point v [[stage_in]], constant float4x4 &mvp [[buffer(0)]]) {
    return mvp * float4(v.xyz, 1.0);
}
fragment half4 debug_fragment(float4 p [[position]]) {
    float z = saturate(p.z);
    return half4(half(0.18 + 0.6 * (1.0 - z)), half(0.85 - 0.35 * z), 0.95h, 1.0h);
}
"""

// Convert packed GL attributes to explicit Metal vertex streams. No client pointers or GL names survive.
func vertexFormat(_ s: Stream) throws -> (MTLVertexFormat, Int) {
    let table: [MTLVertexFormat]
    let scalar: Int
    let norm = s.normalized != 0
    switch s.type {
    case 0x1406:
        scalar = 4
        table = [.float, .float2, .float3, .float4]
    case 0x140B:
        scalar = 2
        table = [.half, .half2, .half3, .half4]
    case 0x1401:
        scalar = 1
        table = norm ? [.ucharNormalized, .uchar2Normalized, .uchar3Normalized, .uchar4Normalized]
                     : [.uchar, .uchar2, .uchar3, .uchar4]
    case 0x1400:
        scalar = 1
        table = norm ? [.charNormalized, .char2Normalized, .char3Normalized, .char4Normalized]
                     : [.char, .char2, .char3, .char4]
    case 0x1402:
        scalar = 2
        table = norm ? [.shortNormalized, .short2Normalized, .short3Normalized, .short4Normalized]
                     : [.short, .short2, .short3, .short4]
    case 0x1403:
        scalar = 2
        table = norm ? [.ushortNormalized, .ushort2Normalized, .ushort3Normalized, .ushort4Normalized]
                     : [.ushort, .ushort2, .ushort3, .ushort4]
    case 0x1404 where s.integer != 0:
        scalar = 4
        table = [.int, .int2, .int3, .int4]
    case 0x1405 where s.integer != 0:
        scalar = 4
        table = [.uint, .uint2, .uint3, .uint4]
    default:
        throw ReplayFailure("Unsupported GL vertex type at location \(s.location)")
    }
    guard (1...4).contains(s.components) else { throw ReplayFailure("Invalid component count") }
    return (table[s.components - 1], scalar * s.components)
}

func upload(_ device: MTLDevice, _ data: Data) throws -> MTLBuffer {
    guard !data.isEmpty, let buffer = device.makeBuffer(length: data.count, options: .storageModeShared) else {
        throw ReplayFailure("Metal buffer allocation failed")
    }
    data.copyBytes(to: buffer.contents().assumingMemoryBound(to: UInt8.self), count: data.count)
    return buffer
}

final class Mesh {
    let device: MTLDevice
    let draw: Draw
    let indices: [UInt32]
    let descriptor = MTLVertexDescriptor()
    var buffers: [Int: MTLBuffer] = [:]
    var constants = Set<Int>()

    init(device: MTLDevice, draw: Draw) throws {
        self.device = device
        self.draw = draw
        indices = try draw.checkedIndices()
    }

    func attach(_ stream: Stream, location: Int) throws {
        let (format, width) = try vertexFormat(stream)
        let slot = 30 - location
        guard (0..<31).contains(location), buffers[slot] == nil,
              stream.data.count == width * draw.vertices else {
            throw ReplayFailure("Invalid or conflicting attribute \(location)")
        }
        // Apple GPUs require a stride aligned to four bytes, including byte and half channels.
        let stride = (width + 3) & ~3
        var data = stream.data
        if stride != width {
            data = Data(count: draw.vertices * stride)
            data.withUnsafeMutableBytes { (out: UnsafeMutableRawBufferPointer) in
                stream.data.withUnsafeBytes { (src: UnsafeRawBufferPointer) in
                    for i in 0..<draw.vertices {
                        out.baseAddress!.advanced(by: i * stride).copyMemory(
                            from: src.baseAddress!.advanced(by: i * width), byteCount: width)
                    }
                }
            }
        }
        descriptor.attributes[location].format = format
        descriptor.attributes[location].bufferIndex = slot
        descriptor.layouts[slot].stride = stride
        descriptor.layouts[slot].stepFunction = .perVertex
        buffers[slot] = try upload(device, data)
    }

    func objectSpace(position: Int, aspect: Float) throws {
        guard let stream = draw.streams.first(where: { $0.location == position }),
              stream.type == 0x1406, [3, 4].contains(stream.components) else {
            throw ReplayFailure("Choose a float3/float4 position stream. Available locations: \(draw.streams.map { $0.location })")
        }
        try attach(stream, location: 0)
        var floats = [Float](repeating: 0, count: stream.data.count / 4)
        _ = floats.withUnsafeMutableBytes { stream.data.copyBytes(to: $0) }
        var low = SIMD3<Float>(repeating: .greatestFiniteMagnitude)
        var high = -low
        for index in indices {
            let i = Int(index) * stream.components
            let p = SIMD3<Float>(floats[i], floats[i + 1], floats[i + 2])
            guard p.x.isFinite && p.y.isFinite && p.z.isFinite else { throw ReplayFailure("Invalid position") }
            low = simd_min(low, p)
            high = simd_max(high, p)
        }
        let center = (low + high) * 0.5
        let diagonal = simd_length(high - low)
        guard diagonal.isFinite, diagonal > 0 else { throw ReplayFailure("Degenerate geometry") }
        let scale = 1.8 * min(1, aspect) / diagonal
        let right = simd_normalize(SIMD3<Float>(1, 0, -1))
        let forward = simd_normalize(SIMD3<Float>(1, 1, 1))
        let up = simd_cross(forward, right)
        func row(_ axis: SIMD3<Float>, _ bias: Float) -> SIMD4<Float> {
            SIMD4<Float>(axis, bias - simd_dot(center, axis))
        }
        var transform = simd_float4x4(rows: [
            row(right * (scale / aspect), 0), row(up * scale, 0),
            row(forward * (0.9 / diagonal), 0.5), SIMD4<Float>(0, 0, 0, 1)
        ])
        buffers[0] = try upload(device, withUnsafeBytes(of: &transform) { Data($0) })
        constants.insert(0)
    }

    func translatedVertex(root: URL) throws -> MTLFunction {
        guard draw.link.range(of: #"^[0-9]+-[0-9]+$"#, options: .regularExpression) != nil else {
            throw ReplayFailure("Invalid program identifier")
        }
        let dir = root.appendingPathComponent(draw.link)
        let bindings = try JSONDecoder().decode(Bindings.self, from: Data(contentsOf: dir.appendingPathComponent("bindings.json")))
        guard bindings.metal_binding_model == "decoration" else { throw ReplayFailure("Reconvert this program with stage 2") }
        let source = try String(contentsOf: dir.appendingPathComponent("scene.vert.metal"), encoding: .utf8)
        if draw.first != 0 && source.contains("[[vertex_id]]") {
            throw ReplayFailure("Rebased vertex ID cannot reproduce this shader")
        }
        for input in bindings.vert.inputs ?? [] {
            guard let gl = bindings.attributes.first(where: { $0.name == input.name }),
                  let stream = draw.streams.first(where: { $0.location == gl.location }) else {
                throw ReplayFailure("No captured stream for \(input.name)")
            }
            try attach(stream, location: input.location)
        }
        for resource in bindings.vert.ubos ?? [] {
            guard (0..<31).contains(resource.binding), buffers[resource.binding] == nil,
                  let block = draw.blocks.first(where: { $0.name == resource.name }),
                  block.data.count >= resource.block_size else {
                throw ReplayFailure("Missing, short or conflicting block \(resource.name)")
            }
            buffers[resource.binding] = try upload(device, block.data)
            constants.insert(resource.binding)
        }
        let library = try device.makeLibrary(source: source, options: nil)
        guard let vertex = library.makeFunction(name: "scene_vert") else {
            throw ReplayFailure("Missing translated vertex entry point")
        }
        return vertex
    }
}

// Vertex and fragment arguments use separate Metal slot namespaces. Only the image storage is shared
// between two sampler uniforms pointing to the same GL texture.
final class FragmentPass {
    let shader: MTLFunction
    var constants: [Int: MTLBuffer] = [:]
    var textures: [Int: MTLTexture] = [:]
    var samplers: [Int: MTLSamplerState] = [:]

    init(mesh: Mesh, directory: URL, programs: URL) throws {
        guard let material = mesh.draw.material else {
            throw ReplayFailure("Capture a new draw with RT32_METAL_MATERIAL=1")
        }
        let dir = programs.appendingPathComponent(mesh.draw.link)
        let meta = try JSONDecoder().decode(Bindings.self, from: Data(contentsOf: dir.appendingPathComponent("bindings.json")))
        guard let fragment = meta.frag, let outputs = fragment.outputs,
              outputs.count == 1, outputs[0].location == 0 else {
            throw ReplayFailure("Material replay requires a single fragment color output at location zero")
        }
        let source = try String(contentsOf: dir.appendingPathComponent("scene.frag.metal"), encoding: .utf8)
        let library = try mesh.device.makeLibrary(source: source, options: nil)
        guard let entry = library.makeFunction(name: "scene_frag") else {
            throw ReplayFailure("Missing translated fragment entry point")
        }
        shader = entry
        for resource in fragment.ubos ?? [] {
            guard (0..<31).contains(resource.binding), constants[resource.binding] == nil,
                  let block = mesh.draw.blocks.first(where: { $0.name == resource.name }),
                  block.data.count >= resource.block_size else {
                throw ReplayFailure("Missing or conflicting fragment block \(resource.name)")
            }
            constants[resource.binding] = try upload(mesh.device, block.data)
        }
        var storage: [String: MTLTexture] = [:]
        var budget = 96 << 20
        for resource in fragment.textures ?? [] {
            let slot = resource.binding
            guard (0..<16).contains(slot), textures[slot] == nil, resource.type == "sampler2D",
                  resource.array == nil, let sample = material.samples[resource.name],
                  let image = material.images[sample.image] else {
                throw ReplayFailure("Unsupported, missing or conflicting sampler \(resource.name) at \(slot)")
            }
            if storage[sample.image] == nil {
                storage[sample.image] = try image.uploadImage(mesh.device, directory: directory, remaining: &budget)
            }
            textures[slot] = storage[sample.image]
            samplers[slot] = try sample.makeSampler(mesh.device)
        }
    }

    func validate(_ arguments: [MTLArgument]) throws {
        for arg in arguments where arg.isActive {
            guard arg.arrayLength == 1 else { throw ReplayFailure("Resource array \(arg.name) unsupported") }
            switch arg.type {
            case .buffer:
                guard let block = constants[arg.index], block.length >= arg.bufferDataSize else {
                    throw ReplayFailure("Missing or short fragment buffer \(arg.name)")
                }
            case .texture:
                guard arg.textureType == .type2D, textures[arg.index] != nil else {
                    throw ReplayFailure("Unbound fragment texture \(arg.name)")
                }
            case .sampler:
                guard samplers[arg.index] != nil else {
                    throw ReplayFailure("Unbound fragment sampler \(arg.name)")
                }
            default:
                throw ReplayFailure("Unsupported fragment resource \(arg.name)")
            }
        }
    }

    func bind(_ encoder: MTLRenderCommandEncoder) {
        for (index, buffer) in constants {
            encoder.setFragmentBuffer(buffer, offset: 0, index: index)
        }
        for (index, texture) in textures {
            encoder.setFragmentTexture(texture, index: index)
        }
        for (index, sampler) in samplers {
            encoder.setFragmentSamplerState(sampler, index: index)
        }
    }
}

func render(mesh: Mesh, width: Int, height: Int, programs: URL?, position: Int,
            wire: Bool, materialDirectory: URL?) throws -> MTLTexture {
    let device = mesh.device
    let library = try device.makeLibrary(source: diagnostic, options: nil)
    let pipeline = MTLRenderPipelineDescriptor()
    if let programs = programs {
        pipeline.vertexFunction = try mesh.translatedVertex(root: programs)
    } else {
        try mesh.objectSpace(position: position, aspect: Float(width) / Float(height))
        pipeline.vertexFunction = library.makeFunction(name: "object_vertex")
    }
    pipeline.vertexDescriptor = mesh.descriptor
    var fragment: FragmentPass?
    if let directory = materialDirectory, let programs = programs {
        let pass = try FragmentPass(mesh: mesh, directory: directory, programs: programs)
        fragment = pass
        pipeline.fragmentFunction = pass.shader
        // Preserve the clear alpha so ImageIO can display the RGB of an isolated draw without its background.
        pipeline.colorAttachments[0].writeMask = [.red, .green, .blue]
    } else {
        pipeline.fragmentFunction = library.makeFunction(name: "debug_fragment")
    }
    pipeline.colorAttachments[0].pixelFormat = .rgba8Unorm
    pipeline.depthAttachmentPixelFormat = .depth32Float
    var reflection: MTLRenderPipelineReflection?
    let state = try device.makeRenderPipelineState(descriptor: pipeline, options: .argumentInfo, reflection: &reflection)
    guard let arguments = reflection?.vertexArguments else { throw ReplayFailure("No Metal vertex reflection") }
    for argument in arguments where argument.isActive {
        guard argument.type == .buffer, let buffer = mesh.buffers[argument.index] else {
            throw ReplayFailure("Unbound vertex resource \(argument.name)")
        }
        if mesh.constants.contains(argument.index) && buffer.length < argument.bufferDataSize {
            throw ReplayFailure("Short uniform block \(argument.name)")
        }
    }

    if let fragment = fragment {
        guard let arguments = reflection?.fragmentArguments else {
            throw ReplayFailure("No Metal fragment reflection")
        }
        try fragment.validate(arguments)
    }

    let colorInfo = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .rgba8Unorm, width: width,
                                                            height: height, mipmapped: false)
    colorInfo.storageMode = .shared
    colorInfo.usage = .renderTarget
    let depthInfo = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .depth32Float, width: width,
                                                            height: height, mipmapped: false)
    depthInfo.storageMode = .private
    depthInfo.usage = .renderTarget
    let depthState = MTLDepthStencilDescriptor()
    depthState.depthCompareFunction = .lessEqual
    depthState.isDepthWriteEnabled = true
    guard let target = device.makeTexture(descriptor: colorInfo), let depth = device.makeTexture(descriptor: depthInfo),
          let depthTest = device.makeDepthStencilState(descriptor: depthState),
          let queue = device.makeCommandQueue(), let commands = queue.makeCommandBuffer() else {
        throw ReplayFailure("Could not allocate replay targets")
    }
    let indices = try upload(device, mesh.draw.indices)
    let pass = MTLRenderPassDescriptor()
    pass.colorAttachments[0].texture = target
    pass.colorAttachments[0].loadAction = .clear
    pass.colorAttachments[0].storeAction = .store
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0.018, 0.032, 0.055, 1)
    pass.depthAttachment.texture = depth
    pass.depthAttachment.loadAction = .clear
    pass.depthAttachment.clearDepth = 1
    pass.depthAttachment.storeAction = .dontCare
    guard let encoder = commands.makeRenderCommandEncoder(descriptor: pass) else {
        throw ReplayFailure("Could not encode the captured draw")
    }
    encoder.setRenderPipelineState(state)
    encoder.setDepthStencilState(depthTest)
    encoder.setCullMode(.none)
    encoder.setTriangleFillMode(wire ? .lines : .fill)
    for (slot, buffer) in mesh.buffers {
        encoder.setVertexBuffer(buffer, offset: 0, index: slot)
    }
    fragment?.bind(encoder)
    encoder.drawIndexedPrimitives(type: .triangle, indexCount: mesh.indices.count, indexType: .uint32,
                                  indexBuffer: indices, indexBufferOffset: 0)
    encoder.endEncoding()
    commands.commit()
    commands.waitUntilCompleted()
    if let error = commands.error { throw error }
    guard commands.status == .completed else { throw ReplayFailure("Metal replay did not complete") }
    return target
}

func savePNG(_ texture: MTLTexture, output: URL) throws {
    let width = texture.width
    let height = texture.height
    let stride = width * 4
    var rgba = Data(count: height * stride)
    rgba.withUnsafeMutableBytes { (bytes: UnsafeMutableRawBufferPointer) in
        texture.getBytes(bytes.baseAddress!, bytesPerRow: stride,
                         from: MTLRegionMake2D(0, 0, width, height), mipmapLevel: 0)
    }
    let flags = CGBitmapInfo(rawValue: CGImageAlphaInfo.premultipliedLast.rawValue)
    guard let provider = CGDataProvider(data: rgba as CFData),
          let space = CGColorSpace(name: CGColorSpace.sRGB),
          let image = CGImage(width: width, height: height, bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: stride,
                              space: space, bitmapInfo: flags, provider: provider, decode: nil,
                              shouldInterpolate: false, intent: .defaultIntent),
          let sink = CGImageDestinationCreateWithURL(output as CFURL, "public.png" as CFString, 1, nil) else {
        throw ReplayFailure("Cannot create PNG destination")
    }
    CGImageDestinationAddImage(sink, image, nil)
    guard CGImageDestinationFinalize(sink) else { throw ReplayFailure("PNG write failed") }
}

func replay() throws {
    var args = Array(CommandLine.arguments.dropFirst())
    let wire = args.last == "--wire"
    if wire { args.removeLast() }
    guard args.count == 2 || args.count == 4 else {
        throw ReplayFailure("usage: metal_replay.swift geometry.rt32 output.png [--position N | --programs DIR | --material DIR] [--wire]")
    }
    let capture = URL(fileURLWithPath: args[0])
    let draw = try JSONDecoder().decode(Draw.self, from: Data(contentsOf: capture))
    let output = URL(fileURLWithPath: args[1])
    guard output.pathExtension.lowercased() == "png", !FileManager.default.fileExists(atPath: output.path) else {
        throw ReplayFailure("Choose a new PNG path")
    }
    var programs: URL?
    var materialDirectory: URL?
    var position = 0
    if args.count == 4 {
        if args[2] == "--material" {
            materialDirectory = capture.deletingLastPathComponent()
            programs = URL(fileURLWithPath: args[3])
        } else if args[2] == "--programs" {
            programs = URL(fileURLWithPath: args[3])
        } else if args[2] == "--position", let value = Int(args[3]) {
            position = value
        } else {
            throw ReplayFailure("Expected --position N, --programs DIR or --material DIR")
        }
    } else if let stream = draw.streams.filter({ $0.type == 0x1406 && [3, 4].contains($0.components) })
                                       .min(by: { $0.location < $1.location }) {
        position = stream.location
    }
    guard let device = MTLCreateSystemDefaultDevice() else { throw ReplayFailure("Metal device unavailable") }
    let mesh = try Mesh(device: device, draw: draw)
    let width = draw.viewport[2]
    let height = draw.viewport[3]
    guard (1...8192).contains(width), (1...8192).contains(height), width * height <= 16_777_216 else {
        throw ReplayFailure("Unsupported viewport")
    }
    let texture = try render(mesh: mesh, width: width, height: height, programs: programs,
                             position: position, wire: wire, materialDirectory: materialDirectory)
    try savePNG(texture, output: output)
    print("Frame \(draw.frame), draw \(draw.draw), program \(draw.link), \(mesh.indices.count / 3) triangles")
}

do {
    try replay()
} catch {
    FileHandle.standardError.write(Data("metal-replay: \(error)\n".utf8))
    exit(1)
}
