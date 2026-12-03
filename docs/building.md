# Building wwe2k14-nx

You need your own WWE 2K14 Xbox 360 disc (USA/Europe, Title ID 545408B2, Media ID 0D94D1D2). Nothing made from it is
committed: the game files, the C++ generated from the game and its shaders are all made locally from your disc.

## Requirements

- Windows, with Visual Studio's CMake and Ninja (`tools/win/env.ps1` puts them on `PATH`).
- [devkitPro](https://devkitpro.org) with devkitA64 and libnx, for the Switch build.
- Python 3.12 or newer, for `tools/*.py`.
- Node.js, only for the installer page's tests.

## 1. The game files

Extract your disc into `assets/game_root` (not committed):

```powershell
python tools/extract_iso.py "<your disc image>.iso"
```

The tool prints the disc's Title ID so you can check it is the right one.

## 2. Generate the C++ from the game

Build the host code generator once, then translate the game and apply the post-generation passes:

```powershell
. tools/win/env.ps1
cmake -S sdk -B out/host -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build out/host --target rexglue
powershell -NoProfile -ExecutionPolicy Bypass -File tools/codegen.ps1 -Flavor optimised
python tools/direct_calls.py --redo
python tools/localize_native.py --bulk app/src/cpu/hot/localized_bulk.txt
python tools/near_exact.py --gen app/generated/default --hot app/generated/hot
```

The output goes to `app/generated/`, which is never committed.

## 3. Build the Switch NRO

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File tools/win/build_switch.ps1 -Jobs 4 -LtoJobs 4 -Pgo use -NoNvk -Reconfigure
python tools/check_switch_build.py --game wwe2k14
```

This writes `out/nx/sa2.nro`. `-Pgo use` uses the profile in `pgo/`, which holds only counts of which code ran, no game
code. The release is configured with `WWE_NX_XER_SO_ZERO=ON` and `WWE_NX_NO_TRAPS=ON` (see `tools/near_exact.py`).

## 4. Lay out the SD card

```text
sdmc:/switch/wwe2k14-nx/
    wwe2k14-nx.nro     out/nx/sa2.nro, renamed
    wwe2k14.toml       app/sa2_switch.toml (the player's settings)
    game_root/         every file of the disc
```

`tools/win/package_wwe2k14.sh <folder>` copies the NRO and the settings. Start it through a Sphaira forwarder
(Address Space 39-bit) so it gets all four CPU cores; see the README.

## PC build

The same code runs on Windows with the Vulkan renderer. That's how changes are checked before a console build:

```powershell
cmake -S app -B out/pc -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build out/pc
out/pc/sa2.exe --game_data_root="<your disc image>.iso"
```

## Installer page

`installer/` is the release's web installer. `node --test installer/tests/*.test.js` runs its tests; set `WWE_ISO` to
your disc image to include the real-disc test. `.github/workflows/installer.yml` publishes it to GitHub Pages with each
release, through `tools/installer_site.py`.
