# LAS renderer adaptation sources

Upstream: https://github.com/peiikai/LASRecomp
Pinned revision: a6b4f03844ecfb4012f18deff96da8b410aeafcd
License: MIT; original copyright and complete license in LICENSE.

These are upstream NVN/Maxwell/Vulkan sources selected for adaptation.
They are not yet linked into SwitchRecomp. They contain no game assets.
The independent runtime/vulkan prototype is separate from this imported backend.

Integration constraints confirmed from source:
- NVN bootstrap must route named calls into host implementations.
- LAS Cpu and SwitchRecomp CPU layouts differ; wrappers must translate registers.
- LAS assumes guest addresses equal host pointers. SwitchRecomp uses memory-base
  plus guest address. All NVN pointer handling and GPU memory import must adapt.
- Window/presentation, threading, shaderc, VMA, resource lifetime and guest callbacks
  must connect to the host runtime before enabling this renderer.

## Image-only movie optical flow

`runtime/nvn/vulkan/movie_flow_shaders.inc` is adapted from
https://github.com/raulzrrs/letsgo-recomp/blob/main/runtime/nvn/vulkan/shaders.c
(blob bd39e243363527f08bfedd2b36b63e945dfba623). `movie_flow.inc` adapts
flow_prepare/flow_image from its exec.c (blob4dde9a30610b715870c31a6e14040fc78d586425).
MIT: Copyright (c) 2026 raulzito12345rrs; portions Copyright (c) 2026 Peiikai.
Full notice retained in LETsGO-FLOW-LICENSE.txt. The wrapper selects VIC movie
pictures, uses the existing image-only fallback and schedules midpoint/original
presents. This is experimental, not a validated movie-sync claim.
