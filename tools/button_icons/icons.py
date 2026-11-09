"""Original vector art of Nintendo Switch style button icons, drawn from simple shapes (no font or image files).

Every icon is drawn at SS times its size with Pillow's ImageDraw and box-filtered down, which gives clean
anti-aliased edges at any size. Letters are our own strokes (lines and arcs), not a font.

    icon(name, w, h=None) -> PIL.Image (RGBA, w x h; square when h is None)

Round icons are drawn in the middle of a box that is not square; the shoulders and triggers fill theirs (L and R
as a wide tab, ZL and ZR as a tall one with the letters stacked when the box is taller than wide).

Names: A B X Y (face buttons), L R ZL ZR (shoulders, triggers), PLUS MINUS, LSTICK RSTICK (stick press),
LSTICK_ANY RSTICK_ANY (stick move), LSTICK_<dirs> RSTICK_<dirs> (the stick with arrows: dirs from U D L R and the
diagonals UL UR DL DR, joined by "+", e.g. LSTICK_U+D; LSTICK_PRESS: pushed in), DPAD DPAD_<dirs> (the same directions), HOME.
"""
import math

from PIL import Image, ImageDraw

SS = 8  # supersampling factor

# Palette: dark buttons with a light rim and white symbols, the look of the console's own prompts (our values).
BODY = (40, 42, 46, 255)
BODY_EDGE = (16, 17, 19, 255)
RIM = (210, 212, 216, 255)
INK = (255, 255, 255, 255)
SHADOW = (0, 0, 0, 110)
ACCENT = (255, 255, 255, 255)


class Canvas:
    """A w x h icon drawn in units of its height: y from 0 to 1, x from 0 to w / h (the aspect)."""

    def __init__(self, w, h=None):
        h = w if h is None else h
        self.size = (w, h)
        self.aspect = w / h
        self.n = h * SS
        self.img = Image.new("RGBA", (w * SS, h * SS), (0, 0, 0, 0))
        self.d = ImageDraw.Draw(self.img)

    def p(self, x, y):
        return (x * self.n, y * self.n)

    def w(self, v):
        return max(1, int(round(v * self.n)))

    def circle(self, cx, cy, r, fill=None, outline=None, width=0.0):
        box = [(cx - r) * self.n, (cy - r) * self.n, (cx + r) * self.n, (cy + r) * self.n]
        self.d.ellipse(box, fill=fill, outline=outline, width=self.w(width) if outline else 0)

    def rrect(self, x0, y0, x1, y1, r, fill=None, outline=None, width=0.0):
        self.d.rounded_rectangle([x0 * self.n, y0 * self.n, x1 * self.n, y1 * self.n], radius=r * self.n,
                                 fill=fill, outline=outline, width=self.w(width) if outline else 0)

    def poly(self, pts, fill):
        self.d.polygon([self.p(x, y) for x, y in pts], fill=fill)

    def line(self, pts, width, fill=INK):
        pts = [self.p(x, y) for x, y in pts]
        self.d.line(pts, fill=fill, width=self.w(width), joint="curve")
        r = self.w(width) / 2
        for x, y in pts:  # round caps and joins
            self.d.ellipse([x - r, y - r, x + r, y + r], fill=fill)

    def arc(self, cx, cy, rx, ry, a0, a1, width, fill=INK, steps=48):
        pts = []
        for i in range(steps + 1):
            a = math.radians(a0 + (a1 - a0) * i / steps)
            pts.append((cx + rx * math.cos(a), cy + ry * math.sin(a)))
        self.line(pts, width, fill)

    def result(self):
        return self.img.resize(self.size, Image.BOX)


# --- Letters: strokes in a cell (x, y = top left, w, h), stroke width t ------------------------------------------

