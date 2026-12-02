# WWE 2K14

The disc this port is made from: Title ID 545408B2, Media ID 0D94D1D2, version 0.0.0.2, entry `0x82262638`, image base
`0x82000000`. Its static libraries (D3D9, D3DX9, XAudio2, xboxkrnl) are all 2.0.21250. No title update is needed.

`config/` holds the code generator's inputs for this game: the function boundaries and jump tables
(`manifest_functions.toml`, `switch_tables.toml` and the `hints_*.toml` files). They come from
[wwe2k14-recomp](https://github.com/Jarrodfeng/wwe2k14-recomp) by Jarrodfeng (`LICENSE.jarrodfeng`).

See [docs/building.md](../../docs/building.md) to build.
