# LAS renderer integration status

The imported backend is not yet linked into the live game. Do not enable NVN
resource/draw hooks until the full backend and its pointer handling are ready.

Verified using actual imported LAS sources:
- NVN bootstrap/device resolver through CPU and translated guest-memory adapters.
- Command recording: initialize, command memory, barrier, draw, compute, end, finalize.
- Resource objects: pools, buffers, guest addresses, sizes, offsets, flush notifications.
- Guest indirect function dispatch enters registered LAS handlers and restores originals.
- Vulkan shader compiler (shaderc), SPIR-V reflection, shader modules and descriptor layouts.
- VMA implementation compiles using the portable dependency headers.

Portable dependencies (not installed system-wide):
the folder SWR_LAS_DEPS names (`<work>/las-renderer-deps/ucrt64`)
Official MSYS2 UCRT64 packages: sdl3, shaderc, vulkan-memory-allocator,
winpthreads, vulkan-loader. Vulkan headers: SWR_VK_HEADERS, by default
`<work>/Vulkan-Headers/include` next to the dependency folder.

Required next: connect Win32/SDL window and swapchain presentation; adapt LAS
executor/texture guest-memory accesses and resource lifetimes; connect its
threading, counters and settings to this runtime; then install version-guarded
NVN bootstrap/procedure overrides in the live game. Callback/executor paths need
further verification. Synthetic adapter checks do not establish game correctness.

Tests' backend stubs abort on unexpected renderer calls and are test-only; never
link check_*.c into the game. The unsuccessful mixed Vulkan-compute candidate
remains disabled. The confirmed gameplay build still uses ANGLE.

## Backend compilation milestone (2026-11-04)

build_backend.ps1 now compiles the actual imported LAS NVN bootstrap, objects,
command recorder, format/layout helpers, render queue, Maxwell translator,
Vulkan device/presentation, executor, textures, recorder, shaders and VMA,
together with the CPU/memory/platform adapters. Output:
bin/las-backend/las-backend.a (static library, NOT a game executable).

The executor/texture guest reads and writes have been adapted at identified
address sites. Prepared host shader bytes are explicitly distinguished from
live guest shader addresses. Heap limit now comes from g_heap_max rather than
a fixed6GiB literal. Full runtime pointer/lifetime correctness is not yet proven.

Current integration gap: complete host services, settings/input/window ownership,
and remove/adapt Zelda-specific cosmetic/gameplay/overlay hooks. The original
link probe found109 missing symbols; some are now supplied by the adapted
modules/platform adapter, so that list is a baseline rather than current count.
Live version-guarded bootstrap/procedure overrides remain disabled until the
renderer can link and operate correctly. Static registration objects must be
retained when linking the library (whole-archive or explicit anchors).

Latest checks pass: resource objects and guest dispatch/global renderer memory
mapping. No gameplay FPS result for LAS exists. The15-minute request did not
produce a playable LAS MUA3 executable. Do not relabel the old ANGLE build.

## Live game bring-up (2026-11-04)

The game now LINKS and RUNS on the direct Vulkan LAS renderer: outputs/las-build/MUA3Las.exe. NOT playable yet.

Build: runtime/las/build_backend.ps1, then SWR_LAS_DEPS=<deps ucrt64> switchrecomp.py --build-runtime. Without
SWR_LAS_DEPS the normal ANGLE runtime builds as before. Copy bin/runtime_win64_win32.exe to outputs/las-build/MUA3Las.exe.
That folder has its own code hardlink and a data junction shared with gcc-build (save backup: outputs/save-backup-2026-11-04).

Done and measured:
- runtime/las/host.c: Win32 window instead of SDL, Zelda features off, guest slots past code_hi for NVN entry points,
  build-ID-guarded nvnBootstrapLoader override.
- Host calls set c->pc=x30 (recompiled RET convention). prescan raw pointer fixed. NULL BindProgram handled.
- Per-stage BindProgram composed into one program (exec.c las_compose). MUA3 keeps each stage in its own NVNprogram.
- Marvel logo and gameplay HUD render correctly at 1920x1080 (saved frames, build/frames). Save loaded with scripted input.
  58.6 FPS, but with the 3D scene NOT being drawn, so this is not a performance result.

Open, in order:
1. VK_ERROR_DEVICE_LOST "address write invalid 0" about 2 s after the first scene draws. Enabling either HSETP2 cbuf/imm or
   TLD4S alone triggers it; LEA.HI alone and shared memory alone do not. Those two only let more 3D shaders run, so the
   likely fault is in a draw those shaders enable (render target, report/query write), not the instructions. Unproven.
   Off switches: SWR_LAS_NO_HSETP, SWR_LAS_NO_TLD4S, SWR_LAS_NO_LEA, SWR_LAS_NO_SHARED.
2. Missing: SUST image store (eb28...), and 50d8e38000070002/4 in compute. LAS has no compute image path.
3. Geometry shader stage is ignored. MUA3's prepass culling GS output drives indirect draw counts (dark-ship cause on ANGLE).
4. Frames before the scene ran at 2500 FPS: no pacing during early boot (mailbox swapchain).
5. Attack-effect NaN guard (SWR_TEST_FINITE_OUTPUT) has no equivalent in this translator.
Diagnostics: LARECOMP_LOG_SKIPS=1, SWR_LAS_TRACE=<n>, LARECOMP_SCREENSHOT_FROM/EVERY (make build/frames first), --script=ms:hex.
