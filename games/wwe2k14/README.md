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

- Renderer: the emulated GPU on the PC, Renut off. Its hooks are at SA2's addresses, and sources written for those addresses
  are out of the build (`app/CMakeLists.txt`, as mk9-nx left them out).
- Codegen: the classic flavour, no post-codegen steps. `app/perf_overrides.toml` has only keys that need no per-game audit.
- `tools/post_codegen.py` has `FIRST_BOOT = True`, which keeps `inline_memcalls`, `leaf_dead_stores` and the ABI half of
  `dead_ctx_defs` out of the optimised flavour.
- Hot lists are empty until a console profile of this game.
- The project keeps sa2-nx's internal name `sa2`. A rename comes with the split into layers, once the game boots.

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
