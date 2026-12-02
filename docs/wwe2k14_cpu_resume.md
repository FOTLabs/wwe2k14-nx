# WWE 2K14 CPU optimisation integration — 14 November 2026

Target: handheld CPU 1020 MHz, GPU 460 MHz, 16.67 ms per frame. This work adds no CPU clock requests or overclocking. Frame-rate improvement still requires a console measurement.

## Integrated work

- Native command-list playback for opcodes 35, 21, 28, 27 and 14. Other opcodes retain the interpreter. Each supported opcode checks its first 256 calls against the interpreter and falls back on a difference.
- Six maths natives: sincos, matrix multiplication, two vector/matrix forms, Y and Z rotations. The existing guard compares registers and written memory, first for 256 calls per thread, then periodically. A difference disables the native. The direct-call pass and bulk copies must be regenerated so calls reach the hooks and old bulk hooks do not collide with them.
- Chained clear/resolve snapshots, fewer command-list kicks after the first kick, optional render-item counts, and reduced timing overhead when profiling is disabled.
- Optional draw-run pipeline reuse (`wwe2k14_draw_run`): compares the key's device bytes when dirty chunks would otherwise force a new key. Shader, declaration, target epoch, primitive, instancing, alpha-test and pipeline-prebuild checks remain in place. `sa2_renut_chain_reuse_verify` checks the resulting key and pipeline against freshly calculated results.
- Physics scheduling A/B with separate off, boost and core-0-lending reports. Mask changes are serialized only around syscalls; no mutex is held across a guest wait. Phase changes during a lend update the mask to restore without prematurely revoking core 0.
- Repaired the unfinished scene-scale resolve call to use the stored content dimensions and included those dimensions in its resolve signature. CPU test profiles disable scene scaling to keep pixel workload comparable.
- Fixed standalone native regeneration after the inline-leaf pass: TU-local `REX_INL` calls are restored to direct leaf calls before localization and register-reach analysis. The register index is versioned so an older cache cannot omit those call edges. `tools/test_localize_native.py` covers both the emitted call's register synchronization and stale-cache replacement.

Unrelated pre-existing rumble and shader changes remain in the working tree.

## Rebuild

Use native Windows Python and the PowerShell build environment; MSYS executables may fail under the desktop sandbox.

```powershell
C:/Python314/python.exe tools/direct_calls.py --redo
C:/Python314/python.exe tools/localize_native.py --bulk app/src/cpu/hot/localized_bulk.txt
C:/Python314/python.exe tools/near_exact.py --gen app/generated/default --hot app/generated/hot
. tools/win/env.ps1
cmake -S app -B out/nx
cmake --build out/nx -j 4
C:/Python314/python.exe tools/check_switch_build.py --game wwe2k14
C:/Python314/python.exe tools/wwe2k14_perf_configs.py
C:/Python314/python.exe tools/test_localize_native.py
```

Keep the existing PGO, deko3d and shader settings in the configured tree. This is a candidate build using the existing profile, not a newly trained PGO profile.

## Console validation

The settings generator writes four complete TOML files to `out/nx/perf-configs`. Copy the chosen file beside the NRO as `sa2.toml`.

1. Run `verify.toml` through menus, entrances and normal/multi-man matches. It checks maths every call, command opcodes every command, chained resolves, and reused pipeline keys. It is deliberately slow; do not use its fps as a performance result. Look for `[verify]`, `[cmdplay] DIFFERENCE`, snapshot differences and `sa2_renut_chain_reuse_verify` warnings. Any differences need investigation, even if a fallback preserves play.
2. Compare `cpu-control.toml` and `cpu-candidate.toml` in the same match, wrestlers, arena and camera for several minutes, repeating both runs. Both keep helper scheduling fixed and the scene full size. The control disables the new CPU paths; disabled maths hooks call the original recompiled functions, not the removed bulk copies, so it is not a reproduction of the previous NRO. Use the retained previous NRO for that comparison.
3. Compare `[stages]` frame, main CPU, job waits, D3D CPU/waits, render busy and GPU times within similar draw-count buckets. The goal is a frame at or below 16.67 ms, with verification differences zero. Existing profiler overhead applies to both test files.
4. Run `physics-ab.toml` separately. Each phase lasts 600 frames. Require several complete cycles in match play before selecting a fixed scheduling policy. Check core-0 restore failures are zero. Alternating scheduling remains an experiment, not a proven default.
5. Only after correctness and timing checks, combine a measured scheduling winner with any separately verified scene-scale settings. No console timing or visual result is implied by compile or link success.

The supplied `app/sa2_switch.toml` retains the previous worker's experimental scheduling and scene-scale settings. The generated CPU candidate is the controlled starting point for CPU testing.

## Build validation

The full Switch PGO/LTO build completed successfully. The generator regression test, direct-call audit and changed-file compile checks passed. Build warnings include the existing ignored generated-assembly attribute and GCC's permutation bounds warning in the unchanged vertex-fetch self-check (its count is bounded to seven, within the 16-element array).

The binary has `_start` at zero, identifies optimised codegen, links no NVK/Mesa driver and contains no branch-to-self loops in recompiled functions. Its one vector FMA was audited against the generated guest operations: `sub_82B95A30` packs two explicit scalar `fmadds`, retaining single-precision rounding. The checker now selects this exact, count-limited exception with `--game wwe2k14`; other unexpected vector FMAs still fail.

Candidate package: `out/nx/cpu-resume-candidate/switch/wwe2k14-nx`. Its `sa2.toml` now matches the deployed repair configuration; controlled full-resolution CPU profiles remain in `perf-configs`. Copy its NRO and chosen config over an existing game installation; game files and shader caches are not included. The previous NRO is preserved at `out/nx/resume-baseline/wwe2k14-nx.nro`.

The first candidate exposed a wrong device-owner address in the command player's verification fallback (0x83939A68 instead of the guest handler's 0x83929A68). The repaired NRO was rebuilt, passed binary checks, uploaded through the bench and verified by SHA-256 readback (`ea6f5a395b1cbf4d29641759c4c3115daeaeb93adfd7865e1cbf166b46fee5be`). It launched successfully during a 90-second live-log capture. All six maths natives activated; command opcodes 21 and 28 each logged 256 dual-run checks without differences. The latest aggregate native report records 8,088 checks and zero differences. Full match correctness, visuals and heavy-frame performance still require testing.

## Near-exact switches (2026-12-02, renut-ultimate port 140)

PC census (`sa2_diag_runtime_census`, `tools/win/wwe_play.sh renut nx_census 420`, menus and two matches): #5 XER[SO]
copies 0 and trap hits 0, so the Switch build turns on `WWE_NX_XER_SO_ZERO` and `WWE_NX_NO_TRAPS`. #41 float compares
with a NaN: 56 in gameplay, off. #1 (2), #2 (4) and #17 INT_MIN / -1 (2) only in the first 19 s of boot, left off.
`tools/near_exact.py` must run after every code generation (it gives the trap tests `REX_NX_TRAPS_ON`).
