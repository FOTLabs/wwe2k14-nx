# WWE 2K14 Switch performance: profiling results (2026-11-08)

Builds console33-39, stock CPU 1581 MHz unless noted. All comparisons are at matched draws per frame:
whole-run averages mislead because scene weight varies between runs.

## Frame rate vs draws per frame (console38)

| draws/frame | fps |
|---|---|
| ~540 | ~55 |
| ~860 | ~53 |
| ~1150 | ~49 |
| ~1450 | 46-49 |

Model: ~17 ms fixed (mostly main-thread execution) + ~2-3 us per draw on the critical path.

## Clocks that did not move fps (at matched draws)

- GPU 460 -> 768 MHz (console36): GPU time 12 ms, not on the critical path.
- CPU 1581 -> 1785 MHz: no change.
- Memory 1331 -> 1600 MHz (console39): 51-53 fps at ~860 draws, same as 1331.

## Main thread (console38, 20.8 ms/frame)

- Running ~16.6 ms.
- Waiting ~3.7 ms: jobs `sub_82261F38` 10.5 % (~2.2 ms), `sub_82C3B908` 5.2 %, D3D drain `sub_82C3BC60` 1.9 %
  (was 20 % before the D3D-thread copies; that wait moved into main execution time).

## D3D thread

- One command per call of `sub_82BB53D0`, ~1,200-2,900 commands/frame, ~42-46 % of a core.
- The localized copy of `sub_82BB53D0` (106 calls) measured ~47 % slower on console; removed from the bulk list.

## Command census (PC, `wwe2k14_cmd_census`)

- 2,000-2,900 commands/frame across 22-54 pages of a moving buffer.
- 0 % same address frame to frame (lists are rebuilt every frame), 64-89 % same first 16 bytes at the same position.
- Top opcodes: 21 (~600-1,000/frame, ~the draws), 43, 3, 19, 5, 8, 80 (66/frame).
- So fixed-address templates do not apply; any template scheme must be content-keyed with invalidation.

## Renderer

- Draw kicks every 200 draws (console35): input-to-GPU-done 34.6 -> 30 ms, fps unchanged.
- Setter marks on console: 1.3 chunks compared, 14.6 copied per delta, 0 misses.

## Next

Per-stage timing (main command generation, D3D interpretation, capture/queue, native render) bucketed by
draws/frame, to find which per-draw costs lie on the critical path before any template work.

## Stage profile (console40, 2026-11-08; CPU 1581, GPU 460.8, memory 1600; ~8,100 gameplay frames)

Fit over gameplay frames, fixed ms + us a draw:

| stage | fixed ms | us/draw | light 710 | medium 900 | heavy 1555 |
|---|---|---|---|---|---|
| frame | 17.96 | 1.29 | 19.15 | 19.13 | 19.91 |
| D3D thread CPU | 4.74 | 3.60 | 8.39 | 7.92 | 10.51 |
| - of it Renut capture (QueueDraw) | 0.62 | 1.78 | 2.06 | 2.22 | 3.38 |
| D3D thread waiting for main | 9.81 | -2.92 | 6.82 | 7.23 | 5.09 |
| render thread CPU | 4.22 | 6.05 | 9.07 | 9.63 | 13.77 |
| GPU (460 MHz) | 12.19 | 3.25 | 16.29 | 15.05 | 17.46 |

Main thread (profile wait stacks, XThreadE80C9EC0): ~75 % running (~14.5 ms a frame), waiting ~4 ms:
D3D-thread sync `sub_82C3BC60` (from `sub_82260588`) 8.9 % (~1.7 ms), `sub_82C3B908` (from `sub_82C302A0`) 5.2 % (~1.0 ms),
job events `sub_82261F38` ~7.4 % (~1.4 ms).

The stage profiler's "main" numbers are wrong in this build: the draw writer `sub_82BB27D8` is called by more than one
thread, so the "main" role went to a thread with ~2 ms CPU. Fix before relying on main cpu from [stages].

Conclusions:
- Per-draw cost on the frame is only ~1.3 us/draw (0.7-2 ms a frame); the frame is ~18 ms at zero draws. Removing all
  per-draw cost (templates) would take a 1,000-draw frame from ~19.2 to ~18 ms (52 -> ~55 fps), not 60.
