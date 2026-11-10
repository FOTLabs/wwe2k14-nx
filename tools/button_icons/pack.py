"""Icons from Zacksly's "Switch Button Icons and Controls" (https://zacksly.itch.io, CC BY 3.0).

The pack is not in the repository: download it and give its folder to make_icons.py with --pack. Each of our icon
names maps to one or more of its PNGs; several are merged (the brightest alpha wins) for prompts the pack has no
single picture of (two D-pad directions at once, three stick directions). Changes made to the pack's art: cropped,
scaled to the game's glyph boxes and BC3-encoded.

    icon(pack_dir, style, colour, name, w, h) -> PIL.Image (RGBA, w x h), the picture fitted in the middle
"""
import os

import numpy as np
from PIL import Image

STYLES = {"solid": "Buttons Solid", "full_solid": "Buttons Full Solid", "outline": "Buttons Outline"}

_STICK_DIRS = {"U": "Up", "D": "Down", "L": "Left", "R": "Right", "U+D": "Up-Down", "L+R": "Left-Right",
               "U+D+L+R": "All"}
_DPAD_DIRS = {"U": "Up", "D": "Down", "L": "Left", "R": "Right"}


def files_for(name):
    """The pack's pictures (file stems) that make up one of our icon names."""
    simple = {"A": ["A"], "B": ["B"], "X": ["X"], "Y": ["Y"], "L": ["L"], "R": ["R"], "ZL": ["ZL"], "ZR": ["ZR"],
              "PLUS": ["Plus"], "MINUS": ["Minus"], "HOME": ["Home"], "LSTICK": ["Left Stick"],
              "RSTICK": ["Right Stick"], "DPAD": ["Pro D-Pad"]}
    if name in simple:
        return simple[name]
    base, _, dirs = name.partition("_")
    if base in ("LSTICK", "RSTICK"):
        side = "Left Stick" if base == "LSTICK" else "Right Stick"
        if dirs == "PRESS":
            return [side + " Click"]
        if dirs in _STICK_DIRS:
            return [side + " " + _STICK_DIRS[dirs]]
        parts = dirs.split("+")
        if parts in (["UL", "UR"], ["DL", "DR"]):  # the upper / lower diagonals: up (down) and both sides
            parts = [parts[0][0], "L", "R"]
        return [side + " " + _STICK_DIRS[p] for p in parts]
    if base == "DPAD":
        parts = dirs.split("+")
        if parts in (["UL", "UR"], ["DL", "DR"]):
            parts = [parts[0][0], "L", "R"]
        return ["Pro D-Pad " + _DPAD_DIRS[p] for p in parts]
    raise KeyError(name)


_cache = {}


def _load(path):
    if path not in _cache:
        _cache[path] = np.asarray(Image.open(path).convert("RGBA")).astype(np.float64)
    return _cache[path]


# Controller pictures (not button prompts): the pack's Pro Controller drawings, whatever the style.
PICTURES = {
    "PRO_CONTROLLER_WHITE": "Controller Images/Pro Controller/Solid/Pro Controller Solid White 4k.png",
    "PRO_CONTROLLER_BLACK": "Controller Images/Pro Controller/Solid/Pro Controller Solid Black 4k.png",
}


def icon(pack_dir, style, colour, name, w, h):
    if name in PICTURES:
        layers = [_load(os.path.join(pack_dir, PICTURES[name]))]
    else:
        folder = os.path.join(pack_dir, STYLES[style], colour.capitalize(), "512w")
        layers = [_load(os.path.join(folder, stem + ".png")) for stem in files_for(name)]
    arr = layers[0].copy()
    for other in layers[1:]:  # merge: keep the more opaque texel
        take = other[..., 3] > arr[..., 3]
        arr[take] = other[take]
    # Crop to the picture, then scale it into the box keeping its shape, in premultiplied alpha (no dark fringes).
    ys, xs = np.nonzero(arr[..., 3] > 0)
    arr = arr[ys.min():ys.max() + 1, xs.min():xs.max() + 1]
    pm = arr.copy()
    pm[..., :3] *= pm[..., 3:4] / 255.0
    src = Image.fromarray(np.round(pm).astype(np.uint8), "RGBA")
    scale = min(w / src.width, h / src.height)
    tw, th = max(1, round(src.width * scale)), max(1, round(src.height * scale))
    small = np.asarray(src.resize((tw, th), Image.LANCZOS)).astype(np.float64)
    a = small[..., 3:4]
    small[..., :3] = np.where(a > 0, small[..., :3] * 255.0 / np.maximum(a, 1), 0)  # back to straight alpha
    out = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    out.paste(Image.fromarray(np.clip(np.round(small), 0, 255).astype(np.uint8), "RGBA"), ((w - tw) // 2, (h - th) // 2))
    return out
