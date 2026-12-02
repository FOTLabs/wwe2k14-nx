#!/usr/bin/env python3
"""Makes app/src/renut_engine/gpu/render/texture_replace_data.inc: WWE 2K14's button prompts as Switch buttons.

    python tools/button_icons/make_icons.py            write the .inc
    python tools/button_icons/make_icons.py --preview out.png   also a preview sheet of every patch (both sets)

The art is ours (icons.py: shapes and strokes drawn by code). The game's textures are never read here: spec.py names
each texture by its content hash (from wwe2k14_tex_dump_dds), its size and host format, and the rectangles of it that
get an icon. The rest of a texture stays the game's at run time (texture_replace.cpp patches only the rectangles).
"""
import argparse
import os
import sys

import numpy as np
from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import icons  # noqa: E402
import pack  # noqa: E402
import pad  # noqa: E402
import spec  # noqa: E402

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
OUT = os.path.join(ROOT, "app", "src", "renut_engine", "gpu", "render", "texture_replace_data.inc")

HOST = {"bc1": "BC1_UNORM", "bc2": "BC2_UNORM", "bc3": "BC3_UNORM", "rgba8": "R8G8B8A8_UNORM"}


# --- Block encoders ---------------------------------------------------------------------------------------------

def to565(c):
    c = np.clip(np.round(c), 0, 255).astype(np.int32)
    return ((c[..., 0] >> 3) << 11) | ((c[..., 1] >> 2) << 5) | (c[..., 2] >> 3)


def from565(v):
    r = (v >> 11) & 31
    g = (v >> 5) & 63
    b = v & 31
    return np.stack([(r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2)], -1).astype(np.float64)


def encode_color_block(px, alpha_mask, bc1_alpha):
    """px: 16x3 floats; returns 8 bytes (BC1 colour block). Transparent texels (bc1_alpha) use index 3."""
    use = px[alpha_mask] if alpha_mask.any() else px
    mean = use.mean(0)
    cov = np.cov((use - mean).T) if len(use) > 1 else np.zeros((3, 3))
    axis = np.linalg.eigh(cov)[1][:, -1] if np.any(cov) else np.array([1.0, 1.0, 1.0]) / np.sqrt(3)
    t = (use - mean) @ axis
    c0 = mean + axis * t.max()
    c1 = mean + axis * t.min()
    best = None
    # Try the fitted ends and a few insets; keep the least squared error.
    for inset in (0.0, 0.03, 0.06):
        a = c0 - (c0 - c1) * inset
        b = c1 + (c0 - c1) * inset
        e0, e1 = int(to565(a)), int(to565(b))
        four = not bc1_alpha
        if four and e0 < e1:
            e0, e1 = e1, e0
        if four and e0 == e1:
            if e0 > 0:
                e1 = e0 - 1
            else:
                e0 = 1
        if not four and e0 > e1:
            e0, e1 = e1, e0
        p0, p1 = from565(np.array(e0)), from565(np.array(e1))
        if four:
            pal = np.stack([p0, p1, (2 * p0 + p1) / 3, (p0 + 2 * p1) / 3])
        else:
            pal = np.stack([p0, p1, (p0 + p1) / 2, np.zeros(3)])
        d = ((px[:, None, :] - pal[None, :, :]) ** 2).sum(-1)
        if not four:
            d[:, 3] = np.inf
        idx = d.argmin(1)
        if not four:
            idx[~alpha_mask] = 3
        err = d[np.arange(16), idx][alpha_mask].sum() if alpha_mask.any() else 0
        if best is None or err < best[0]:
            best = (err, e0, e1, idx)
    _, e0, e1, idx = best
    bits = 0
    for i in range(16):
        bits |= int(idx[i]) << (2 * i)
    return e0.to_bytes(2, "little") + e1.to_bytes(2, "little") + bits.to_bytes(4, "little")


