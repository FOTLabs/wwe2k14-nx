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
- Renderer: both are built. `--sa2_renderer=xenos` is the default, `--sa2_renderer=renut` the native path. See "Renut on the PC".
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

## Renut's hooks at WWE's addresses

Applied. Found from `docs/mk9-renut-census.md` in mk9-nx: the MK9 function compared with WWE's by instruction shape, ignoring
offsets and call targets. 1.00 means the same instructions. `app/src/renut_engine/gpu/d3d/hooks/state.cpp` is not built in sa2-nx
or mk9-nx, so its setter addresses do not count.

| Function | SA2 | MK9 | WWE | Match |
|---|---|---|---|---|
| Direct3D_CreateDevice | 8254FC10 | 82BF6108 | 82CB2758 | 1.00 |
| InitializePresentationParameters | 8255CB20 | 82C014C8 | 82CC0B20 | 0.95 |
| InitializeApiState | 8255C150 | 82C01260 | 82CC0150 | 1.00 |
| hardware path setup 1 | | 82BF5F90 | 82CB25E0 | 1.00 |
| hardware path setup 2 | | 82BF57A8 | 82CB2080 | 0.70; same start and caller |
| hardware path setup 3 | | 82BEB450 | 82CB10B8 | 1.00 |
| InsertCallback | 8254EEE8 | 82BFD090 | 82CB71D0 | 1.00 |
| SynchronizeToPresentationInterval | 825589D8 | 82BF6928 | 82CB3300 | 0.97 |
| KickOff | 8254EBB8 | 82BFCD60 | 82CB6EA8 | 1.00 |
| KickOffSegment | 8254E830 | 82BFCBD8 | 82CB6B20 | 1.00 |
| BeginRingBig | 8254EDF8 | 82BFCFA0 | 82CB70E0 | 1.00 |
| RingBufferDeviceAllocate | 8254D4B8 | 82BFB948 | 82CB57F0 | 1.00 |
| AllocateInlineData | 8254D9A8 | 82BFBB78 | 82CB5C98 | 1.00 |
| ring segment allocator | 8254DA90 | 82BFC0B0 | 82CB5D80 | 0.86 |
| SetRingBufferParameters | 8254EF40 | 82BFD0E8 | 82CB7228 | 1.00 |
| Swap | 82558E98 | 82BF6D58 | 82CB37C0 | 0.90; hooked and counting frames |
| BlockOnFence | 8254D6E8 | 82BFBC60 | 82CB5A20 | 1.00 |
| CBlocker::Check | 8254F400 | 82BF5680 | 82CB1F50 | 0.93 |
| IsFencePending | 8254ECF8 | 82BFCEA0 | 82CB6FE8 | 1.00 |
| DrawIndexedVertices | 82566078 | 82BF0DF8 | 82CB19E0 | 1.00 |
| BeginVertices | 82565758 | 82BEFEF8 | 82CB1520 | 1.00 |
| EndVertices (not hooked) | | 82BEFEE8 | 82CB1510 | same but one offset, 13844 |
| ClearF | 82563978 | 82BEF680 | 82CB4B00 | 1.00 |
| Resolve | 825656F8 | 82BFB4C8 | 82CAFB88 | 1.00 |
| D3DResource_Destroy | 8254A200 | 82BE5318 | 82CAD760 | 0.92 |
| XGRegisterVertexShader | 8255E658 | 82BEB740 | 82CB12D8 | 1.00 |
| XGRegisterPixelShader | 8255DBF8 | 82BE9B98 | 82CB0978 | 12 words the same; not a pdata start, as in MK9 |
| CreateVertexDeclaration | 8255E198 | 82BEA068 | 82CB0ED8 | 1.00 |

No WWE function found, and none needed so far: DrawVertices, DrawVerticesUP, DrawIndexedVerticesUP, and `D3DVertexShader_Bind`,
which MK9's comments tie to UE3. `82C1B2F8` looks like a game-side DrawVerticesUP: BeginVertices, memcpy, EndVertices.

`82CB9250`, `82CB9900` and `82CB9D20` have the same state flush as the draws and match nothing MK9 hooks, but were called 0 times
in the attract loop.

**What the game draws**, per frame, counted on the PC over about 2 minutes of attract loop and demo match:

| | Title screen | Demo match |
|---|---|---|
| DrawIndexedVertices | 0 | 1,120 to 1,700 |
| BeginVertices | 3 to 380 | 33 |
| ClearF | 1 | 30 |
| Resolve | 1 | 54 |

Indexed draws and resolves are where Renut's cost per draw and copy will show. The demo match is not a played one.

## Renut on the PC

Measured on 2026-11-05 on an RX 6600 desktop, with the same build under both renderers. These are not Switch figures.

**What WWE needed beyond the hook table:**

- Predicated tiling: the 3D scene is 1280x736 in four strips 320 wide. `D3DDevice_BeginTiling` `0x82CB78E0` and `EndTiling`
  `0x82CB7C50` are hooked, and the window scissor writer `0x82CA8CD0`.
- Type-0 fetch constants: WWE draws with fetch constants whose type bits are 0 and with no device texture, though base and format
  are valid. It is why the emulated path needs `gpu_allow_invalid_fetch_constants`. Renut now finds the texture by its base
  address (`gpu/render/draw.cpp`). Without this the crowd's light map was null and the far crowd, banners and lights were dark.
- The record heap moved to the virtual heap, because 64 MiB at the top of the physical heap filled the window WWE's ranged 4 KB
  allocations use, and the video decoder crashed. Not yet checked against the Switch's memory model.
