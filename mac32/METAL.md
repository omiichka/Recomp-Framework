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