def encode_bc3_alpha(a):
    lo, hi = float(a.min()), float(a.max())
    if hi == lo:
        a0, a1 = int(hi), int(lo)
        idx = np.zeros(16, np.int64)
        if a0 == a1:
            return bytes([a0, a1]) + bytes(6)
    a0, a1 = int(round(hi)), int(round(lo))  # a0 > a1: eight levels
    pal = np.array([a0, a1] + [((7 - i) * a0 + i * a1) / 7 for i in range(1, 7)])
    idx = np.abs(a[:, None] - pal[None, :]).argmin(1)
    bits = 0
    for i in range(16):
        bits |= int(idx[i]) << (3 * i)
    return bytes([a0, a1]) + bits.to_bytes(6, "little")


def encode(img, fmt):
    """RGBA image (size multiple of 4 for BC) -> packed host blocks, row-major."""
    a = np.asarray(img.convert("RGBA")).astype(np.float64)
    h, w = a.shape[:2]
    if fmt == "rgba8":
        return np.clip(np.round(a), 0, 255).astype(np.uint8).tobytes()
    out = bytearray()
    for by in range(0, h, 4):
        for bx in range(0, w, 4):
            blk = a[by:by + 4, bx:bx + 4].reshape(16, 4)
            rgb, al = blk[:, :3], blk[:, 3]
            if fmt == "bc1":
                mask = al >= 128
                out += encode_color_block(rgb, mask, bc1_alpha=not mask.all())
            elif fmt == "bc2":
                q = np.clip(np.round(al / 17), 0, 15).astype(np.int64)
                bits = 0
                for i in range(16):
                    bits |= int(q[i]) << (4 * i)
                out += bits.to_bytes(8, "little") + encode_color_block(rgb, al > 0, False)
            else:
                out += encode_bc3_alpha(al) + encode_color_block(rgb, al > 0, False)
    return bytes(out)


# --- Spec -> patches -------------------------------------------------------------------------------------------

# Where the art comes from: our own drawing (icons.py), or Zacksly's pack (pack.py) when --pack is given.
SOURCE = {"pack": None, "style": "solid", "colour": "white"}


def icon_art(name, w, h):
    if SOURCE["pack"]:
        return pack.icon(SOURCE["pack"], SOURCE["style"], SOURCE["colour"], name, w, h)
    return icons.icon(name, w, h)


def pad_glyph(name, w, h):
    """A dark button glyph for the pad picture (the pack's full-solid black, or our own drawing darkened)."""
    if SOURCE["pack"]:
        return pack.icon(SOURCE["pack"], "full_solid", "black", name, w, h)
    img = icons.icon(name, w, h)
    arr = np.asarray(img).astype(np.float64)
    arr[..., :3] = 255 - arr[..., :3]
    return Image.fromarray(np.round(arr).astype(np.uint8), "RGBA")


def render_patch(p, which):
    """The RGBA art of one patch: transparent, with this set's icon in the patch's icon box."""
    name = p["position"] if which == "position" else p["letter"]
    ix, iy, iw, ih = p.get("icon_box", (0, 0, p["w"], p["h"]))
    img = Image.new("RGBA", (p["w"], p["h"]), (0, 0, 0, 0))
    if name.startswith("SWITCH_PAD:"):  # the Controls screen's pad, drawn whole (pad.py)
        img.alpha_composite(pad.draw(pad_glyph, name.split(":")[1], (p["x"], p["y"], p["x"] + p["w"], p["y"] + p["h"])))
    else:
        img.alpha_composite(icon_art(name, iw, ih), (ix, iy))
    if p.get("premultiplied"):
        arr = np.asarray(img).astype(np.float64)
        arr[..., :3] *= arr[..., 3:4] / 255.0
        img = Image.fromarray(np.round(arr).astype(np.uint8), "RGBA")
    return img


