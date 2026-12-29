# Native mac32 Metal renderer

A port selects this renderer with NATIVE_METAL=1 before including mac32.mk.
It requires Apple silicon, the macOS command line tools, glslang and spirv-cross.
The default renderer for other ports stays unchanged. Use separate build
directories for different renderers. The native source list omits gl.c, gl_gen.c,
metal_export.m and metal_live.m. The native host uses NSView and CAMetalLayer.
Guest import names and numeric tokens are part of the executable ABI.

The renderer owns a Metal device and one command queue. Guest buffer storage
lives in the 32-bit heap. Changes are uploaded before encoding draws. Offscreen
render targets, texture transfers, depth and stencil, indexed and instanced
draws, presentation and optional MetalFX use the same queue.

A local Python worker links vertex/fragment pairs through glslang and converts
SPIR-V to MSL with SPIRV-Cross. No Vulkan loader, GL context or capture session
is needed. The worker keeps translated shaders and reflection in
~/Library/Caches/Recomp-Framework/metal-v1. Keep this cache local. Cold linking
is synchronous and can cause long startup pauses. Shader tools must be available
in PATH or a standard Homebrew bin directory on the machine running the app.

RT32_METAL_STATS=0 limits frame logging. RT32_METAL_FX=0 disables upscaling.
The native log counts encoded draws directly. A successful presentation means
the renderer submitted a drawable. GPU errors are reported asynchronously.
A fatal diagnostic ends the process. There is no alternate driver.

## Compatibility limits

This is an experimental core-profile subset for mac32. Legacy immediate mode,
fixed-function lighting, texture buffers, transform feedback and descriptor
arrays are unsupported. Some pixel conversions, scaled offscreen blits and
readback formats are unsupported. Clear operations use render-pass load actions
and do not yet preserve masked or scissored regions. Uniform matrices with
nonstandard packing, sampler state, guest capability queries and visibility
queries have incomplete coverage. Native mode does not provide the old capture
hotkeys or GL timing probes. Do not infer frame accuracy from draw counts.
