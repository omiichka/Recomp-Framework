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

## Stage 5 · Experimental color pass inside the scene

RT32_METAL_PASS is off by default. It takes precedence over the preview inset.
The three modes below act on glDrawElementsBaseVertex only. An unsupported
draw stays in GL. F9 suspends routing and requests the ordinary GL stretch.
Use a binary built after updating the framework, including the regenerated
GL shim. Keep the public repo free of game captures and generated shaders.

### 1. Find a candidate

Set these variables for one run of the updated game executable. The example
starts looking at frame 3600 and stops after saving the first candidate that
passes the state and source filters. A specific draw number can be requested
with RT32_METAL_DRAW=3600:125. Selection continues on later frames if needed.

```sh
RT32_METAL_PASS=capture RT32_METAL_DRAW=3600 \
RT32_METAL_EXPORT="$HOME/Library/Caches/RT32Metal" "$GAME"
```

Set GAME to the absolute path of the updated executable before using these
examples. In the log, find the [metal] line ending in geometry.rt32. If no
candidate matches, there will be no geometry file. Capture leaves all draws
in GL and includes material data. Eligibility cannot guarantee translation.

From the framework root, use the directory containing geometry.rt32 and
an unused output folder. The converter requires glslang and SPIRV-Cross.

```sh
session="/path/to/session"
python3 mac32/tools/metal_programs.py "$session" "$session/pass-msl" --draw-only
```

### 2. Compare the same draw

Use the numbered directory printed by the converter. A stage 4 conversion
containing linked.vert and linked.frag can also be used. Only load trusted
local files. There is no need to set RT32_METAL_EXPORT again.

```sh
program="/absolute/path/to/pass-msl/000001-123"
RT32_PRESENT=metal RT32_METAL_LIVE="$program" RT32_METAL_PASS=compare "$GAME"
```

The runtime mirrors one eligible draw every 15 frames at most. It copies
the current GL viewport into a shared BGRA8 IOSurface, draws into that
surface with Metal, then lets the original GL draw execute as usual.
The [metal-pass] log reports how many pixels changed relative to the input
or differ between outputs, how many differ by more than two channel values,
and the worst absolute RGBA deviation. An empty draw with zero affected pixels
provides no evidence of agreement. A comparison does not enable replacement.

### 3. Replace one eligible draw per frame

```sh
RT32_PRESENT=metal RT32_METAL_LIVE="$program" RT32_METAL_PASS=replace "$GAME"
```

Only this mode can skip the original draw. It requires the exact linked shader
pair. The original GL framebuffer receives the Metal output by a second blit
after the Metal command buffer completes. A rejected candidate keeps the GL
draw. Look for [metal-pass] replaced in the log. The renderer does not detect
visual mismatches automatically. Remove RT32_METAL_PASS and RT32_METAL_LIVE
to return to ordinary Metal presentation, or unset RT32_PRESENT as well to
restore the original path.

### Optional draw budget and Metal input cache

By default, replace mode tries one eligible draw per frame. Set
RT32_METAL_DRAWS to an integer from 1 to 8 to change that budget. A failed
snapshot or bridge call also spends one attempt. The original shader and
state checks still apply to every draw. Each replacement finishes before
the next GL command. Capture and compare retain their previous cadence.
A specific draw selector still restricts which draws can be replaced.

RT32_METAL_CACHE_MB enables reuse of live Metal buffers, 2D textures and
samplers. Set it to 1 through 256 MiB. Zero, unset or out-of-range values
disable caching. Start with a small draw budget and a 32 MiB cache.

```sh
RT32_PRESENT=metal RT32_METAL_LIVE="$program" RT32_METAL_PASS=replace \
  RT32_METAL_DRAWS=2 RT32_METAL_CACHE_MB=32 "$GAME"
```

The cache holds at most 128 entries and evicts the least recently used
inputs first. It charges CPU snapshots and Metal buffer and texture
allocations against the byte limit. Samplers and bookkeeping are bounded
by entry count. In-flight resources can outlive eviction. Every 256
lookups, [metal-cache] reports cumulative hits, misses and evictions.

A hit requires the same layout and complete input bytes. Render targets
are never cached here. GL readback and synchronization still happen.
Changing inputs can make caching more expensive, and raising the draw
budget can increase stalls. To restore the defaults unset both variables.

### Grouped indexed draws and a private color target

