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
