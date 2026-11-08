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