Build the mac32 game with METAL_GROUPS=1 to compile in these features.
Use a fresh BUILD directory when changing this switch. Both options
below default to off, including in an enabled build. Existing capture
and preview paths do not queue guest draws.

```sh
RT32_PRESENT=metal RT32_METAL_LIVE="$program" RT32_METAL_PASS=replace \
  RT32_METAL_DRAWS=4 RT32_METAL_BATCH=4 "$GAME"
```

RT32_METAL_BATCH accepts 2 through 8 in replace mode. RT32_METAL_DRAWS
still limits individual attempts per frame, including failed attempts.
A specific RT32_METAL_INDEX, GL sample queries requested at startup,
GL tracing, GL checking or the R11 clamp override disable grouping.

Only adjacent glDrawElementsBaseVertex triangle lists on the same render
thread can share a pass. They need a buffer-backed contiguous index range,
an identical index type and base vertex, the same program and no intervening
state change. The combined range is limited to 393216 indices and the live
snapshot limits. Uses of vertex ID and transform feedback varyings stay
on the immediate path. Keep guest GL work on one context and one render
thread. A new GL shim that changes state or observes rendering must call
gl_trace first or explicitly call rt32_flush_group before touching GL.

A run ends on a barrier, a rejected draw, a discontinuity, the attempt
limit or presentation. Nothing holds the context lock across guest code.
One snapshot covers the whole run. Interleaved attributes can reuse the
most recent source window within that snapshot. There is no assumption
that a GL buffer retains the same contents between runs. Separate indexed
commands share the Metal encoder and one GL to Metal round trip. If the
bridge rejects the run, GL replays each original range in order.

The [metal-group] counters include singletons in groups. The batched draw counter
includes only successful members of runs of two or more. The replay counter counts
individual draws returned to GL. These counters are separate from the
immediate [metal-pass] path.

Set RT32_METAL_PRIVATE=1 independently in compare or replace mode to draw
into one reusable private Metal color texture. Two GPU blits in the same
command buffer import the original image and export the result through
the shared IOSurface. This preserves uncovered pixels. The extra copies
can cost more than direct rendering into the surface. The shared bridge
still waits on GL and Metal once per run. It does not own the guest FBO.


### Limits

The supported subset is a single linear 8-bit RGBA color attachment at slot
zero, one sample, a zero-origin viewport, a full color mask and triangle lists
with buffer-backed indices. No depth or stencil testing, blending, culling,
partial scissor, active sample queries, or extra render targets. Uniform blocks
and compatible 2D textures are subject to the live preview limits. Some shader
built-ins, samplers and shader translations remain unsupported. The checks
are conservative and do not establish pixel equivalence. Comparison samples
the viewport and is intended for targets at least as large as that viewport.

The prototype blocks on both GL and Metal and reads resources back from GL.
Use it to isolate rendering correctness. It is not a performance optimization.

## Extended single-target passes

Build with METAL_GROUPS=1 in a fresh build directory. RT32_METAL_STATE=1
opts captured, compared and replaced passes into additional raster state.
Start with compare. The extended path supports separate RGB and alpha
blend factors and equations, channel masks, winding and face culling, and
rectangular clipping. Read-only depth or eight-bit stencil can be imported
into a private attachment. These imports synchronously read the viewport.
Keep the viewport inside the attachments. Writes to either plane stay in
GL, as do nonstandard depth ranges, extra render targets and multisampling.
Depth conversion to float can affect equality at a boundary.

For live 2D inputs, this mode preserves R and RG channels in 8-bit unorm,
half or float and keeps RGBA32F at full precision. It checks mip coverage,
honors LOD clamps and rejects LOD bias and unsupported float filtering.
The offline geometry format is unchanged.

Pass --compact to metal_programs.py to pack simple sampler and uniform
block bindings into separate low slot ranges before producing MSL and
reflection. This is optional. Reconvert the pair together, as metadata
from an earlier translation may have different slot numbers.

## Multiple materials and additional draw calls

With extended state enabled, RT32_METAL_LIVE can point to the absolute
output directory of metal_programs.py. A single program folder still
works. The runtime reads up to 128 distinct linked pairs, sorted by
directory name, matches both original shader strings and caches functions
and pipelines by pair. Only use locally generated, trusted material folders.
MSL compiles on first use. A failed pair leaves other programs available.

