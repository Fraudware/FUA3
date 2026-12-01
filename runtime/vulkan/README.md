# Direct Vulkan backend: implementation status

This is an in-progress backend foundation, not a playable replacement renderer.
The game still uses gpu_gl.c and ANGLE when renderer=vulkan. No new renderer
selection is exposed until draws, compute and presentation can be connected.

Implemented in native.c, independent of GLES/ANGLE:
- Dynamic Windows Vulkan loader and discrete GPU selection.
- Graphics+compute queue, two reusable command pools/buffers and completion fences.
- Persistently mapped, coherent upload/readback storage with fence-safe reuse.
- Native optimal-tiled RGBA8 image allocation and explicit layout/access barriers.

Automatic verification on GTX1070: 128 submissions, each64KiB checked exactly;
4096 cleared image pixels checked exactly. This establishes correctness of these
primitives, not gameplay performance or a60FPS guarantee. Build with check.ps1,
passing -Headers if official Vulkan-Headers are installed elsewhere.

Reference studied: peiikai/LASRecomp a6b4f03844ecfb4012f18deff96da8b410aeafcd,
runtime/nvn/vulkan/{device,exec,record,shaders,textures}.c.
LAS intercepts NVN API objects/commands; this runtime decodes Maxwell GPFIFO.
Its code is not a drop-in backend for GpuChannel. LAS imports guest memory where
supported, caches pipelines/SPIR-V and records Vulkan commands independently.
Native module here is independently implemented; no LAS source was copied.

Remaining integration, all required before calling this a playable Vulkan renderer:
1. Connect GpuChannel draw/clear/compute and guest-addressed resource descriptions.
2. Emit Vulkan GLSL/SPIR-V: separate descriptor sets for UBO/SSBO/samplers/images,
   correct vertex/instance builtins, stage interfaces and game-coordinate semantics.
3. Implement texture formats/views/swizzles, staging and GPU ownership tracking.
4. Cache graphics/compute pipelines and descriptors; retain finite-output attack fix.
5. Create Win32 surface/swapchain and connect frame presentation and guest syncpoints.
6. Validate representative captured game draws/compute independently, then gameplay.

The existing confirmed game build and original dumps have not been modified.
