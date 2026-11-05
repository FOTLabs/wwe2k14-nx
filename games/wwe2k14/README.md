# WWE 2K14

Disc: title 545408B2, version 0.0.0.2, media 0D94D1D2, entry `0x82262638`, setjmp `0x83438D70`, longjmp `0x83438A50`,
image `0x1A60000`. Static libraries: D3D9, D3DX9, XAUDIO2 and XBOXKRNL all 2.0.21250. Not `D3D9LTCG`. No title update is
needed. Game files are never committed.

## Why this base

Each port's renderer has to match how the game links Direct3D, so the choice follows from what WWE links.

| Candidate | D3D | Device layout against WWE | Proven |
|---|---|---|---|
| **sa2-nx** | 2.0.21076, D3D9 | **same size (`0x6080`); all 15 offsets with solid evidence match** | 60 fps at stock clocks, single player |
| mk9-nx | 2.0.20353, D3D9 | 128 bytes off (its `d3d.h` names SA2's value on each line) | its README reports 60 fps fights at 1785 / 768 / 1800 |
| nights-nx | 2.0.21173, D3D9 | same at the two fields compared | a light game; heavier setter-hook model |
| renut-nx | 2.0.7645, 7978 | far off, ~320 setter hooks | Banjo |
| kameo-nx | 2.0.2135, `D3D9LTCG` | reworked for a D3D compiled into the game | 26-29 fps stock |
| UFC 3 | 2.0.20500, D3D9 | own runtime, SDK 0.8, about 800 address lines | 50+ fps live at full OC |

The offset check is `kDeviceOffset*` against displacements in 2,359 functions of unique shape shared by MK9 and WWE. Of the 23
offsets, 15 match SA2's on solid evidence. Three have one or two sites and don't settle it (`SwapFenceTag`,
`VertexDeclaration`, `PresentFenceTag`), and five have none (three tessellation fields, `StreamSources`, `Textures`). Those
eight still have to be read from WWE's code before Renut draws.

The model needs about twenty Direct3D hooks and reads the game's own device. mk9-nx's hook lines name SA2's address beside
MK9's, and we hold MK9's image, so SA2 -> MK9 -> WWE can be matched by function shape: 29 of the 37 functions in MK9's census map
at 0.8 similarity or better, 21 of them exact.

## Taken from elsewhere, in order

- mk9-nx: census and stubs now; async pipelines, GPU memory budget, shader variant work, job helper fix, and its native
  bones and constants as patterns when a profile asks for them.
- kameo-nx or renut-nx: the four-core forwarder and NPDM (`tools/forwarder`), which sa2-nx does not have.
- UFC 3: see `docs/ufc3-optimisations.md`.
- Jarrodfeng: `config/` now (BSD-3-Clause, `LICENSE.jarrodfeng`); his fixes when the symptom appears: `src/kernel_overrides.h`
  (physical allocation, file opens, VdSwap), `job_dispatch_fix.h` (entrance freeze with few CPU threads), `create_readback.h`,
  `load_pipeline_wait.h`, `motion_fix.h`, `tiling_hooks.h`, `pacing_hooks.h`. His xcache is limited because `CAR.cac` and
  `EditEx.cac` caused endless loads.

## State of the first boot

Boots on the PC from the disc image with the emulated GPU, on Vulkan. Captured on 2026-11-05 with an AMD RX 6600: legal screen,
title screen, attract loop and a demo match at WrestleMania, with the arena, crowd, wrestlers and HUD all drawn. No controller
input yet, so menus and a played match are not tested. It held 60 fps on the menus and 46-60 in the demo match, with `Swap`
hooked at `0x82CB37C0` to count frames. Those are PC figures with the plain codegen and say nothing about the Switch.

- GPU settings, in `ApplyGameSettings` (`app/src/sa2_app.h`): Vulkan, `gpu_allow_invalid_fetch_constants`,
  `render_target_path_vulkan = fsi`, `ignore_offset_for_ranged_allocations`, all from Jarrodfeng's port. D3D12 hung the device
  about 70 s in on the one boot it had, which its notes also warn of; the cause was not looked into.
- Still logged: `Resolve region is empty` with a failed draw (18 of them in the last run), and
  `XFileXctdCompressionInformation unimplemented`. The physical heap errors are the game sizing its pools by trying allocations.
- `cache:` is not mounted, so match highlights will not work. When it is, refuse `CAR.cac` and `EditEx.cac`: Jarrodfeng's
  v0.2.17 had endless loading screens with them.
- Renderer: Renut off. Its hooks are at SA2's addresses, and sources written for those addresses are out of the build
  (`app/CMakeLists.txt`, as mk9-nx left them out).
- Codegen: the classic flavour. `app/perf_overrides.toml` has only keys that need no per-game audit.
- `tools/post_codegen.py` has `FIRST_BOOT = True`, which keeps the steps holding other games' lists out of the build.
- Hot lists are empty until a console profile of this game.
- The project keeps sa2-nx's internal name `sa2`. A rename comes with the split into layers.

Boot and capture: `tools/win/boot_pc.ps1 -Out <folder> -Extra '--sa2_video_s=8 --sa2_video_frames=26 --sa2_video_every=300 --sa2_video_lockstep=false'`
writes `out/pc/captures/video_8s.rgba` (640x360, `rgb0`). The recording only finishes if the run lasts long enough for its frames.

## Device offsets read from WWE's code

All 23 `kDeviceOffset*` values in `app/src/renut_engine/gpu/d3d/d3d.h` now have evidence in WWE's D3D library. The 8 that had
little or none, from a scan of `0x82CA0000-0x82CD0000`:

| Offset | Field | Evidence |
|---|---|---|
| 12240 | VertexDeclaration | written at `82CB0DD0`, `82CB14E8`; read at `82CBE5A8` |
| 12836 | StreamSources | indexed: `addi r11,r4,3209` then `slwi` at `82CAB4F4`, `82CAB438` |
| 12920 | Textures | indexed: `addi r11,r4,3230` then `slwi` at `82CA8B4C`, `82CAAE60`, `82CAAEE0` |
| 11056 | SwapFenceTag | written at `82CB3E68` (in Swap), `82CB6FC4` (in InsertFence) |
| 15344 | PresentFenceTag | read and written at `82CB3E98`, `82CB3EF4` (in Swap), `82CB5EBC`, `82CB5EDC` (in the segment allocator) |
| 10616 | TessellationControl | `lwz` / `stw` at `82CAA508-82CAA530` |
| 10620 | MaxTessellationLevel | `stfs` / `lfs` at `82CAA4D8`, `82CAA4F8` |
| 10624 | MinTessellationLevel | `stfs` / `lfs` at `82CAA4A0`, `82CAA4C0` |

These show the fields are used at those offsets with the right access type. What each one means comes from SA2's names and the
function it sits in. Jarrodfeng's port reads 12240, 12920, 12904, 12812, 12816, 12832, 13068 and 13072 with the same meanings,
and hooks the same functions the MK9 route found (`82CB19E0`, `82CB1520`, `82CB4B00`, `82CB37C0`, `82CB6EA8`, `82CB5D80`).

## Which graphics route

Renut is the route to the first picture. It is not yet the chosen final route. WWE already has its own direct path on the PC,
which has to be weighed before spending on Renut's speed.

**What Jarrodfeng's D3D stack is** (v0.2.18, BSD-3, `src/d3d_*.h` plus `patches/rexglue-sdk`). One switch, `wwe2k14_d3d_owned`,
called TRUE NATIVE in the launcher, turns on four stages:

1. The library's indexed draw writer `0x82CB19E0` is replaced. A record is built from the device's dirty masks and shadows, so
   no PM4 is written for those draws. Inline draws and copies have their own records.
2. No ring (`d3d_noring.h`): segments, fences, the flip handshake, interrupts and the present go through a host queue.
3. The renderer is fed from the records, keeping a register image rather than writing the register file.
4. Its own shaders in place of translated ones, textures by game object, and the crowd drawn by its own program.

It is off by default, and its author has tested it with one match on a PC (`docs/release/KNOWN_ISSUES.md`). The default NATIVE
renderer still takes the ordinary route for most of this. The design documents its comments cite (`docs/native/...`) are not in
the published repository, so the code is the only reference.

| | Renut (sa2-nx, mk9-nx) | Jarrodfeng's D3D stack |
|---|---|---|
| Where it cuts in | About 20 D3D functions, reading the game's device | The library's writers, reading dirty masks and shadows |
| Command thread and register state | None | Kept: a consumer thread and a register image |
| Runs on deko3d | Yes, through plume | No. The consumer is Vulkan code in the SDK's `vulkan/native` |
| Shipped on a Switch | Yes, in several ports | No. PC and Android |
| Knows WWE | Not yet: addresses and shaders to do | Yes: crowd, shaders, tiling, copies |

Patch size, as lines added across the cumulative SDK diffs (an overcount, since later diffs rewrite earlier ones): about 29,000
in `vulkan/native`, 27,000 in other Vulkan code, 24,000 in API-neutral graphics code. None of the Vulkan part can run on the
console as it stands, and the diffs target their own SDK tree, not ours.

**What this means for the port:**

- Do not transplant the stack. Its renderer is Vulkan, and its queue and record stages exist to get away from a command
  processor that Renut never has.
- Lift its knowledge, which is WWE-specific and portable: the dirty mask to register map in `d3d_layer.h`, the shader bind plan
  in `d3d_shader_bind.h`, textures by game object in `d3d_textures.h`, what the crowd does, and where the frame goes.
- Lift its CPU kernels and their checking: `native_fn.h` (a native version checked byte for byte against the recompiled one),
  `native_bpe.h`, `native_lzx.h`, `native_zlib.h`, `native_skin.h`. These need no renderer.
- Check its own-shader work once Renut draws. It is the part most likely to move GPU time on the console.

**What decides the final route:** Renut's cost per draw on real WWE frames, on the PC first and on the console when the user
agrees to a run. UFC 3's Renut trial lost about 10 CPU-ms a frame. If WWE does the same, the next step is a direct consumer on
deko3d: WWE's records from the device, drawn by plume, with UFC 3's direct path as the design reference. If it does not, Renut
stays and only the knowledge above comes across.

## Game constants still written inside tools

Move these to one per-game file when the layers split:

- `tools/leaf_dead_stores.py`: `ENTRY_POINT`, now WWE's.
- `tools/inline_memcalls.py`: `--memcpy`, `--memset` defaults, another game's.
- `tools/lr_preserve.py`, `tools/r1_preserve.py`: `NORETURN`, another game's.

## Running on the PC

`assets/game_root` is a junction to the folder holding `default.xex` (not committed). `game_data_root` may be the disc image:

```bash
out/pc/sa2.exe --game_data_root="D:/WWE 2K14 (USA, Europe) (En,Fr,De,Es,It)/WWE 2K14 (USA, Europe) (En,Fr,De,Es,It).iso"
```

On the Switch the image would be read into RAM (`sdk/src/core/mapped_memory_switch.cpp`), so the disc has to be extracted to
`sdmc:/switch/wwe2k14-nx/game_root`, about 8 GB, or packed with the base's `.nxpack`.
