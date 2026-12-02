# Switch button icons for WWE 2K14

The game's Xbox 360 button prompts (A/B/X/Y, LB/RB, LT/RT, Back/Start, the sticks, the D-pad) are shown as
Nintendo Switch buttons. The art built in is Zacksly's "Switch Button Icons and Controls"
(https://zacksly.itch.io/switch-button-icons-and-controls, CC BY 3.0; credited in THIRD_PARTY_NOTICES.md), style
"solid", white. The pack is not in the repository (download it; it is free); `icons.py` is our own drawn fallback,
used when no pack is given. No game data is in the repository.

## How it works

- The renderer (Renut) untiles and converts every texture level into a staging buffer before the GPU copies it
  (`app/src/renut_engine/gpu/render/textures.cpp`, `ReadLevel`). Right after that,
  `render/texture_replace.cpp` hashes level 0's staging rows with XXH3 (the same on the PC and the Switch) and, when
  the hash, size and host format name a built-in replacement, overwrites rectangles of the staging with our icons.
  The rest of the texture stays the game's. Only textures of a size some replacement has are hashed, so the cost
  elsewhere is a table lookup per upload.
- The prompts come from one 512 x 512 BC3 atlas of button glyphs on a 64 x 44 grid (hash `aa3341f6b09a3b35`, loaded
  with the menus). `spec.py` lists each glyph's box in it and the icon drawn there.
- `make_icons.py` takes each icon from the pack (`pack.py`: which of its PNGs make each prompt; two or three are
  merged for combined directions) or draws it (`icons.py`), fits it in the glyph's box, encodes BC3 blocks and
  writes `app/src/renut_engine/gpu/render/texture_replace_data.inc`. Run it after changing the art or the spec:

      python tools/button_icons/make_icons.py --pack "<folder>/Switch Button Icons and Controls" [--style solid|full_solid|outline] [--colour white|black]

  White reads on both the game's red banners and its dark screens; black disappears on the dark ones. At the size
  the game draws prompts (a 38-texel glyph at about 16 pixels), the thin outer ring of the "solid" style breaks up a
  little; "full_solid" has none.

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

LT/RT's boxes in the atlas are tall and narrow (24 x 40), so the pack's wide ZL/ZR tabs come out small there.

Other textures can be added using the dump the same way. The in-match HUD uses separate textures, not the menu
glyph atlas; matching that atlas alone does not cover gameplay prompts.

Since 2026-11-15 a BC3 texture whose face cells (the X/Y/B/A boxes of the grid above) show the Xbox blue, amber, red
and green gets the matching atlas's patches even when its hash differs from the PAC's copy (the second atlas,
`b7cc925013ae3823`, had never once matched by hash in any log). Every prompt texture is logged once at its first
upload: `[texreplace] prompt texture <hash> <w>x<h> <fmt> levels <n> page <p>: replaced yes (...)`, or `replaced NO`
for a BC2/BC3 texture up to 512 x 512 holding all four Xbox face colours that no table fits (dump that one).

Since 2026-11-16 (found on the PC with `wwe2k14_tex_dump_dds` during a match and on Pause > Controls):

- In-match prompts are single-button BC3 textures loaded when the prompt first shows, keyed by hash in `spec.py`
  `MATCH_PROMPTS`: the reversal RT pill (64x64), the LB pill (64x32), RS (32x32) and the green A ball (64x64). Only
  these four were seen; for a face-button prompt not seen yet (B, X, Y, or a copy with other bytes),
  `FaceIconByContent` in `texture_replace.cpp` takes any square 32/64 BC3 texture with clear corners and one Xbox face
  colour (a quarter of its blocks) and gives it the generic icon of that size and colour (`FACE_TAG` entries).
  Pills other than LB/RT (RB, LT) and other stick/D-pad prompts are not covered until their hashes are known.
- The Controls screen's 512x512 pad picture (`CONTROLS_PAD_HASH`): `pad.py` draws a Switch Pro-style controller from
  simple shapes over the 360 pad's rectangle (every control where the 360 pad has it, the callout lines redrawn, the
  face buttons lettered per set with the pack's full-solid black glyphs); also found by its face colours
  (`PadByLayout`). The callout labels are the game's text, not part of the picture.

Since 2026-11-22 the complete `game2dHD.pac` button-art audit adds 15 exact-hash replacements beyond the four
originally captured in a match:

- All four 32x32 face buttons used by comeback/QTE sequences, and all four 64x64 face buttons (including B for pin).
- The larger 128x64 LB ring-escape prompt and the other 64x32 LB copy.
- B and Y icons placed at the right of wider, otherwise transparent textures. Their placement is preserved so the
  game's UVs still select the icon.
- Both LS copies, the other RS copy, and the combined RB + Y tag-team prompt. Only its buttons change; the plus
  sign and spacing remain intact.

The archive was decompressed offline, then its BPE entries decoded and DDS level-0 bytes hashed with XXH3, exactly
as the runtime hashes staging rows. The original four hashes matched this extraction, confirming the byte layout.
The extracted game art is private diagnostic output, not part of this repository. Exact matches also avoid the
64x64 colour/shape fallback's inability to recognise the smaller and padded icons.

The colour/shape fallback also requires an opaque centre. The hollow green success and red failure rings used
by comeback/WrestleMania prompts share a face button's clear corners and coloured edge, but contain no letter.
They must remain unchanged; replacing them overlays a different letter on the correctly mapped button beneath.
