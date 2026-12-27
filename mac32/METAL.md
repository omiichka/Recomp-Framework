# mac32 Metal presentation and scene shader capture

This experimental path runs in mac32 ports that already opt into MetalFX. Leave
`RT32_PRESENT` unset to retain the port's usual output. Set `RT32_PRESENT=metal`
at process launch to use a Metal render pipeline for the final full-frame color
blit. The HUD identifies this path as **GL + Metal** and reports the image size
inside the letterbox. F9 switches to the plain OpenGL stretch and back.

The game still draws the scene in OpenGL. The bridge copies the final framebuffer
into one of three IOSurfaces. A Metal triangle handles orientation, sampling,
position and borders. This mode uses linear sampling when scaling instead of
MetalFX. It explicitly waits for OpenGL writes to finish and waits for Metal
before reusing a surface. This can cost frame time. Failure to create the pipeline
or input surfaces returns control to the existing presentation path.

## Prepare scene shaders

Set `RT32_METAL_EXPORT` to an absolute directory outside the repository before
launch. This is independent of the presentation switch. The game writes a new
session directory with a JSON file for each linked program. Captures contain
game shader code. Keep them private and outside version control. Disable capture
for normal play because the export adds synchronous work to program linking.

From the framework root, the optional offline converter takes one session and
a new output directory. It requires Python 3.9+, glslang and SPIRV-Cross.

```sh
python3 mac32/tools/metal_programs.py /path/to/session /path/to/new-output
```

Each supported pair yields GLSL inputs, SPIR-V, MSL sources, GL link-time metadata
and SPIR-V reflection. The converter raises older desktop version declarations
to 330 for glslang. Legacy features, driver extensions and non-paired stages can
fail. See report.json for per-program errors. Partial success returns exit code 1.

Generated shaders are candidates for the next step. They are not loaded by the
presenter. Runtime uniform values, texture units, buffer layouts, vertex streams,
render targets and depth/blend state must be mapped at draw time. The GL and
SPIR-V locations in bindings.json are separate namespaces. The vertex conversion
maps clip depth to Metal. Viewport orientation still needs a decision per target.

## Stage 2 · Replay a single mesh on Apple Silicon

Set RT32_METAL_EXPORT to a private absolute folder outside the repo and
RT32_METAL_DRAW=3600 for the first supported indexed draw with at least
96 indices in frame 3600. To select a specific draw, set RT32_METAL_DRAW=3600:125.
Frame and draw numbers start at 1. Capture also works with the usual presenter.
Disable both variables for normal play. Buffer readbacks stall the GL thread.

The log prints the path to geometry.rt32 on success. A frame without an eligible
draw produces no geometry. Only non-instanced glDrawElementsBaseVertex triangle
lists with buffer-backed indices and no primitive restart are supported. The
snapshot stores rebased indices, individual vertex streams and uniform blocks.
Packed bitfield attributes and client arrays are skipped.

Run from the framework root with your own local session. Use a new output path
for each invocation. Keep captures and generated files private.

```sh
session="/path/to/session"
xcrun swift mac32/tools/metal_replay.swift "$session/geometry.rt32" "$session/mesh.png" --wire
python3 mac32/tools/metal_programs.py "$session" "$session/msl" --draw-only
xcrun swift mac32/tools/metal_replay.swift "$session/geometry.rt32" "$session/vertex.png" --programs "$session/msl"
```

The first command fits the mesh to an orthographic camera using the lowest
float3/float4 attribute. Insert --position 3 before --wire to pick another
location. Omit --wire to fill triangles. The converter keeps SPIR-V resource
bindings for the third command, which runs the translated vertex shader.
The shader must use compatible named streams and uniform blocks with unique
bindings. Vertex textures and loose uniforms are unsupported. Both modes use
a diagnostic fragment shader, no face culling, less-equal depth testing and
a fresh target of the original viewport size. Materials and blend state are
not replayed. The game still renders its scene in OpenGL.

## Stage 3 · Replay a textured material

For a fresh capture, set RT32_METAL_MATERIAL=1 alongside RT32_METAL_EXPORT
and RT32_METAL_DRAW. It is independent of the on-screen Metal presenter.
One example for the app installed in Applications follows. The settings only
affect this process. Replace 3600 with a frame in gameplay.

```sh
RT32_METAL_EXPORT="$HOME/Library/Caches/RT32Metal" RT32_METAL_DRAW=3600 \
RT32_METAL_MATERIAL=1 "/Applications/BioShock Infinite.app/Contents/MacOS/BioShock3"
```