def glyph(c, ch, x, y, w, h, t, fill=INK):
    """Draws one character of our stroke alphabet inside the cell."""
    i = t / 2  # keep strokes inside the cell
    L, R, T, B = x + i, x + w - i, y + i, y + h - i
    mx = (L + R) / 2
    my = (T + B) / 2
    if ch == "A":
        c.line([(L, B), (mx, T), (R, B)], t, fill)
        c.line([(L + (mx - L) * 0.42, T + (B - T) * 0.64), (R - (R - mx) * 0.42, T + (B - T) * 0.64)], t, fill)
    elif ch == "B":
        bowl = (R - L) * 0.42
        c.line([(L, T), (L, B)], t, fill)
        c.line([(L, T), (R - bowl - (R - L) * 0.06, T)], t, fill)
        c.line([(L, my), (R - bowl, my)], t, fill)
        c.line([(L, B), (R - bowl, B)], t, fill)
        top_r = (my - T) / 2
        bot_r = (B - my) / 2
        c.arc(R - bowl - (R - L) * 0.06, T + top_r, bowl - (R - L) * 0.0, top_r, -90, 90, t, fill)
        c.arc(R - bowl, my + bot_r, bowl, bot_r, -90, 90, t, fill)
    elif ch == "X":
        c.line([(L, T), (R, B)], t, fill)
        c.line([(R, T), (L, B)], t, fill)
    elif ch == "Y":
        c.line([(L, T), (mx, my)], t, fill)
        c.line([(R, T), (mx, my)], t, fill)
        c.line([(mx, my), (mx, B)], t, fill)
    elif ch == "L":
        c.line([(L, T), (L, B), (R, B)], t, fill)
    elif ch == "R":
        bowl_r = (my - T) / 2
        c.line([(L, B), (L, T), (R - bowl_r * 1.6, T)], t, fill)
        c.line([(L, my), (R - bowl_r * 1.6, my)], t, fill)
        c.arc(R - bowl_r * 1.6, T + bowl_r, bowl_r * 1.6, bowl_r, -90, 90, t, fill)
        c.line([(L + (R - L) * 0.45, my), (R, B)], t, fill)
    elif ch == "Z":
        c.line([(L, T), (R, T), (L, B), (R, B)], t, fill)
    elif ch == "+":
        c.line([(mx, T), (mx, B)], t, fill)
        c.line([(L, my), (R, my)], t, fill)
    elif ch == "-":
        c.line([(L, my), (R, my)], t, fill)
    else:
        raise ValueError(ch)


def text(c, s, cx, cy, h, t, fill=INK, aspect=0.72, gap=0.18):
    """Centres a short string of our letters on (cx, cy), cap height h."""
    w = h * aspect
    total = len(s) * w + (len(s) - 1) * w * gap
    x = cx - total / 2
    for ch in s:
        glyph(c, ch, x, cy - h / 2, w, h, t, fill)
        x += w * (1 + gap)


# --- Icons ----------------------------------------------------------------------------------------------------------
# Flat and white, the way Switch prompts are usually drawn: a ring around a solid disc with the letter cut out of
# it (the background shows through), white tabs for the shoulders, a white cross for the D-pad, chevrons for stick
# directions. Cut-outs are drawn with ERASE (ImageDraw writes RGBA values as they are, so this clears pixels).

WHITE = (255, 255, 255, 255)
ERASE = (0, 0, 0, 0)

# Ring style, in units of the icon: outer edge, gap, inner disc.
R_OUT, R_GAP, R_IN = 0.47, 0.405, 0.365


def ring_disc(c, cx=0.5, cy=0.5, scale=1.0):
    c.circle(cx, cy, R_OUT * scale, fill=WHITE)
    c.circle(cx, cy, R_GAP * scale, fill=ERASE)
    c.circle(cx, cy, R_IN * scale, fill=WHITE)


def face(ch):
    def draw(c):
        ring_disc(c)
        text(c, ch, 0.5, 0.5, 0.44, 0.12, fill=ERASE, aspect=0.76)
    return draw


def corner_rect(x0, y0, x1, y1, radii, steps=24):
    """Polygon of a rectangle with its own radius per corner (top left, top right, bottom right, bottom left)."""
    tl, tr, br, bl = radii
    pts = []
    for (cx, cy, r, a0) in ((x0 + tl, y0 + tl, tl, 180), (x1 - tr, y0 + tr, tr, 270),
                            (x1 - br, y1 - br, br, 0), (x0 + bl, y1 - bl, bl, 90)):
        for i in range(steps + 1):
            a = math.radians(a0 + 90 * i / steps)
            pts.append((cx + r * math.cos(a), cy + r * math.sin(a)))
    return pts


# Which top corner of each tab is the rounded one (the controller's outer edge for L and R; the triggers mirror it).
ROUND_LEFT = {"L": True, "R": False, "ZL": False, "ZR": True}


