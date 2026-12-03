# wwe2k14-nx

An unofficial native Nintendo Switch port of the Xbox 360 version of **WWE 2K14** (Yuke's, 2013), made by static
recompilation with ReXGlue and drawn natively with deko3d. No emulator.

**You need your own copy of the game: the Xbox 360 USA/Europe disc,** `WWE 2K14 (USA, Europe) (En,Fr,De,Es,It)` (Title ID 545408B2, Media ID 0D94D1D2), the version the port was made from and tested with. No game files, or anything made from them, are in this repository
or in the releases.

## Play

Needs Atmosphère and [Sphaira](https://github.com/ITotalJustice/sphaira).

1. Get the newest release from [Releases](https://github.com/FOTLabs/wwe2k14-nx/releases).
2. Make the game folder with the **[installer page](https://fotlabs.github.io/wwe2k14-nx/)**. It reads your Xbox 360
   disc image in the browser (nothing is uploaded) and writes `switch/wwe2k14-nx/` to the microSD card.
3. In Sphaira, find WWE 2K14, press X for Options, choose Install Forwarder, set Address Space to 39-bit, choose
   Create Forwarder, then start the game from the Home Screen. Start it through the forwarder: that is how it gets all
   four CPU cores (a title takeover can't).

The release's `README.txt` has the manual steps.

## Build

See [docs/building.md](docs/building.md). The installer page lives in [`installer/`](installer/).

More on how the port works:

- [HD rumble](docs/rumble.md): how the game's vibration maps to the Joy-Con's HD rumble, and its settings.
- [The deko3d renderer](docs/deko3d-renderer-guide.md): making a deko3d renderer for a ReXGlue Switch port, step by step.
- [Enhancements](docs/enhancements.md): every performance change, its setting and what it measured.
- [CPU optimisation rounds](docs/cpu-rounds.md): the CPU work the port builds on, how each change was found and checked.

The base is [sa2-nx](https://github.com/ChanseyIsTheBest/sa2-nx) and
[renut_nx_ultimate_base](https://github.com/ChanseyIsTheBest/renut_nx_ultimate_base) (ChanseyIsTheBest). WWE's function
boundaries come from [wwe2k14-recomp](https://github.com/Jarrodfeng/wwe2k14-recomp).

## Disclaimer

This is an unofficial fan project, not affiliated with or endorsed by World Wrestling Entertainment, Take-Two
Interactive / 2K, Yuke's, Nintendo or Microsoft. WWE and WWE 2K14 are trademarks of World Wrestling Entertainment, LLC;
all trademarks belong to their owners. Running homebrew needs custom firmware; use it at your own risk.

## License

GPL-3.0 (`LICENSE`), with the exceptions and credits in `THIRD_PARTY_NOTICES.md`. No warranty.
