# x360-switch

A framework for porting Xbox 360 games to the Nintendo Switch with static recompilation, and a work-in-progress port of
**WWE 2K14** (Yuke's, 2013) as its first game. You need your own copy of the game: nothing made from it is in this
repository.

**State:** bring-up. It has not yet booted, on the PC or on a console.

The base is [sa2-nx](https://github.com/ChanseyIsTheBest/sa2-nx), with WWE's function boundaries from
[wwe2k14-recomp](https://github.com/Jarrodfeng/wwe2k14-recomp). `THIRD_PARTY_NOTICES.md` lists everything it derives from.
The files in `docs/` other than those below are sa2-nx's own notes and still describe Sonic Adventure 2.

- [games/wwe2k14/README.md](games/wwe2k14/README.md): the game, why this base, the state of the first boot.
- [docs/ufc3-optimisations.md](docs/ufc3-optimisations.md): what the UFC 3 port has that this base lacks.

## License

GPL-3.0 (`LICENSE`), with the exceptions in `THIRD_PARTY_NOTICES.md`.
