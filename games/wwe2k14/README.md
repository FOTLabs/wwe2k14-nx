# WWE 2K14

Disc: title 545408B2, version 0.0.0.2, media 0D94D1D2, XDK 2.0.16202, entry `0x82262638`, setjmp `0x83438D70`, longjmp
`0x83438A50`, image `0x1A60000`. No title update is needed. Game files are never committed.

## Where things are

- `config/`: function boundaries and jump tables from
  [Jarrodfeng/wwe2k14-recomp](https://github.com/Jarrodfeng/wwe2k14-recomp) (BSD-3-Clause, `LICENSE.jarrodfeng`).
  Included by `app/renut_config.toml`.
- `app/`: still the base's one tree, with the project's internal name `renut`. The split into generic, Yuke's and
  per-game layers follows once the game boots.
- `app/assets`: a junction to the folder holding `default.xex`. Not committed.

## State of the first boot

- Renderer: emulated GPU on the PC, Renut off. Renut's hooks are at Kameo's addresses and are compiled out.
- Codegen: only keys that need no per-game audit. `tools/post_codegen.py` has `FIRST_BOOT = True`, which leaves out
  `inline_memcalls` (its defaults are Banjo's memcpy and memset), `leaf_dead_stores` and the ABI half of `dead_ctx_defs`.
- Hot lists are empty until a console profile of this game.

## Game constants still written inside tools

Move these to one per-game file when the layers split:

- `tools/leaf_dead_stores.py`: `ENTRY_POINT`, now WWE's.
- `tools/inline_memcalls.py`: `--memcpy`, `--memset` defaults, still Banjo's.
- `tools/lr_preserve.py`, `tools/r1_preserve.py`: `NORETURN`, still Banjo's. Harmless while their choice files are empty.

## Fixes in Jarrodfeng's port to consider, when the symptom appears

`src/kernel_overrides.h` (physical allocation, file opens, VdSwap), `job_dispatch_fix.h` (entrance freeze with few CPU
threads), `create_readback.h`, `load_pipeline_wait.h`, `motion_fix.h`, `tiling_hooks.h`, `pacing_hooks.h`. His xcache
is limited because `CAR.cac` and `EditEx.cac` caused endless loads.

## Running on the PC

`game_data_root` may be the disc image itself:

```bash
app/out/pc/renut.exe --game_data_root="D:/WWE 2K14 (USA, Europe) (En,Fr,De,Es,It)/WWE 2K14 (USA, Europe) (En,Fr,De,Es,It).iso" --gpu_plugin=xenos --banjo_renderer=emulated
```

On the Switch the image would be read into RAM (`sdk/src/core/mapped_memory_switch.cpp`), so the disc has to be extracted
to `sdmc:/switch/wwe2k14-nx/game_root`, about 8 GB.
