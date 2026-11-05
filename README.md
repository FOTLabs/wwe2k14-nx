# x360-switch

A framework for porting Xbox 360 games to the Nintendo Switch with static recompilation, and a work-in-progress port of
**WWE 2K14** (Yuke's, 2013) as its first game. You need your own copy of the game: nothing made from it is in this
repository.

**State:** bring-up. It is not yet shown to boot on the PC, and it has never run on a console.

The base is [kameo-nx](https://github.com/ChanseyIsTheBest/kameo-nx), imported whole in the first commit, with WWE's
function boundaries from [wwe2k14-recomp](https://github.com/Jarrodfeng/wwe2k14-recomp). `THIRD_PARTY_NOTICES.md` lists
everything it derives from. `docs/kameo-notes.md` and `docs/building.md` are the base's own notes and still describe Kameo.

- [games/wwe2k14/README.md](games/wwe2k14/README.md): the game, the state of the first boot, how to run it.
- [docs/ufc3-optimisations.md](docs/ufc3-optimisations.md): what the UFC 3 port has that this base lacks.

## License

GPL-3.0 (`LICENSE`), with the exceptions in `THIRD_PARTY_NOTICES.md`.
