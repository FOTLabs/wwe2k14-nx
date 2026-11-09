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
        for x, y in (pts[0], pts[-1]):  # round caps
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

def round_button(c, r=0.44):
    c.circle(0.5, 0.53, r, fill=SHADOW)
    c.circle(0.5, 0.5, r, fill=RIM)
    c.circle(0.5, 0.5, r - 0.045, fill=BODY)


def face(ch):
    def draw(c):
        round_button(c)
        text(c, ch, 0.5, 0.5, 0.40, 0.085)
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


def shoulder(label, trigger):
    def draw(c):
        # A tab with the controller's outer top corner rounded wide: L's on the left, R's on the right. The
        # triggers (ZL, ZR) are taller.
        left = label.endswith("L")
        A = c.aspect
        if A < 0.9:  # a tall box: a trigger standing up, its letters stacked
            tall_trigger(c, label, left)
            return
        if A > 1.2:  # a wide box: the tab fills it
            x0, y0, x1, y1 = 0.04, 0.04, A - 0.04, 0.96
            big, small = 0.42, 0.14
            radii = (big, small, small, small) if left else (small, big, small, small)
            e = 0.10
            inner = tuple(max(0.02, r - e) for r in radii)
            c.poly(corner_rect(x0, y0, x1, y1, radii), RIM)
            c.poly(corner_rect(x0 + e, y0 + e, x1 - e, y1 - e, inner), BODY)
            text(c, label, A / 2, 0.52, 0.56, 0.15, aspect=0.66, gap=0.22)
            return
        x0, y0, x1, y1 = (0.05, 0.14, 0.95, 0.86) if trigger else (0.05, 0.22, 0.95, 0.78)
        big, small = (0.30, 0.09) if trigger else (0.26, 0.08)
        radii = (big, small, small, small) if left else (small, big, small, small)
        e = 0.045
        inner = tuple(max(0.01, r - e) for r in radii)
        c.poly([(x, y + 0.03) for x, y in corner_rect(x0, y0, x1, y1, radii)], SHADOW)
        c.poly(corner_rect(x0, y0, x1, y1, radii), RIM)
        c.poly(corner_rect(x0 + e, y0 + e, x1 - e, y1 - e, inner), BODY)
        h = 0.30 if trigger else 0.32
        text(c, label, 0.5 + (0.03 if left else -0.03), (y0 + y1) / 2 + 0.01, h, 0.075, aspect=0.66, gap=0.22)
    return draw


def tall_trigger(c, label, left):
    """A trigger in a tall box: a tab with its outer top corner rounded wide, the letters one above the other."""
    A = c.aspect
    x0, y0, x1, y1 = 0.03, 0.02, A - 0.03, 0.98
    big, small = A * 0.45, A * 0.14
    radii = (big, small, small, small) if left else (small, big, small, small)
    e = A * 0.12
    inner = tuple(max(0.01, r - e) for r in radii)
    c.poly(corner_rect(x0, y0, x1, y1, radii), RIM)
    c.poly(corner_rect(x0 + e, y0 + e, x1 - e, y1 - e, inner), BODY)
    t = A * 0.15
    hgt = 0.26
    w = A * 0.42
    glyph(c, label[0], A / 2 - w / 2, 0.20, w, hgt, t)
    glyph(c, label[1], A / 2 - w / 2, 0.56, w, hgt, t)


def plus_minus(sym):
    def draw(c):
        round_button(c, 0.40)
        if sym == "+":
            c.line([(0.5, 0.31), (0.5, 0.69)], 0.10)
            c.line([(0.31, 0.5), (0.69, 0.5)], 0.10)
        else:
            c.line([(0.31, 0.5), (0.69, 0.5)], 0.10)
    return draw


def stick(label, pressed):
    def draw(c):
        c.circle(0.5, 0.53, 0.45, fill=SHADOW)
        c.circle(0.5, 0.5, 0.45, fill=RIM)
        c.circle(0.5, 0.5, 0.41, fill=BODY)
        c.circle(0.5, 0.5, 0.30, fill=(60, 63, 68, 255), outline=(120, 123, 128, 255), width=0.025)
        if pressed:
            text(c, label, 0.5, 0.5, 0.28, 0.07)
        else:
            # Four small arrows around the stick: move it.
            for ang in (0, 90, 180, 270):
                a = math.radians(ang)
                cx, cy = 0.5 + 0.355 * math.cos(a), 0.5 + 0.355 * math.sin(a)
                tip = (cx + 0.05 * math.cos(a), cy + 0.05 * math.sin(a))
                s1 = (cx + 0.045 * math.cos(a + 2.1), cy + 0.045 * math.sin(a + 2.1))
                s2 = (cx + 0.045 * math.cos(a - 2.1), cy + 0.045 * math.sin(a - 2.1))
                c.poly([tip, s1, s2], INK)
            text(c, label, 0.5, 0.5, 0.22, 0.06)
    return draw


