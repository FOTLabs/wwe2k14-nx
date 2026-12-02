"""The Controls screen's pad picture: the icon pack's Switch in handheld mode, with the game's callouts.

The game's picture (spec.py CONTROLS_PAD, 512 x 512 BC3) is a white Xbox 360 pad with red callout lines running
from the texture's edges (where the game writes the labels) to each control. Over the same rectangle this puts the
handheld-mode Switch of Zacksly's "Switch Button Icons and Controls" (the pack the prompts come from, CC BY 3.0:
"Controller Images/Handheld Mode/Solid/Handheld Solid White 4k.png", white like the game's pad), scaled down, and
redraws the callout segments inside the rectangle so each lands on its Switch control (by position: the 360 Y, top,
is the Switch X ...). Only coordinates are taken from the game's picture (measured from a dump); no game pixels.

    draw(glyph, which, rect) -> PIL.Image (RGBA, the rectangle's size)

glyph is make_icons.pad_glyph; the pack's folder is read from make_icons' SOURCE (the pad needs --pack).
"""
import os

import numpy as np
from PIL import Image, ImageDraw

SS = 4  # supersampling of the callout lines
LINE = (189, 28, 33, 255)  # the callouts' red

PICTURE = "Controller Images/Handheld Mode/Solid/Handheld Solid White 4k.png"
CROP = (947, 603, 3158, 1555)  # the console in the 4096 x 2160 picture (its alpha's bounds)
PLACE_X, PLACE_Y, PLACE_W = 90, 170, 360  # where the console goes in the texture (left, top, width)

# Controls in the pack's picture (4k pixels), measured from it.
SRC = {
    "lstick": (1106, 845), "dpad_r": (1178, 1106),
    "X": (3000, 783), "A": (3072, 850), "B": (3000, 922), "Y": (2924, 850),
}


def to_tex(p):
    s = PLACE_W / (CROP[2] - CROP[0])
    return (PLACE_X + (p[0] - CROP[0]) * s, PLACE_Y + (p[1] - CROP[1]) * s)


# The callout segments inside the pad's rectangle (polylines, texture coordinates, 2 texels wide). Each starts where
# the game's line crosses the rectangle's edge and ends on the control's rim.
CALLOUTS = [
    [(159, 116), (159, 240), (134, 252)],                    # Taunt: D-pad -> the direction buttons
    [(375.5, 116), (375.5, 140), (410, 171)],                # Limb Targeting: RB -> R (top of the right Joy-Con)
    [(412.3, 116), (434, 171)],                              # Reversal: RT -> ZR (its outer top)
    [(452, 148.5), (426, 194.5)],                            # Signature: Y (top) -> X
    [(452, 210.5), (441, 210.5)],                            # Irish Whip: B (right) -> A
    [(452, 258.5), (445, 258.5), (445, 235), (428, 225)],    # Grapple: A (bottom) -> B
    [(452, 306.5), (405, 306.5), (405, 218), (408, 214.5)],  # Strike: X (left) -> Y
    [(88, 207), (105, 207)],                                 # Run: left stick
]

# The letter set (Xbox A -> Switch A ...) relabels the face buttons in place so the callouts still fit.
LETTER_RELABEL = {"X": "Y", "A": "B", "B": "A", "Y": "X"}


def _pack_dir(glyph):
    src = getattr(glyph, "__globals__", {}).get("SOURCE") or {}
    d = src.get("pack")
    if not d:
        raise SystemExit("pad.py: the Controls screen pad needs the icon pack (make_icons.py --pack <folder>)")
    return d


def draw(glyph, which, rect):
    x0, y0, x1, y1 = rect  # exclusive right/bottom
    pack_dir = _pack_dir(glyph)
    src = Image.open(os.path.join(pack_dir, PICTURE)).convert("RGBA").crop(CROP)
    # Scale in premultiplied alpha (no dark fringes), then back.
    pm = np.asarray(src).astype(np.float64)
    pm[..., :3] *= pm[..., 3:4] / 255.0
    w = PLACE_W
    h = round(src.height * w / src.width)
    pm = np.asarray(Image.fromarray(np.round(pm).astype(np.uint8), "RGBA").resize((w, h), Image.LANCZOS)).astype(
        np.float64)
    a = pm[..., 3:4]
    pm[..., :3] = np.where(a > 0, pm[..., :3] * 255.0 / np.maximum(a, 1), 0)
    console = Image.fromarray(np.clip(np.round(pm), 0, 255).astype(np.uint8), "RGBA")

    img = Image.new("RGBA", (512, 512), (0, 0, 0, 0))
    img.alpha_composite(console, (PLACE_X, PLACE_Y))

    if which == "letter":  # the pack's outlined letters, on white discs over the drawn ones
        for pos, name in LETTER_RELABEL.items():
            cx, cy = to_tex(SRC[pos])
            size = 12
            disc = Image.new("RGBA", (size * 4, size * 4), (0, 0, 0, 0))
            ImageDraw.Draw(disc).ellipse((0, 0, size * 4 - 1, size * 4 - 1), fill=(255, 255, 255, 255))
            disc = disc.resize((size, size), Image.LANCZOS)
            at = (round(cx - size / 2), round(cy - size / 2))
            img.alpha_composite(disc, at)
            img.alpha_composite(glyph(name, size, size), at)

    lines = Image.new("RGBA", (512 * SS, 512 * SS), (0, 0, 0, 0))
    d = ImageDraw.Draw(lines)
    for line in CALLOUTS:
        d.line([(x * SS, y * SS) for x, y in line], fill=LINE, width=2 * SS, joint="curve")
    img.alpha_composite(lines.resize((512, 512), Image.LANCZOS))
    return img.crop((x0, y0, x1, y1))