- Runtime shader captures are compiled into the next build (`out/pc/shader_capture`). DXC 1.8.2403.2 with SPIR-V codegen is needed
  in `app/thirdparty/reblue-XenosRecomp/thirdparty/dxc-bin`, which is git-ignored.

**A played match, by script** (no rebuild, no controller; `tools/win/wwe_play.sh <xenos|renut> <out folder> <seconds>`). Skips the
save, takes the default match type (Cena v Undertaker, Raw), then strikes and walks. A whole match and the start of a rematch ran
under Renut.

| Settled fight, after the entrance | Emulated | Renut |
|---|---|---|
| Windows of 300 frames | 14 | 45 |
| fps | 55.1 | 60.0 |
| Swap thread CPU, ms a frame | 15.74 | 2.00 |
| Whole process CPU, ms a frame | 41.17 | 19.10 |

Both stay under about 1 ms in the game's indexed draw call. Per frame in the match: 1,049 indexed draws (peaks of 1,860), 24
BeginVertices, 29.5 clears, 59 resolves.

Fallback counts under Renut over 23,100 frames: dropped draws 0, new shaders 0, crashes 0. Type-0 fetches bound by base about 10,200
per 300 frames (34 a frame). 488 had no known texture, all in the two windows when the match loads (frames 6900-7200), and none after.

Slow windows under Renut: 30-36 fps through the entrance (7200-8100) and at the two transitions (15000, 20100), with process CPU
no higher than in the fight. The emulated path also drops through the entrance (16-35 fps); its shorter run did not reach the
transitions. The cause wasn't looked at.

Picture: legal frames are identical between the renderers (mean difference 0.0). The title differs by 1.2-4.1 from its animated
logo. Demo and played frames were compared by eye at 640x360 at similar moments of the same match, not pixel by pixel, because
they are not the same frames: crowd, lights, banners, mat shadows and wrestlers agree.

Limits: the fight is not on identical frames under the two renderers, and Renut has sa2-nx's other optimisations on, so the CPU
gap is not Renut's alone. None of this predicts the console's CPU or GPU cost.

## First Switch build

Prepared 2026-11-05, not yet run on a console.

    $env:NVK_SDK='F:/ufc3-work/mesa262/sdk'   # headers only with -NoNvk
    tools/win/build_switch.ps1 -Jobs 4 -LtoJobs 4 -Pgo none -NoNvk -Reconfigure
    tools/win/package_wwe2k14.sh <staging folder>

The NRO is 116 MB, plain codegen, no PGO, no hot lists, so it is the slowest this renderer will be. The link's LTO step took
about 12 minutes at 4 jobs. Renut on deko3d, 720p handheld and docked, three cores from the homebrew menu.

- **Shaders:** `docs/renut-renderer.md`'s chain with `uam` built by MSYS2 gcc: `tools/deko3d_build_tools.sh` wants a MinGW clang
  that is not installed. 677 shaders compile. New ones can still compile on the console the first time they are drawn.
- **Game on the SD:** `switch/wwe2k14-nx/game_root`, 8.4 GB, 714 files, largest 818 MB. A pack would be 8 GB, which
  `build_asset_pack.py` refuses for FAT32. So `asset_pack = false`.
- **Config:** `app/sa2_switch_defaults.toml` holds only what differs from the PC, so the console runs what the PC tested. SA2's list
  of natives and ring keys is gone. `sa2_renut_setter_marks` is off: on the PC its check turned it off a few seconds in anyway.
- **Job dispatcher:** `app/src/wwe2k14_job_dispatch_fix.cpp`, Jarrodfeng's fix for a permanent entrance freeze with few CPU threads.
  Checked on the PC: the scripted match still runs. Whether WWE would freeze without it on the Switch is untested.
- **Record heap:** by reading the SDK, a virtual heap allocation is committed in one go and mapped once, so the 64 MiB costs no
  more than it did in the physical heap's mirrors. It takes 64 MiB of backing from the start, and how much the records use is unknown.

`tools/check_switch_build.py` fails three checks, all read and none a defect, but its lists are SA2's and need redoing for WWE:

- No optimised flavour: expected on plain codegen.
- Branch-to-self in `sub_82D29FC8` and `sub_83123B40`: not lost polling, since plain codegen's guest accesses are volatile and a
  loop with a memory read can't become `b .`. The first is a list walk that keeps comparing 0 to a non-zero target once the list
  ends. The second is reached only if a local count is negative. Both would spin in the guest too.
- One vector `fmla` in `sub_82727528`: two adjacent guest `fmadds`, packed. Same fused results.

Not done: the fourth core (`tools/forwarder`, needs a forwarder install), PGO, hot lists. Other fixes on Jarrodfeng's list wait for
their symptom. WWE's scene is 4x MSAA in four tiles, which may be the GPU's largest cost; his `wwe2k14_force_no_msaa` route is the
reference if so.

## Which graphics route

Renut draws WWE correctly on the PC. It is not yet the chosen final route. WWE already has its own direct path on the PC,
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

**What decides the final route:** Renut's cost per draw on real WWE frames on the console. The PC half is answered: it draws a
played match correctly with no sign of added CPU (see "Renut on the PC"), so Renut goes to the Switch next as the measurement, when
the user agrees to a run. It already reaches deko3d through plume, so that is the cheapest way to a console number. UFC 3's Renut
trial lost about 10 CPU-ms a frame on the console, which a PC run cannot rule out here. If WWE does the same, the next step is a
direct consumer on deko3d: WWE's records from the device, drawn by plume, with UFC 3's direct path as the design reference. If it
does not, Renut stays and only the knowledge above comes across.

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