- The D3D thread is off the critical path: idle 5-7 ms a frame waiting for main. Its capture cost does not gate the frame.
- Render thread and GPU are under the frame time (GPU closest at heavy; 768 MHz earlier gave no fps).
- The critical path is the main thread: ~14.5 ms running plus ~2.7 ms blocked in the two D3D-thread syncs and ~1.4 ms on
  jobs. The syncs alone are about the gap to 60 fps.

## console41 (2026-11-08)

- `wwe2k14_pace_after_release` (the vblank pacer's sleep after the frame barrier's release) hung a loading screen: the
  main thread stayed in `sub_82C3BC60` while the Direct3D thread kept looping. Off (default false); the gameplay gain it
  targeted was small anyway (pace sleep 0.54 ms a frame at medium).
- Stage profile with the main thread fixed (deferral off; medium 1,107 / heavy 2,153 draws):

| ms a frame | medium | heavy | fit |
|---|---|---|---|
| frame | 19.47 | 21.71 | 17.07 + 2.18 us/draw |
| main CPU | 14.08 | 14.83 | 13.22 + 0.77 us/draw |
| main waits: jobs / B908 / barrier | 2.17 / 0.99 / 0.83 | 2.49 / 1.12 / 0.60 | |
| main runnable, not running ("other") | 1.40 | 2.67 | 0.44 + 0.93 us/draw |

- Main is the whole critical path (CPU + waits + other = frame). Its own per-draw cost is 0.77 us: command templates on
  main would save under 1 ms at 1,100 draws. Not worth it.
- "Other": with `wwe2k14_main_core = 10` the light guest threads (< 35 %, about 55 % of a core together, mask 0xF) keep
  core 0 at main's priority and time-slice with it. Test: `wwe2k14_main_core = 0` (plain exclusive), toml only.

## Main-thread waits on workers, sized (console41b, ~1,100 draws, 19.5 ms frame)

| main waits at | ms a frame | on | that work |
|---|---|---|---|
| `82C302A0` -> `82C3B908` | ~1.3 | the job pool (`82C3B640` workers; `XThread40E02F20` builds render lists: `825185B0`, `82512F70`, `82BB27D8`) | 15 % + several 4-8 % threads |
| `825D0438` -> `82261F38` | ~0.9 | not identified | |
| `825047B0` -> `82261F38` | ~0.6 | under `82A2CB80` / `825227F8` | |
| `825051A8` -> `82261F38` (+944) | ~0.6 | the physics worker `XThread43E08040` (`82506A50`, same job manager), a synchronous fork-join | ~5.6 ms a frame |

- `wwe2k14_main_core = 0` (the light workers off core 0): these waits grew 1.6 ms, more than main gained (0.6 ms).
- Each wait is only the part of the worker's job still running when main arrives; the physics job is ~5.6 ms but costs
  main 0.6 ms. A worker speedup saves at most its wait: realistic 0.5-1.5 ms in total.
- Even with every worker wait gone: main CPU ~14.1 + barrier ~0.8 + preemption ~0.8 = ~15.7 ms, just under 16.7.
  60 fps at ~1,100 draws needs main's own CPU (13.2 ms fixed) cut as well.

## Render task groups: main vs the job worker (PC, 2026-11-08)

- Main's frame runs a 2-job list (sub_82C3B4B8): job 0 inline on main, job 1 on a worker, both the task executor
  sub_82C2FA10 over ~72 render task groups (passes). A group goes to a thread through the D3D device's group table
  (+136; claim sub_82BB4F90, entries {thread, first group, segment, segment size / 512}); each entry records into its own
  ordered command segment. Null table (menus): every group on main. Gameplay: static table 0x83625190.
- Per-group cost (PC, us a frame), by entry: e0 0-12 main 806, e1 13-21 worker 130, e2 22 main 616, e3 23 worker 23,
  e4 24-26 main 498, e5 27-31 worker 626, e6 32 main 1, e7 33-49 worker 170, e8 50-71 main 65: main ~2.0 ms, worker ~1.0.
- Group 24 (sub_825D0438) waits on an async object's event (+56 of [0x836F4CC8], sub_824FAF70): console main's ~0.9 ms
  wait there.