The variables require an app built from the updated source. The draw log gives
the path to geometry.rt32. Keep its JSON and image-*.bin files together. From
the framework root, substitute the actual session directory below. If you have
already converted this draw with the stage 2 converter, reuse its msl folder
and skip the Python command.

```sh
session="/path/to/session"
python3 mac32/tools/metal_programs.py "$session" "$session/msl" --draw-only
xcrun swift mac32/tools/metal_replay.swift "$session/geometry.rt32" "$session/material.png" --material "$session/msl"
```

This mode uses both translated stages and captures individual sampler2D uniforms
by name. The draw's GL unit identifies the source image, while the SPIR-V
decoration selects the Metal argument slot. Textures sharing one GL name use
one local image with separate sampling states. Only the selected draw is read
back. The image budget is 96 MiB of decoded data. GL readback can pause the game.

Supported inputs include normalized RGBA8, sRGB and RGBA16F conversions, available
mip levels, swizzles, repeat, mirrored repeat, edge clamping and standard min/mag
filtering. Output is an opaque RGB preview in a single RGBA8 attachment. Input
rows preserve GL texture coordinate indexing. This preview does not reproduce
the surrounding framebuffer, post-processing, blend history or the game's depth
state. It excludes cube maps, multisampling, shadow samplers, sampler arrays,
integer textures, vertex textures, custom LOD/anisotropy, loose numeric uniforms
and multiple render targets. Missing captured resources can prevent material
replay. Geometry-only replay remains available with the same capture.

## Stage 4 · Live indexed preview

This experimental mode mirrors a single eligible draw into a small Metal
target in the lower-right corner of the current image. The original OpenGL
scene still runs. Metal renders the inset and composites it on the presenter's
command buffer. No separate replay process, shader converter or disk capture
is needed for wireframe mode.

Use an executable built with stage 4. From the game project root, a bundled
build can be launched as follows. Adjust the executable path to your copy.

```sh
RT32_PRESENT=metal RT32_METAL_LIVE=mesh RT32_HUD=1 \
  "build/BioShockInfiniteRecomp.app/Contents/MacOS/BioShock3"
```

The presenter must be enabled. F9 switches back to the original GL stretch.
Leave both variables unset for the usual presentation path. In gameplay,
look for a cyan wireframe in the lower right. The log prefix is [metal-live].
Frames without a compatible draw, including video playback, may have no inset.

| Variable | Default | Meaning |
| --- | --- | --- |
| RT32_METAL_LIVE | unset | mesh or the absolute path to one converted program folder |
| RT32_METAL_INTERVAL | 15 | Minimum gap between readbacks in frames, range 1 to 600 |
| RT32_METAL_INDEX | 0 | Specific one-based draw within a frame, or zero to select automatically |
| RT32_METAL_POSITION | 0 | GL location of a float3 or float4 position stream in mesh mode |

The position stream is interpreted in object space and fitted to the inset.
Select a different position location if the mesh is distorted. Automatic mesh
selection skips draws smaller than 96 indices. The inset expires after one
interval without a replacement. A low interval can cause significant stalls
because bound GL buffers must be read back. This is a diagnostic mode.

### Matching a translated material

Use your own stage 3 or newer session. Run the **stage 4** converter from the
framework root with a new output directory. It now stores the two original
shader strings next to the generated MSL. A previously exported session can
be reused without launching the game to capture the same program again.

```sh
session="/absolute/path/to/session"
python3 mac32/tools/metal_programs.py "$session" "$session/live-msl" --draw-only
```

Set RT32_METAL_LIVE to the absolute path of the numbered program directory
**inside** live-msl containing bindings.json, linked.vert, linked.frag and
both .metal files. Keep RT32_PRESENT=metal. Use only a trusted local conversion.
The loader matches the exact two shader sources on each successful GL link.
A new GL program ID or an unrelated draw number cannot select the wrong pair.

When a matching draw appears, live mode reads its current streams, blocks,
images and samplers in memory. It does not use textures from a previous run.
The preview uses a cleared private color and depth target, less-equal depth,
no culling and no blending. Its longest side is 512 pixels. It supports the
stage 3 single-output material subset with 4-byte aligned packed strides,
up to 131072 vertices, 393216 indices, 8 MiB of packed streams and 16 MiB of
decoded 2D textures. It skips missing resources and unsupported layouts.
It cannot reproduce the original scene's visibility, lighting history, or
dependencies on previously rendered targets with full fidelity.

The active shader pair is compiled once per device. Up to 32 successful or
rejected vertex layouts are cached for that pair. The cache is process-local.
No shader compilation is performed by the ordinary GL path for this preview.
