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

# In-match prompt icons (found on the PC, 2026-11-16, wwe2k14_tex_dump_dds during a match): each prompt is its own
# small BC3 texture (game2dHD.pac, loaded when the prompt first shows), not a font glyph. Box: the icon's opaque part.
#   (hash, width, height, box, position icon, letter icon, what)
MATCH_PROMPTS = [
    (0xD275F0006E24F9B0, 64, 64, (6, 16, 57, 47), "ZR", None, "reversal prompt (RT pill)"),
    (0x1CE45AA5563F79E4, 64, 32, (10, 4, 63, 27), "L", None, "LB pill prompt"),
    (0x22F5BFFB48B76A43, 32, 32, (0, 0, 31, 31), "RSTICK", None, "RS prompt"),
    (0x02BFE518733ED867, 64, 64, (1, 1, 62, 62), "B", "A", "A button prompt (green ball)"),
    # Full game2dHD.pac audit (2026-11-22): the HUD has several independent sizes/copies, not just the four
    # prompts seen in the original match capture. In particular pin uses B, ring escape uses the larger LB,
    # and comeback/QTE sequences use the 32x32 face buttons. Keep the original UV placement in padded textures.
    (0x07A92BF501E04D42, 128, 64, (8, 8, 117, 55), "L", None, "large LB prompt (ring escape)"),
    (0xA3DC3984692D81F0, 64, 32, (5, 4, 58, 27), "L", None, "centred LB prompt"),
    (0xFB69741D5026C8DF, 32, 32, (0, 0, 31, 31), "B", "A", "small A prompt (comeback/QTE)"),
    (0x69F972E055D05519, 32, 32, (0, 0, 31, 31), "A", "B", "small B prompt (comeback/QTE)"),
    (0x6128A2021B4B0555, 32, 32, (0, 0, 31, 31), "Y", "X", "small X prompt (comeback/QTE)"),
    (0x598C77743053E666, 32, 32, (0, 0, 31, 31), "X", "Y", "small Y prompt (comeback/QTE)"),
    (0x435213059033E1AB, 64, 64, (1, 1, 62, 62), "A", "B", "B button prompt (pin)"),
    (0x860D56C42D6AD08F, 64, 64, (1, 1, 62, 62), "Y", "X", "X button prompt"),
    (0x7DEE25787E933444, 64, 64, (1, 1, 62, 62), "X", "Y", "Y button prompt"),
    (0xA45D8FFF7812CC5B, 64, 32, (32, 0, 63, 31), "A", "B", "B prompt in right half of padded texture"),
    (0x9D28C49290A6AD17, 128, 32, (96, 0, 127, 31), "X", "Y", "Y prompt at right of padded texture"),
    (0x86DC088EB0A3DF63, 32, 32, (0, 0, 31, 31), "RSTICK", None, "alternate RS prompt"),
    (0x01DDC9A3209355D1, 32, 32, (0, 0, 31, 31), "LSTICK", None, "LS prompt"),
    (0x5A561DF739AF1A57, 32, 32, (0, 0, 31, 31), "LSTICK", None, "alternate LS prompt"),
]
for _hash, _w, _h, (_x0, _y0, _x1, _y1), _pos, _let, _what in MATCH_PROMPTS:
    TEXTURES.append({
        "what": "%s, %dx%d BC3" % (_what, _w, _h),
        "hash": _hash, "width": _w, "height": _h, "format": "bc3",
        "patches": _patches([(_x0, _y0, _x1, _y1, _pos, _let)]),
    })

# The tag-team prompt combines RB + Y in one texture. Replace both buttons independently; leave its plus sign
# (x 77..89) and spacing intact. Block alignment expands RB's patch only to x 16..71.
TEXTURES.append({
    "what": "combined RB + Y tag-team prompt, 128x32 BC3",
    "hash": 0x76DB366E13BDAEF4, "width": 128, "height": 32, "format": "bc3",
    "patches": _patches([(17, 4, 70, 27, "R", None), (96, 0, 127, 31, "X", "Y")]),
})

# Face-button prompt icons not seen yet (B, X, Y, or an A whose bytes differ): texture_replace.cpp's
# FaceIconByContent picks one of these for a 64x64 BC3 texture holding a ball (clear corners, opaque edge middles)
# of one Xbox face colour, whatever its hash (of ~900 dumped textures only the A ball passes; the red "F" finisher
# badge does not). Their "hash" is a tag, FACE_TAG | width << 24 | height << 8 | colour (1 green A, 2 red B, 3 blue
# X, 4 amber Y).
FACE_TAG = 0xFACE000000000000
_FACES = {1: ("B", "A"), 2: ("A", "B"), 3: ("Y", "X"), 4: ("X", "Y")}
for _size in (64,):
    for _hue, (_pos, _let) in _FACES.items():
        TEXTURES.append({
            "what": "any %dx%d face-button prompt of Xbox colour %d (by content)" % (_size, _size, _hue),
            "hash": FACE_TAG | _size << 24 | _size << 8 | _hue, "width": _size, "height": _size, "format": "bc3",
            "patches": _patches([(1, 1, _size - 2, _size - 2, _pos, _let)]),
        })

# The Controls screen's pad picture (pause menu > Controls; 512 x 512 BC3; a white 360 pad with red callout lines):
# the pad's rectangle shows the icon pack's handheld-mode Switch instead, callouts redrawn to its controls (pad.py).
# texture_replace.cpp's PadByLayout also finds it by the face buttons' colours at these places.
CONTROLS_PAD_HASH = 0x7E5850C1F6187F4F
CONTROLS_PAD_RECT = (88, 116, 452, 376)  # x0, y0, x1, y1 (exclusive), 4-texel aligned
TEXTURES.append({
    "what": "Controls screen pad picture (360 pad -> the pack's handheld Switch), 512x512 BC3",
    "hash": CONTROLS_PAD_HASH, "width": 512, "height": 512, "format": "bc3",
    "patches": [{
        "x": CONTROLS_PAD_RECT[0], "y": CONTROLS_PAD_RECT[1],
        "w": CONTROLS_PAD_RECT[2] - CONTROLS_PAD_RECT[0], "h": CONTROLS_PAD_RECT[3] - CONTROLS_PAD_RECT[1],
        "position": "SWITCH_PAD:position", "letter": "SWITCH_PAD:letter", "premultiplied": True,
    }],
})