Triangle lists in glDrawArrays and both glDrawRangeElements variants now
participate in compare or replace. Array inputs are rebased with identity
indices. Vertex-stage 2D textures, scalar float attributes and short packed
attributes are supported. These cover some scene, postprocess and UI
draws. No game-specific shader or UI assets are included. Programs needing
multiple color outputs, shadow comparison sampling, instancing, unsupported
built-ins or loose numeric uniforms still require GL.

## Metal presentation and scaling

With METAL_GROUPS=1 and RT32_PRESENT=metal, set RT32_METAL_FX=1 for
spatial MetalFX on macOS 13 or later. This scales the viewport before
compositing the optional preview. It preserves presentation flips and
letterboxing. Non-upscales, unsupported devices and RT32_NO_METALFX use
the regular presenter. The HUD adds MetalFX only when encoded.

RT32_METAL_PRIVATE=1 RT32_METAL_DIRECT=1 lets the presenter take ownership
of a finished private color texture in replace mode. This avoids the final
GL copy and wait only when the same context immediately presents the same
color attachment and exact zero-origin extent. A scissor, intervening GL
work or another source returns to the IOSurface ring. Only read selection
and framebuffer binds can intervene. Metal source in the HUD identifies
a direct handoff. The guest FBO is still kept current for subsequent GL
reads. No switch removes the GL context or the guest's earlier passes.

## Guarded replacement and frame diagnostics

These options require a build with METAL_GROUPS=1. Start with a new BUILD
directory. An example sequence from the framework root follows. GAME is
the executable from that build. SESSION is an existing private directory
of link captures from the same game build. Set both to absolute paths.
Do not add generated or extracted materials to source control.

```sh
python3 mac32/tools/metal_programs.py "$SESSION" "$SESSION/msl-compact" --compact
export RT32_PRESENT=metal RT32_METAL_LIVE="$SESSION/msl-compact"
export RT32_METAL_STATE=1 RT32_METAL_STATS=1 RT32_METAL_CACHE_MB=32
RT32_METAL_PASS=compare RT32_METAL_INTERVAL=30 "$GAME" 2>compare.log
RT32_METAL_PASS=replace RT32_METAL_GUARD=1 RT32_METAL_DRAWS=2 "$GAME" 2>guarded.log
python3 mac32/tools/metal_summary.py guarded.log --skip 120
```

With RT32_METAL_GUARD=1 and RT32_METAL_STATE=1, replace mode starts in
comparison for each program, shader folder, state, vertex layout and
viewport size. Three nonempty comparisons without differences above
2/255 per channel qualify a key. After 119 replacements the next draw
is compared again. A difference or a failed comparison readback keeps
that key on GL until relink. No comparison promotes a different key.
Up to 256 keys are tracked. Inputs and textures may still change, so
this is a sampling safeguard, not a proof of correctness. Comparison
keeps the original GL draw and incurs full viewport readbacks.

RT32_METAL_PLANES=1 with extended state also accepts writable depth and
stencil. Metal applies the tests and updates within one draw. To preserve
the guest planes across calls, replace mode repeats that draw in GL with
color writes masked at slot zero. Compare mode retains the full original
draw. These assisted draws cost extra and are excluded from direct handoff.
Neither guarded nor plane-update mode queues groups. Leave both disabled
to measure grouping. Set RT32_METAL_BUDGET_US to a positive microsecond
limit up to 100000 to decline more replacements after measured snapshot
and bridge time reaches that amount in a frame. One in-flight draw can
exceed it. The limit does not cover preflight, presentation or subsequent
comparison reads.

RT32_METAL_STATS=1 emits one line per host present. Use one log per run.
interval_us measures host present spacing, not physical display refresh.
pass_us measures CPU time including waits in the selected pass path.
Draws counts the framework's GL draw counter. Submitted counts attempted
members, replaced includes assisted, mirrored retains original GL, and
rejected includes bridge failures. Unknown and unsupported are candidate
counts after filtering, not totals for the whole engine. Throttled counts
candidates skipped on the CPU budget. Direct and fx count frames using
the indicated presentation paths. The summary reports percentiles and
slow frames. An interval near 41.67 ms corresponds to about 24 fps.

For visual review use the same scene, window size and camera with GL,
compare, then guarded replacement. Include depth edges, transparent
geometry, text, menus, postprocessing, resize and the F9 fallback.
Compare runs are intentionally slow. Use separate runs for timing.
No setting here provides a GL-free game renderer.
