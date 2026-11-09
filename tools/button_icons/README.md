# Switch button icons for WWE 2K14

The game's Xbox 360 button prompts (A/B/X/Y, LB/RB, LT/RT, Back/Start, the sticks, the D-pad) are shown as
Nintendo Switch buttons. Everything here is our own art, drawn by code: no game data and no Nintendo artwork is in
the repository.

## How it works

- The renderer (Renut) untiles and converts every texture level into a staging buffer before the GPU copies it
  (`app/src/renut_engine/gpu/render/textures.cpp`, `ReadLevel`). Right after that,
  `render/texture_replace.cpp` hashes level 0's staging rows with XXH3 (the same on the PC and the Switch) and, when
  the hash, size and host format name a built-in replacement, overwrites rectangles of the staging with our icons.
  The rest of the texture stays the game's. Only textures of a size some replacement has are hashed, so the cost
  elsewhere is a table lookup per upload.
- The prompts come from one 512 x 512 BC3 atlas of button glyphs on a 64 x 44 grid (hash `aa3341f6b09a3b35`, loaded
  with the menus). `spec.py` lists each glyph's box in it and the icon drawn there.
- `make_icons.py` draws the icons (`icons.py`), encodes them as BC3 blocks and writes
  `app/src/renut_engine/gpu/render/texture_replace_data.inc`. Run it after changing the art or the spec:

      python tools/button_icons/make_icons.py [--preview sheet.png]

## Settings

| cvar | default | |
| --- | --- | --- |
| `wwe2k14_button_icons` | `auto` | `position`: by where the button sits (the Xbox A, the bottom button, shows as the Switch B; Xbox B -> A, X -> Y, Y -> X). `letter`: by the letter (Xbox A -> Switch A). `xbox`: the game's own prompts. `auto`: follows the controls, `input_xbox_layout` (on, the default: by position; off: by letter); by position on the PC. Read when the texture loads, so set it before starting. |
| `wwe2k14_tex_dump_dds` | `0` | Writes each distinct texture up to this many texels wide and high as `texdump_dds/<hash>_<w>x<h>_<fmt>.dds` beside the executable, to find the hash of another texture to replace. |

Only the face buttons differ between `position` and `letter`; LB/RB -> L/R, LT/RT -> ZL/ZR, Back/Start -> -/+,
LS/RS -> the sticks (pushed in: an arrow onto the stick), the D-pad -> the four direction buttons.

## Adding a texture

1. Run the PC build with `--sa2_renderer=renut --wwe2k14_tex_dump_dds=512` to a screen that shows it, find its
   `.dds` (the log line `[texreplace] dumped <hash>` names each one) and measure the glyph boxes from its alpha.
2. Add an entry to `TEXTURES` in `spec.py` (hash, size, format `bc1`/`bc2`/`bc3`/`rgba8`, boxes and icons) and
   run `make_icons.py`.

Not covered yet: any prompts drawn from other textures (in-match HUD prompts, other atlases) — find them with the
dump the same way.
