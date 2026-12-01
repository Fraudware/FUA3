# Splitting translation across two threads (plan)

Status: design only, nothing implemented. Written 2026-11-17.

**Step 0 result (2026-11-17): the split is not worth building now.** A heavy 1440p fight with every compute dispatch
skipped (0 dispatches logged) cut the render thread's work in the slowest windows to ~1.09 s per 2 s (from
~1.4-1.5 s), yet those windows ran at ~44 FPS (normal runs: ~50-53), the GPU at ~11.5 ms, and the game's own GPU
thread (t84) still used ~1.7 s of CPU per 2 s. The dips follow the game thread's CPU work, not the render thread's:
the next target is the game's own code on t84 (hot functions, as the memcpy/memset redirect was).

## Why

In the heaviest team attacks (1440p, GTX 1070, i7-8700K) the frame rate dips to 45-47 FPS while the GPU needs only
10-14 ms a frame. The render thread (exec.c, `backend_execute`) is busy ~1.7-1.8 s of every 2 s:

| work (per 2 s, slowest windows) | ms |
|---|---|
| draws, total (`draw`) | ~1030 |
| - descriptor sets (`sets`: constant buffer copies ~135, set write ~68, alloc ~15) | ~280 |
| - vertex/index data (`vtx`: guest_copy, ~400 MB copied, index scans) | ~220 |
| - pre (program lookup, snapshots, hooks, begin_pass) | ~200 |
| - textures (`tex`: texture_info, uploads, views) | ~110 |
| - pipeline key / memo (`key`) | ~70 |
| - dynamic state (`dyn`) | ~40 |
| compute dispatches (~30k: set ~250, gfast ~170, snapshots ~125, rest) | ~700 |
| begin pass | ~50 |

At 45 FPS that is ~19 ms of render-thread work per frame; 60 FPS needs it under 16.7 ms.

## Step 0: confirm the render thread is the limit (before any rewrite)

In the same windows the game's own GPU thread (guest t84, `[cores]`) also shows ~1.9 s of CPU per 2 s. If that is real
work, the game thread is a second limit and a faster render thread alone buys little. If it is the game spinning while
it waits for us, it disappears with the split.

Test, no code change: one heavy 1440p fight with `SWR_LAS_SKIP_CS=all` (skips every compute dispatch: ~0.7 s of
render-thread work per 2 s gone; lighting and effects look wrong for that run). If the dips shrink and t84's CPU time
drops, the render thread is the limit and the split is worth it. If t84 stays at ~1.9 s and the FPS does not move, the
game thread is the limit and this plan should stop here.

## Current threads

- **T** (render thread, rqueue.c `run`): walks each command list (`exec_list`), keeps the translator state (`st`,
  pass state, ~dozens of static caches), and emits Vulkan calls as packets.
- **R** (recorder, record.c): replays packets into real Vulkan calls. Never reads T's state or guest memory; ~0.5 s
  busy per 2 s, so it has room.

## Proposed: a third stage between T and R

T keeps everything order-sensitive and cheap; a new thread **B** does the per-draw / per-dispatch heavy lifting.
T hands B one job per draw or dispatch, in order; B is then the only thread writing packets for R.

```
game lists -> T (state, passes, pipelines, textures) -> job ring -> B (copies, sets, binds, draw) -> packet ring -> R
```

### What moves to B

- constant buffer copies and descriptor set build (`stage_set`, `cbuf_info`, `copy_dedupe`, `rscale_dedupe`,
  the per-program set cache `scache`)
- vertex and index copies (`guest_copy`, `gcopy` table, index max scans, `vk_transient*`)
- binding sets / vertex / index buffers and the draw call packets; compute set + dispatch packets
- `CMD_UPDATE_UNIFORM_BUFFER` (it writes guest memory: it must land between the same copies as today)

### What stays on T

- command walking, state (`st`), render targets, `begin_pass` / `vk_end_pass` decisions
- program and pipeline lookup (`get_program`, pipe memo), shader build waits
- textures (`texture_info`: uploads, layout, views - order-sensitive with copies and passes)
- snapshots (`snap_apply` / `snapshots_invalidate`), aliases, feedback copies, gfast/gres run decisions
- submission boundaries, fences, present

### The job

Everything B needs, by value, decided by T: the program and pipeline, the bound constant-buffer and storage ranges
(after snapshots), vertex streams and index list addresses, the texture image infos T resolved (views, samplers,
scales), viewport/scissor values, and the draw arguments. Roughly 1-2 KB per draw; ~110k draws per second in a heavy
fight is ~150-200 MB/s through the ring - fine for memory bandwidth, but the job must be built cheaply (T must not
spend what B saves).

### Shared state to untangle (the real work)

| state | today | after |
|---|---|---|
| transient ring (`vk_transient*`) | T only | B only; T's own uses (gmap tables, uploads) move to B or get a second ring |
| guest copy cache (`gcopy`), const-block dedupe | T | B only |
| descriptor pools / set cache | T allocates (packets) | B only |
| state filter `ss` (skips repeated binds) | T | split: pipeline/dynamic state on T, binds on B |
| `vk_pending_seq` / submit points | T | T decides; travels as a job so B and R see it in order |
| guest memory writes (`CMD_UPDATE_UNIFORM_BUFFER`) | T in order | B in order |
| profiling counters | T | per thread |
| compute: `ov_*` overlap, gres runs, gfast tables | T | T decides the run; B builds sets/packets |

## Size and risk

- exec.c is ~9,400 lines with dozens of static caches touched from the draw path; record.c (~1,000) already shows the
  packet discipline to copy.
- Estimate: 3-5 working sessions to build, plus 3-6 test fights. Every cache moved is a chance for a wrong frame
  (stale vertex data, wrong constants) or a hang (ring full / wait loops). Each stage gets its own off switch.
- Order of work: (1) Step 0 test; (2) B thread + job ring passing draws through unchanged (B only forwards packets:
  proves ordering, no speed change); (3) move vertex/index copies to B; (4) move sets/constant copies to B;
  (5) compute dispatch sets to B. A test fight after (2), (3) and (5).

## Expected gain

If step 0 confirms the render thread is the limit: T drops to ~0.8-0.9 s per 2 s and B carries ~0.9-1.0 s, so neither
is near the 2 s limit and the 45-47 FPS dips should go to ~60 at every resolution where the GPU keeps up (all but
4K team attacks on a GTX 1070).