def shoulder(label):
    def draw(c):
        A = c.aspect
        left = ROUND_LEFT[label]
        trigger = label.startswith("Z")
        if A < 0.9:  # a tall box: the tab standing up, the letters stacked
            big, small = A * 0.5, A * 0.06
            radii = (big, small, small, small) if left else (small, big, small, small)
            c.poly(corner_rect(0.02, 0.02, A - 0.02, 0.98, radii), WHITE)
            w = A * 0.5
            t = A * 0.17
            if trigger:
                glyph(c, label[0], A / 2 - w / 2, 0.26, w, 0.25, t, ERASE)
                glyph(c, label[1], A / 2 - w / 2, 0.60, w, 0.25, t, ERASE)
            else:
                glyph(c, label, A / 2 - w / 2, 0.35, w, 0.36, t, ERASE)
            return
        if A > 1.2:  # a wide box: the tab fills it
            y0 = 0.02
            big, small = 0.62, 0.08
        else:
            y0 = 0.16 if trigger else 0.24
            big, small = 0.34, 0.04
        y1 = 1 - (0.02 if A > 1.2 else y0)
        radii = (big, small, small, small) if left else (small, big, small, small)
        c.poly(corner_rect(0.02, y0, A - 0.02, y1, radii), WHITE)
        h = (y1 - y0) * 0.56
        text(c, label, A / 2 + (0.03 if left else -0.03) * A, (y0 + y1) / 2 + 0.02, h, h * 0.26, fill=ERASE,
             aspect=0.7, gap=0.16)
    return draw


def plus_minus(sym):
    def draw(c):
        ring_disc(c)
        c.line([(0.28, 0.5), (0.72, 0.5)], 0.13, ERASE)
        if sym == "+":
            c.line([(0.5, 0.28), (0.5, 0.72)], 0.13, ERASE)
    return draw


DIRS = {"U": -90, "D": 90, "L": 180, "R": 0, "UL": -135, "UR": -45, "DL": 135, "DR": 45}


def chevron(c, ang_deg, dist, half, depth, width):
    """A chevron outside the stick pointing at 'ang_deg' (0 = right, 90 = down): its tip 'dist' from the centre."""
    a = math.radians(ang_deg)
    ux, uy = math.cos(a), math.sin(a)
    px, py = -uy, ux
    tip = (0.5 + ux * dist, 0.5 + uy * dist)
    b = dist - depth
    p1 = (0.5 + ux * b + px * half, 0.5 + uy * b + py * half)
    p2 = (0.5 + ux * b - px * half, 0.5 + uy * b - py * half)
    c.line([p1, tip, p2], width, WHITE)


def stick_dirs(label, dirs):
    def draw(c):
        if "PRESS" in dirs:
            # Pushed in: the stick seen from the side (a cap on a shaft) under an arrow pointing down.
            c.poly([(0.5, 0.25), (0.33, 0.05), (0.67, 0.05)], WHITE)
            c.poly(corner_rect(0.10, 0.30, 0.90, 0.50, (0.06, 0.06, 0.06, 0.06)), WHITE)
            c.poly(corner_rect(0.27, 0.46, 0.73, 0.96, (0.02, 0.02, 0.06, 0.06)), WHITE)
            glyph(c, label, 0.38, 0.56, 0.24, 0.32, 0.075, ERASE)
            return
        moving = [d for d in dirs if d]
        scale = 0.78 if moving else 1.0
        ring_disc(c, scale=scale)
        text(c, label, 0.5, 0.5, 0.44 * scale, 0.12 * scale, fill=ERASE, aspect=0.76)
        for d in moving:
            chevron(c, DIRS[d], 0.485, 0.16, 0.085, 0.05)
    return draw