DIRS = {"U": -90, "D": 90, "L": 180, "R": 0, "UL": -135, "UR": -45, "DL": 135, "DR": 45}


def arrow(c, ang_deg, dist, size, fill):
    """A small triangle pointing outward at 'ang_deg' (0 = right, 90 = down), its tip 'dist' from the centre."""
    a = math.radians(ang_deg)
    tip = (0.5 + dist * math.cos(a), 0.5 + dist * math.sin(a))
    base = dist - size * 1.1
    b = (0.5 + base * math.cos(a), 0.5 + base * math.sin(a))
    s1 = (b[0] + size * math.cos(a + math.pi / 2), b[1] + size * math.sin(a + math.pi / 2))
    s2 = (b[0] + size * math.cos(a - math.pi / 2), b[1] + size * math.sin(a - math.pi / 2))
    c.poly([tip, s1, s2], fill)


ARROW = (255, 70, 60, 255)  # the direction arrows: a warm red that reads on the dark buttons


def stick_dirs(label, dirs):
    def draw(c):
        c.circle(0.5, 0.53, 0.43, fill=SHADOW)
        c.circle(0.5, 0.5, 0.43, fill=RIM)
        c.circle(0.5, 0.5, 0.39, fill=BODY)
        c.circle(0.5, 0.5, 0.27, fill=(60, 63, 68, 255), outline=(120, 123, 128, 255), width=0.025)
        text(c, label, 0.5, 0.58 if "PRESS" in dirs else 0.5, 0.26, 0.07)
        for dname in dirs:
            if dname == "PRESS":  # pushed in: an arrow pointing down onto the stick's top
                c.poly([(0.5, 0.40), (0.33, 0.13), (0.67, 0.13)], INK)
                c.poly([(0.5, 0.35), (0.375, 0.155), (0.625, 0.155)], ARROW)
                continue
            arrow(c, DIRS[dname], 0.495, 0.15, INK)
            arrow(c, DIRS[dname], 0.465, 0.105, ARROW)
    return draw


def dpad(highlight=()):
    def draw(c):
        c.circle(0.5, 0.53, 0.46, fill=SHADOW)
        c.circle(0.5, 0.5, 0.46, fill=RIM)
        c.circle(0.5, 0.5, 0.42, fill=BODY)
        # Four separate round direction buttons, as on the left Joy-Con.
        for name, (dx, dy) in {"U": (0, -1), "D": (0, 1), "L": (-1, 0), "R": (1, 0)}.items():
            cx, cy = 0.5 + dx * 0.215, 0.5 + dy * 0.215
            lit = name in highlight
            c.circle(cx, cy, 0.135, fill=INK if lit else (85, 88, 94, 255))
            a = math.atan2(dy, dx)
            col = BODY if lit else INK
            tip = (cx + 0.065 * math.cos(a), cy + 0.065 * math.sin(a))
            s1 = (cx + 0.06 * math.cos(a + 2.3), cy + 0.06 * math.sin(a + 2.3))
            s2 = (cx + 0.06 * math.cos(a - 2.3), cy + 0.06 * math.sin(a - 2.3))
            c.poly([tip, s1, s2], col)
        for dname in highlight:  # diagonals: an arrow between two buttons
            if len(dname) == 2:
                arrow(c, DIRS[dname], 0.495, 0.13, INK)
                arrow(c, DIRS[dname], 0.468, 0.09, ARROW)
    return draw


def home(c):
    round_button(c, 0.40)
    c.poly([(0.5, 0.30), (0.70, 0.48), (0.64, 0.48), (0.64, 0.68), (0.36, 0.68), (0.36, 0.48), (0.30, 0.48)], INK)


DRAW = {
    "A": face("A"), "B": face("B"), "X": face("X"), "Y": face("Y"),
    "L": shoulder("L", False), "R": shoulder("R", False), "ZL": shoulder("ZL", True), "ZR": shoulder("ZR", True),
    "PLUS": plus_minus("+"), "MINUS": plus_minus("-"),
    "LSTICK": stick("L", True), "RSTICK": stick("R", True),
    "LSTICK_ANY": stick("L", False), "RSTICK_ANY": stick("R", False),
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
    names = list(DRAW) + ["LSTICK_U", "RSTICK_L+R", "LSTICK_UL+UR", "LSTICK_PRESS", "DPAD_U", "DPAD_U+D", "DPAD_DL+DR"]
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
