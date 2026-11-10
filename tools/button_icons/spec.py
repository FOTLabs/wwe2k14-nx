"""Which textures get Switch button icons, and where: layout only (sizes, rectangles, hashes), no game data.

Found with wwe2k14_tex_dump_dds (PC, 2026-11-09): the game draws its button prompts from one 512 x 512 BC3 atlas of
glyphs on a 64 x 44 grid (menu prompts such as "(A) ACCEPT", in pac/menu). Each entry below is the box a glyph
fills in it (x0, y0, x1, y1, inclusive, in texels) and the icon drawn there, for both sets:

  position: by where the button sits, as the controls go with input_xbox_layout on (the Xbox A, the bottom
            button, is the Switch B, the bottom one; Xbox B -> A, X -> Y, Y -> X);
  letter:   by the letter printed on it (Xbox A -> Switch A).

Only the face buttons differ between the two. LB/RB -> L/R, LT/RT -> ZL/ZR, Back/Start -> -/+, LS/RS -> the
sticks, the D-pad -> the four direction buttons.

The patch is the box grown to 4-texel blocks (BC3); everything in it outside the icon becomes transparent, as it
is in the atlas.
"""

# (x0, y0, x1, y1, position icon, letter icon)
BUTTON_ATLAS_GLYPHS = [
    # Face buttons: X Y B A.
    (3, 1, 40, 38, "Y", "X"),
    (67, 1, 104, 38, "X", "Y"),
    (131, 1, 168, 38, "A", "B"),
    (195, 1, 232, 38, "B", "A"),
    # The sticks, and the sticks pushed in.
    (4, 44, 43, 83, "LSTICK", None),
    (68, 44, 107, 83, "RSTICK", None),
    (132, 44, 171, 83, "LSTICK_PRESS", None),
    (196, 44, 235, 83, "RSTICK_PRESS", None),
    # The D-pad: up, down, left, right; up-down, left-right, the upper and the lower diagonals; at rest.
    (4, 90, 39, 125, "DPAD_U", None),
    (68, 90, 103, 125, "DPAD_D", None),
    (132, 90, 167, 125, "DPAD_L", None),
    (196, 90, 231, 125, "DPAD_R", None),
    (4, 134, 39, 169, "DPAD_U+D", None),
    (68, 134, 103, 169, "DPAD_L+R", None),
    (132, 134, 167, 169, "DPAD_UL+UR", None),
    (196, 134, 231, 169, "DPAD_DL+DR", None),
    (68, 266, 103, 301, "DPAD", None),
    # Shoulders, triggers, Back and Start.
    (4, 184, 57, 207, "L", None),
    (80, 184, 133, 207, "R", None),
    (4, 220, 27, 259, "ZL", None),
    (80, 220, 107, 259, "ZR", None),
    (156, 180, 195, 211, "MINUS", None),
    (156, 224, 195, 255, "PLUS", None),
    # The left stick moved: up, down, left; right, up-down, left-right; all four, the upper and lower diagonals.
    (260, 0, 299, 39, "LSTICK_U", None),
    (324, 0, 363, 39, "LSTICK_D", None),
    (388, 0, 427, 39, "LSTICK_L", None),
    (260, 44, 299, 83, "LSTICK_R", None),
    (324, 44, 363, 83, "LSTICK_U+D", None),
    (388, 44, 427, 83, "LSTICK_L+R", None),
    (260, 88, 299, 127, "LSTICK_U+D+L+R", None),
    (324, 88, 363, 127, "LSTICK_UL+UR", None),
    (388, 88, 427, 127, "LSTICK_DL+DR", None),
    # The right stick moved: up, down, left; right, up-down, left-right; all four, up-left-right, left-right-down.
    (260, 132, 299, 171, "RSTICK_U", None),
    (324, 132, 363, 171, "RSTICK_D", None),
    (388, 132, 429, 171, "RSTICK_L", None),
    (260, 176, 301, 215, "RSTICK_R", None),
    (324, 176, 363, 215, "RSTICK_U+D", None),
    (388, 176, 431, 215, "RSTICK_L+R", None),
    (260, 220, 303, 259, "RSTICK_U+D+L+R", None),
    (324, 220, 367, 259, "RSTICK_U+L+R", None),
    (388, 220, 431, 259, "RSTICK_L+R+D", None),
]


def _patches(glyphs):
    out = []
    for x0, y0, x1, y1, pos, let in glyphs:
        px0, py0 = x0 // 4 * 4, y0 // 4 * 4
        px1, py1 = (x1 + 4) // 4 * 4, (y1 + 4) // 4 * 4  # exclusive, block-aligned
        out.append({
            "x": px0, "y": py0, "w": px1 - px0, "h": py1 - py0,
            "icon_box": (x0 - px0, y0 - py0, x1 - x0 + 1, y1 - y0 + 1),
            "position": pos, "letter": let or pos,
            "premultiplied": True,
        })
    return out


# A second glyph atlas in pac/menu/fontHD.pac (256 x 512 BC3, another font's button glyphs): the left block of
# the first one on the same grid (face buttons one texel smaller), plus RS left-right and up-down below it.
BUTTON_ATLAS2_GLYPHS = [
    (4, 2, 39, 37, "Y", "X"),
    (68, 2, 103, 37, "X", "Y"),
    (132, 2, 167, 37, "A", "B"),
    (196, 2, 231, 37, "B", "A"),
] + [g for g in BUTTON_ATLAS_GLYPHS if g[2] < 256 and g[1] >= 44] + [
    (4, 308, 47, 347, "RSTICK_L+R", None),
    (68, 308, 107, 347, "RSTICK_U+D", None),
]

# The controller pictures beside each player's slot at character select (128 x 64 BC3): the 360 pad (white, a
# human player) and its dark outline (the computer). Box: the picture in the texture.
CONTROLLER_PICTURES = [
    (0x3770907A37E93150, (25, 4, 102, 59), "PRO_CONTROLLER_WHITE", "player's controller (white Xbox 360 pad)"),
    (0x1AC1809D6F744DBE, (22, 1, 105, 62), "PRO_CONTROLLER_BLACK", "computer's controller (dark pad outline)"),
]

TEXTURES = [
    {
        "what": "button glyph atlas (menu prompts), 512x512 BC3",
        "hash": 0xAA3341F6B09A3B35,
        "width": 512, "height": 512, "format": "bc3",
        "patches": _patches(BUTTON_ATLAS_GLYPHS),
    },
    {
        "what": "second button glyph atlas (another font's prompts), 256x512 BC3",
        "hash": 0xB7CC925013AE3823,
        "width": 256, "height": 512, "format": "bc3",
        "patches": _patches(BUTTON_ATLAS2_GLYPHS),
    },
]

for _hash, (_x0, _y0, _x1, _y1), _icon, _what in CONTROLLER_PICTURES:
    TEXTURES.append({
        "what": _what + ", 128x64 BC3",
        "hash": _hash, "width": 128, "height": 64, "format": "bc3",
        "patches": _patches([(_x0, _y0, _x1, _y1, _icon, None)]),
    })