def dpad(highlight=()):
    """The Pro Controller's cross. At rest it is solid white; with directions, an outline with those arms filled."""
    def draw(c):
        arm, t = 0.165, 0.055  # half the arm's width, the outline's width
        lo, hi = 0.5 - arm, 0.5 + arm
        boxes = {"U": (lo, 0.03, hi, lo), "D": (lo, hi, hi, 0.97), "L": (0.03, lo, lo, hi), "R": (hi, lo, 0.97, hi)}
        r = 0.05
        lit = set()
        for d in highlight:  # a diagonal lights the arms on both sides of it
            lit |= set(d)
        for (x0, y0, x1, y1) in boxes.values():
            c.rrect(x0, y0, x1, y1, r, fill=WHITE)
        c.d.rectangle([lo * c.n, lo * c.n, hi * c.n, hi * c.n], fill=WHITE)
        if highlight:
            # Hollow the whole cross (each arm's inside runs on to the middle, so the outline has no seams), then
            # fill the lit arms again up to the middle.
            inner = {"U": (lo + t, 0.03 + t, hi - t, 0.5), "D": (lo + t, 0.5, hi - t, 0.97 - t),
                     "L": (0.03 + t, lo + t, 0.5, hi - t), "R": (0.5, lo + t, 0.97 - t, hi - t)}
            for (x0, y0, x1, y1) in inner.values():
                c.rrect(x0, y0, x1, y1, max(0.01, r - t), fill=ERASE)
            for d in lit:
                x0, y0, x1, y1 = boxes[d]
                c.rrect(x0, y0, x1, y1, r, fill=WHITE)
        # A small arrow in each arm: cut out of a solid arm, white in a hollow one.
        for d, ang in (("U", -90), ("D", 90), ("L", 180), ("R", 0)):
            a = math.radians(ang)
            ux, uy = math.cos(a), math.sin(a)
            cx, cy = 0.5 + ux * 0.33, 0.5 + uy * 0.33
            sz = 0.075
            tip = (cx + ux * sz, cy + uy * sz)
            s1 = (cx - ux * sz * 0.6 - uy * sz, cy - uy * sz * 0.6 + ux * sz)
            s2 = (cx - ux * sz * 0.6 + uy * sz, cy - uy * sz * 0.6 - ux * sz)
            solid = not highlight or d in lit
            c.poly([tip, s1, s2], ERASE if solid else WHITE)
    return draw


def home(c):
    ring_disc(c)
    c.poly([(0.5, 0.27), (0.73, 0.48), (0.66, 0.48), (0.66, 0.70), (0.34, 0.70), (0.34, 0.48), (0.27, 0.48)], ERASE)


DRAW = {
    "A": face("A"), "B": face("B"), "X": face("X"), "Y": face("Y"),
    "L": shoulder("L"), "R": shoulder("R"), "ZL": shoulder("ZL"), "ZR": shoulder("ZR"),
    "PLUS": plus_minus("+"), "MINUS": plus_minus("-"),
    "LSTICK": stick_dirs("L", ()), "RSTICK": stick_dirs("R", ()),
    "DPAD": dpad(),
    "HOME": home,
}


def drawer(name):
    if name in DRAW:
        return DRAW[name]
    base, _, dirs = name.partition("_")
    dirs = tuple(dirs.split("+"))
    if base == "DPAD":
        return dpad(dirs)
    if base in ("LSTICK", "RSTICK"):
        return stick_dirs(base[0], dirs)
    raise KeyError(name)


def icon(name, w, h=None):
    h = w if h is None else h
    draw = drawer(name)
    if name in ("L", "R", "ZL", "ZR"):
        c = Canvas(w, h)
        draw(c)
        return c.result()
    # Round icons: drawn square, in the middle of the box.
    s = min(w, h)
    c = Canvas(s)
    draw(c)
    out = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    out.alpha_composite(c.result(), ((w - s) // 2, (h - s) // 2))
    return out


if __name__ == "__main__":
    import sys
    out = sys.argv[1] if len(sys.argv) > 1 else "icons_sheet.png"
    size = 96
    names = list(DRAW) + ["LSTICK_U", "RSTICK_L+R", "LSTICK_U+D+L+R", "LSTICK_UL+UR", "LSTICK_PRESS", "DPAD_U", "DPAD_U+D", "DPAD_L+R", "DPAD_UL+UR"]
    sheet = Image.new("RGBA", (size * 8, size * ((len(names) + 7) // 8 + 1)), (90, 20, 20, 255))
    for i, n in enumerate(names):
        sheet.alpha_composite(icon(n, size), ((i % 8) * size, (i // 8) * size))
    y = size * ((len(names) + 7) // 8)
    sheet.alpha_composite(icon("L", 108, 48), (0, y))
    sheet.alpha_composite(icon("R", 108, 48), (120, y))
    sheet.alpha_composite(icon("ZL", 48, 80), (240, y))
    sheet.alpha_composite(icon("ZR", 56, 80), (300, y))
    sheet.save(out)
    print(out)
