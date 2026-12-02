# wwe2k14-nx

An unofficial native Nintendo Switch port of the Xbox 360 version of **WWE 2K14** (Yuke's, 2013), made by static
recompilation with ReXGlue and drawn natively with deko3d. No emulator.

**You need your own copy of the game: the Xbox 360 USA/Europe disc,** `WWE 2K14 (USA, Europe) (En,Fr,De,Es,It)` (Title ID 545408B2, Media ID 0D94D1D2), the version the port is recompiled from and tested with. Nothing made from it is in this repository or in the releases: no game files,
no code generated from `default.xex`, no shaders made from it.

## Play

1. Get the newest release from [Releases](https://github.com/FOTLabs/wwe2k14-nx/releases).
2. Make the game folder with the **[installer page](https://fotlabs.github.io/wwe2k14-nx/)**. It reads your Xbox 360
   disc image in the browser (nothing is uploaded) and writes `switch/wwe2k14-nx/` to the microSD card.
3. Launch through a title override (hold R while starting a game) for full memory.

The release's `README.txt` has the manual steps.

## Build

See [games/wwe2k14/README.md](games/wwe2k14/README.md) for building, and [docs/wwe2k14_cpu_resume.md](docs/wwe2k14_cpu_resume.md)
for the performance work and the rebuild steps. The installer page lives in [`installer/`](installer/). To test it, run
`node --test installer/tests/*.test.js`, or set `WWE_ISO=<disc image>` to include the real disc.

The base is [sa2-nx](https://github.com/ChanseyIsTheBest/sa2-nx) and
[renut_nx_ultimate_base](https://github.com/ChanseyIsTheBest/renut_nx_ultimate_base) (ChanseyIsTheBest). WWE's function
boundaries come from [wwe2k14-recomp](https://github.com/Jarrodfeng/wwe2k14-recomp). The files in `docs/` not linked here are
notes inherited from the base.

## Disclaimer

This is an unofficial fan project, not affiliated with or endorsed by World Wrestling Entertainment, Take-Two
Interactive / 2K, Yuke's, Nintendo or Microsoft. WWE and WWE 2K14 are trademarks of World Wrestling Entertainment, LLC;
all trademarks belong to their owners. Running homebrew needs custom firmware; use it at your own risk.

## License

GPL-3.0 (`LICENSE`), with the exceptions and credits in `THIRD_PARTY_NOTICES.md`. No warranty.