def c_bytes(name, data):
    lines = []
    for i in range(0, len(data), 24):
        lines.append("    " + ", ".join("0x%02X" % b for b in data[i:i + 24]) + ",")
    return "alignas(16) constexpr uint8_t %s[%d] = {\n%s\n};\n" % (name, len(data), "\n".join(lines))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--preview", help="write a preview sheet of every patch, both sets")
    ap.add_argument("--pack", help="the folder of Zacksly's Switch Button Icons and Controls (CC BY 3.0) to take "
                                   "the art from; without it, our own drawing (icons.py)")
    ap.add_argument("--style", default="solid", choices=sorted(pack.STYLES), help="the pack's style")
    ap.add_argument("--colour", default="white", choices=("white", "black"), help="the pack's colour")
    args = ap.parse_args()
    SOURCE.update(pack=args.pack, style=args.style, colour=args.colour)

    if args.pack:
        origin = ["// Art: \"Switch Button Icons and Controls\" by Zacksly (https://zacksly.itch.io), CC BY 3.0",
                  "// (http://creativecommons.org/licenses/by/3.0/), style %s, %s; changed: cropped, scaled to the" % (
                      args.style, args.colour),
                  "// game's glyph boxes, merged for combined directions and BC3-encoded."]
    else:
        origin = ["// Art: tools/button_icons/icons.py (our own vector art)."]
    out = ["// Generated by tools/button_icons/make_icons.py from tools/button_icons/spec.py: do not edit."] + origin + [
           "// The last entry is a sentinel (no texture is 0 x 0).", ""]
    entries = []
    previews = []
    for ti, tex in enumerate(spec.TEXTURES):
        fmt = tex["format"]
        bs = 1 if fmt == "rgba8" else 4
        patch_rows = []
        for pi, p in enumerate(tex["patches"]):
            assert p["x"] % bs == 0 and p["y"] % bs == 0 and p["w"] % bs == 0 and p["h"] % bs == 0, p
            datas = {}
            for which in ("position", "letter"):
                img = render_patch(p, which)
                previews.append(img)
                datas[which] = encode(img, fmt)
            pos = "kTex%d_%d_pos" % (ti, pi)
            out.append(c_bytes(pos, datas["position"]))
            let = pos
            if datas["letter"] != datas["position"]:
                let = "kTex%d_%d_let" % (ti, pi)
                out.append(c_bytes(let, datas["letter"]))
            patch_rows.append("    {%d, %d, %d, %d, %d, %s, %s},  // %s / %s" % (
                p.get("level", 0), p["x"] // bs, p["y"] // bs, p["w"] // bs, p["h"] // bs, pos, let,
                p["position"], p["letter"]))
        out.append("constexpr ReplacementPatch kTex%d_patches[] = {  // %s" % (ti, tex["what"]))
        out += patch_rows
        out.append("};\n")
        entries.append("    {0x%016XULL, %d, %d, plume::RenderFormat::%s, %d, kTex%d_patches}," % (
            tex["hash"], tex["width"], tex["height"], HOST[fmt], len(tex["patches"]), ti))
    out.append("constexpr TextureReplacement kTextureReplacements[] = {")
    out += entries
    out.append("    {0, 0, 0, plume::RenderFormat::UNKNOWN, 0, nullptr},")
    out.append("};")
    with open(OUT, "w", newline="\r\n") as f:
        f.write("\n".join(out) + "\n")
    print("wrote", OUT, len(spec.TEXTURES), "textures")
    if args.preview and previews:
        cell = max(max(i.size) for i in previews)
        cols = 8
        sheet = Image.new("RGBA", (cell * cols, cell * ((len(previews) + cols - 1) // cols)), (110, 20, 20, 255))
        for i, im in enumerate(previews):
            sheet.alpha_composite(im, ((i % cols) * cell, (i // cols) * cell))
        sheet.save(args.preview)
        print("preview", args.preview)


if __name__ == "__main__":
    main()