- `wwe2k14_group_flip = "4"` (entry 4 to the worker): main 1.49-1.63 ms, worker 1.25-1.45 (base 2.0-2.26 / 1.0-1.19);
  no hang over gameplay, frames correct. Flipping entry 2 instead saved only ~0.2 ms (group 24's wait grows).
- Console42 (flip on) vs console41b, medium / heavy: main cpu 14.08 -> 13.31 / 14.83 -> 13.86, but main wait jobs
  2.17 -> 2.86 / 2.49 -> 3.35 and frame 19.47 -> 19.92 / 21.71 -> 22.20: no gain. Main now waits for the worker at the
  job list's end: group 24's wait on the async object moved with it (and starts earlier), so the chain async object ->
  group 24 -> end of the task phase is the critical path wherever group 24 runs. Flip off again (toml).

## Helper threads main waits on (2026-11-08)

- Console41b main waits a frame (~19.5 ms): job pool B908 ~1.3 ms, rope ~0.9 (group 24, sub_825D0438), frame barrier
  ~0.8, physics fork-join ~1.25 (sub_825047B0, sub_825051A8). Console42 swapped the rope wait for ~2 ms waiting on the
  job worker (its CPU 3.1 -> 5 ms a frame).
- The rope thread ("BaneRopeThread", XThreadA1404EA0, loop sub_824FAF10, simulation sub_826C82E0) is kicked ~40-90 us
  (PC) before the task phase, needs ~0.4-0.6 ms PC / ~0.9 ms console CPU, and group 24 reaches its wait ~0.4-2 ms (PC)
  into the phase: on console main should not wait for it at all if it ran on time.
- All guest threads are priority 0x3B; cores 1-3 carry ~260 % of 0x3B load in gameplay, and Horizon preempts equal
  priority only on a 10 ms tick: hypothesis, the helpers start late. wwe2k14_rope_log measures it on console (kick ->
  rope start, phase start -> worker start); wwe2k14_helper_boost raises the helpers (0x3A, cores 1-3) for the A/B.
- Console43 (diag on, boost off), gameplay: rope kick->start 1.0-1.5 ms (PC 9 us), rope work ~1.1 ms, main's wait at
  group 24 0.85-1.24 ms; job worker phase start->start 2.0-2.6 ms (PC 12-25 us), run 2.8-3.2 ms; main wakes 0.56-0.83 ms
  after the rope's end (its own core 0 shared with ~65 % of a core of 0x3B "light" threads, mask 0xF).
- Console43b (wwe2k14_helper_boost = "rope,jobs,physics": 0x3A, mask 0xE): rope start 0.5-0.63 ms, its wait 0.5-0.68,
  job worker start ~0.9 ms but its run 3.4-4.0 ms; main wakes 0.73-0.95 ms after. At 1,100 draws (fits): frame 20.07 ->
  20.20, main wait jobs 1.79 -> 1.26, main cpu 15.01 -> 15.55: no gain. Off again.
- Guest load in gameplay is ~3 cores (main 74 %, render thread 61 % pinned core 1 at 0x2C, D3D thread 47 %, a 31 %
  thread, physics 24 %, audio events 16 %, job worker 12 %, ~35 % of small ones): with cores 1-3 near full, priorities
  only move the waits around. The lever left is the total load (the render and D3D threads are the emulator's own).

## Where the CPU goes in gameplay (console41b/42/43/43b profiles pooled, no new runs)

- Main thread (~74 % of core 0; ~14 ms CPU a frame): flat. 35 % of its running samples in the D3D/engine draw submission
  (0x82B90000-0x82C30000: sub_82C01FE0 and sub_82C04DF0 drive the command writers sub_82BB27D8 and siblings, ~4.5 us a
  draw at ~1,100 draws), 12 % in the core library (jobs, sync, maths), the rest game code; 78 % in plain recompiled
  code over ~190 functions, none above 2.4 %. No spin loops in the hot functions; the waits block (condition variable).
- Main's CPU barely follows the CPU clock: console37 (1785 MHz) 13.1-15.4 ms a frame vs console38 (1581) 14.2-15.8 at
  similar fps, ~0.5-1 ms for +13 % clock (compute-bound would be ~1.9). Memory 1331 -> 1600 MHz moved nothing either:
  main is mostly memory latency bound, and its CPU rises when more threads run beside it (console43 -> 43b +0.5 ms).
- Render thread (Renut, ~60 % of core 1 at 0x2C): draw replay. DrawStateLocked 19 % of its running leaf samples, the
  QueueCapture lambda 14 %, PushFloatConstants 7 %, BindStreams 5 %, memmove 4 %, PrepareGeometry 4 %, FillTextures 4 %,
  ConvertVertices 3 %; Present ~10 % inclusive.
- D3D thread (~47 %): the game's command interpreter sub_82BB53D0 / sub_82BB5BE8 ~26 %, Renut's capture ~28 %
  (CaptureDelta 13 %, memmove 9 %, Push 5 %); it waits on main 5-8 ms a frame (not the critical path).
- The four cores run ~340-360 % in gameplay. Main's frame = ~14 ms of mostly memory-bound CPU + ~5 ms of waits on
  helpers that start late on full cores. Moving work or priorities shifts time between the two (console42, 43b).
- Console44 (wwe2k14_main_priority = 58, 0x3A, else as console43): main wakes 0.13-0.21 ms after the rope's end
  (was 0.56-0.83) and main other 1.79 -> 0.48 ms, but the light threads lost core 0: rope kick->start 1.0-1.5 ->
  1.5-1.9 ms, job worker start 2.0-2.6 -> 2.9-3.2 ms, its run 2.8-3.2 -> 3.8-4.5; main wait jobs 1.79 -> 2.37, wait d3d
  0.59 -> 0.87, main cpu 15.01 -> 15.35. Frame at 1,100 draws 20.07 -> 20.01: no gain. Off (default 0).
- Three scheduling experiments (console42 group flip, 43b helper boost, 44 main priority) each removed the time they
  targeted and moved the same amount elsewhere: with ~3.5 of 4 cores busy, placement and priority are zero-sum.

## Optimised codegen (console45, 2026-11-09; no PGO, against console41b classic + PGO)

| bucket | frame | main cpu | main wait d3d | d3d pace sleep | render busy |
|---|---|---|---|---|---|
| medium (<=1200) | 19.47 -> 19.06 | 14.08 -> 11.65 | 0.83 -> 2.92 | 0.54 -> 2.55 | 11.3 -> 12.0 |
| heavy (>1200) | 21.71 -> 20.63 | 14.83 -> 12.32 | 0.60 -> 2.68 | 0.02 -> 0.77 | 17.2 -> 18.0 |

Main CPU -2.4 to -2.5 ms (-17 %); the frame -0.4 (medium) / -1.1 (heavy). Main now waits on the D3D thread, whose
vblank pacer sleeps more (frames that finish before the refresh are held to it). Heavy frames are bounded by the render
thread (~18 ms busy). NRO 116 -> 87 MB. Next: PGO retrained on this codegen; the render thread's replay cost.

## Optimised codegen + PGO retrained on it (console46, 2026-11-09; against console45, same code without PGO)

Profile: one instrumented session on the console (a normal match and a longer multi-man match), merged into pgo_wwe
(the classic-codegen profile kept as pgo_wwe_classic). No missing-profile warnings at the build. NRO 87 -> 94 MB.

| bucket | draws | frame | main cpu | render busy | gpu | d3d pace sleep |
|---|---|---|---|---|---|---|
| medium (<=1200) | 867 / 860 | 19.06 -> 17.98 | 11.65 -> 10.74 | 12.15 -> 10.52 | 15.73 -> 16.62 | 2.55 -> 1.71 |
| heavy (>1200) | 1858 / 1745 | 20.63 -> 20.37 | 12.32 -> 11.55 | 18.01 -> 14.95 | 17.58 -> 18.13 | 0.77 -> 0.86 |

Fit (fixed ms + us a draw): frame 17.43 + 1.84 -> 15.66 + 2.71; at 860 draws -1.0 ms, at 1800 draws -0.2 ms. PGO
cut main CPU ~0.8 ms and the render thread 1.6 (medium) to 3.1 ms (heavy). Heavy frames no longer follow the render
thread: GPU time (~18 ms) is now the closest bound there. Medium frames are 18 ms against a 16.67 budget.
Run-to-run caveat: different matches, heavy draw counts differ 6 %.

## GPU budget (console46 gpu_profile, one 10 s gameplay window, GPU 460 MHz)

19.27 ms a frame (profiler on):

| section | ms | draws/frame |
|---|---|---|
| main scene 1280x720 colour+depth (RGBA8 + D32F_S8, at most 2x MSAA in matches, see below) | 12.48 | 596 |
| 512x512 colour+depth | 2.50 | 316 |
| resolves + colour copies + depth resolves | 2.41 | |
| present and overlays | 0.76 | |
| 320x180 colour+depth | 0.61 | 2 |
| rest | ~0.5 | |

The stage fit says the same: GPU 15.2 ms fixed + 1.67 us a draw. The cost is per pixel (shading and multisample traffic
of the main scene), not per draw. Not a tile replay: BeginTiling makes one target covering all tiles and the scene
is drawn once. Resolve mip levels are already drawn into the levels (sa2_renut_direct_resolve_mips), ~0 ms.

Per frame (deltas over the window): ~91 fragment barriers, ~16 full barriers, ~15 copy-engine image copies, ~22
drawn colour resolves, ~31 depth resolves skipped by the hand-over.

Bug fixed (plume_deko3d_commands.cpp invalidateZcullAfterCopy): missing braces made the Zcull invalidation
unconditional, so every image copy and texture upload dropped the bound depth target's Zcull until its next clear.

Strongest remaining lever, by evidence: the main scene's pixel shading. Jarrodfeng's port (BSD-3, local copy
v0.2.18, F:/x360-reference-projects/wwe2k14-jarrodfeng) replaces the match materials with hand-written GLSL by guest
shader hash (src/scene_swap.h; src/scene/*.frag, *.vert): his measurements on a GPU-bound 720p iGPU were -15 %
(own shaders) and a further -14 % (wrestler materials), -7 % (reading the scene in place), -14 % (unused copies,
entrances). His hashes are the SDK's ucode XXH3; Renut hashes the whole container, so a mapping is needed.

### Jarrodfeng's native shaders on the console's compiler (2026-11-09, uam offline, no run)

Source: his v0.3.1 (F:/x360-reference-projects/wwe2k14-jarrodfeng-v031). His ucode hashes map to Renut's container
hashes (XXH3 of the container's physical part from offset 0 or 64): 75 of his shaders matched.
Compiled with uam (includes inlined, separate samplers combined, his epilogue compiled out), against Renut's glsl_opt
translation of the same guest shader:

| material | Renut instr | Jarrodfeng instr |
|---|---|---|
| wrestler skin | 528 | 702 (91 SHFL/FSWZADD: hand-made gradients) |
| wrestler body | 495 | 668 |
| wrestler head | 539 | 774 |
| wrestler hair | 347 | 374 |
| crowd (match) | 28 | 12 |
| arena bg | 31 | 15 |

His gains were against his SDK translator's output; Renut's translation plus glsl_opt is already tighter on Maxwell for
the heavy materials, and the materials covering most pixels (crowd, arena) are ~30 instructions either way. Porting
them would not pay. The main scene's 12.5 ms is therefore mostly fill and bandwidth (multisampling, float depth
D32F_S8 for the D24FS8 scene depth, overdraw, alpha-tested crowd), not shader arithmetic: to be split by
banjo_renut_diag_gpu_shaders (per pixel shader and blending inside the 1280x720 pass).

Correction (2026-11-09, from console46's logs): the match's main scene is not 4x. Its colour is R8G8B8A8_UNORM (no
cheaper exact format) and depth D32_FLOAT_S8_UINT, 8 bytes a sample (linear-draw key: fmt 20, depth fmt 33). The
memory report counts width x height x bytes x samples; in match phases all 22-23 targets total 27-29 MB, while a
1280x720 4x scene alone would be 42 MB (28 depth + 14 colour). So matches draw it at 2x (21 MB) or 1x; the
64-72 MB phases are menus and entrances, where 4x does appear (linear-draw samples 4). wwe2k14_msaa_max = 1 would
save less in matches than a 4x estimate suggests.
