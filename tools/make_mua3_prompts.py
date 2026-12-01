#!/usr/bin/env python3
"""Make Xbox and PlayStation button prompts and controller pictures for MUA3 from the player's own unpacked RomFS.

The art is Kenney's Input Prompts (CC0, www.kenney.nl), rendered here from its vector files. This patches same-size
copies of the game's files in <data>/prompts/<xbox|playstation>/ and never changes the RomFS. The runtime uses them for
the controller in use. Game files are never shipped: each player generates their own.

On these pads (runtime/backend_win32.c) Switch A is the south button, B east, X north, Y west: bottom confirms and right
goes back. So Switch A shows as Xbox A and cross, B as Xbox B and circle, X as Xbox Y and triangle, Y as Xbox X and square.

  make_mua3_prompts.py <romfs folder> <data folder> [Kenney Input Prompts folder [Xbox model [Xbox colour]]]

Xbox model: xboxone (default), xboxseries or xbox360. Xbox colour: black (default) or white.
"""
import re
import struct
import sys
from pathlib import Path

ICONS = "UI/screenlayout/80_button_icon/80_button_icon.ext.kslt"
TITLE = "UI/screenlayout/10_title_menu_01/10_title_menu_01_{}.kslt"
CONFIG = "UI/screenlayout/09_option_btn_config/09_option_btn_config.kslt"
AX_FILE = "UI/screenlayout/20_AX/20_AX.kslt"
PAD_ICON_FILES = ("UI/screenlayout/99_player_join/99_player_join.ext.kslt", "UI/screenlayout/99_player_join/99_player_join.kslt",
                  "UI/screenlayout/99_controller_join/99_controller_join.ext.kslt",
                  "UI/screenlayout/05_chara_select_A_list_parts_B/05_chara_select_A_list_parts_B.kslt")
PAD_ICONS = ("ctr_joy_con_double_icon", "ctr_joy_con_single_icon", "ctr_pro_icon")
LANGS = ("eng", "fra", "ger", "ita", "esp", "jpn", "kor", "chn", "smp")
HEADER = 72           # bytes before each texture's BC3 blocks
BC3_FORMAT = 3
# Workspace art folder, used only when no art folder is passed (the installed setup always passes one).
# Guarded: an installed copy sits in a short path like D:\MUA3\tools, where parents[3] doesn't exist.
_here = Path(__file__).resolve()
DEFAULT_ART = (_here.parents[3] if len(_here.parents) > 3 else _here.parent) / "tools" / "kenney-input-prompts" / "extracted"

LINE, ORANGE, BACKING = (255, 214, 0), (255, 140, 40), (28, 30, 36)
XBOX_LETTER = {"A": (125, 200, 40), "B": (240, 80, 60), "X": (50, 150, 240), "Y": (255, 190, 30)}
FOLDER = {"xbox": "Xbox Series", "playstation": "PlayStation Series"}
CONTROLLER = {"xbox": "controller_xboxone", "playstation": "controller_playstation5"}
PAD_LOOK = {"xbox": {"top": (44, 45, 50), "bottom": (22, 23, 26), "rim": (92, 95, 104), "edge": (120, 124, 134), "bumper": (58, 60, 66)},
            "xbox-white": {"top": (246, 247, 250), "bottom": (214, 216, 224), "rim": (255, 255, 255), "edge": (40, 44, 56), "bumper": (190, 192, 200)},
            "playstation": {"top": (246, 247, 250), "bottom": (214, 216, 224), "rim": (255, 255, 255), "edge": (40, 44, 56), "bumper": (190, 192, 200)}}
# game texture -> Kenney art. Switch A is south, B east, X north, Y west.
ART = {
    "xbox": {"A": "xbox_button_color_a", "B": "xbox_button_color_b", "X": "xbox_button_color_y", "Y": "xbox_button_color_x",
             "L": "xbox_lb", "R": "xbox_rb", "ZL": "xbox_lt", "ZR": "xbox_rt", "Plus": "xbox_button_menu", "Minus": "xbox_button_view"},
    "playstation": {"A": "playstation_button_color_cross", "B": "playstation_button_color_circle", "X": "playstation_button_color_triangle",
                    "Y": "playstation_button_color_square", "L": "playstation_trigger_l1", "R": "playstation_trigger_r1",
                    "ZL": "playstation_trigger_l2", "ZR": "playstation_trigger_r2", "Plus": "playstation5_button_options",
                    "Minus": "playstation5_button_create"},
}

# ---------------------------------------------------------------- vector art


def read_svg(path):
    """Kenney's files: one path of M, L and Q. Returns fill colour and flattened closed polygons in 64x64 space."""
    s = Path(path).read_text()
    fill = re.search(r'fill="#([0-9A-Fa-f]{6})"', s).group(1)
    colour = tuple(int(fill[i:i + 2], 16) for i in (0, 2, 4))
    tokens = re.findall(r"[MLQZz]|-?\d*\.?\d+", re.search(r'\sd="([^"]+)"', s).group(1))
    polys, cur, i, cmd, pos = [], [], 0, None, (0.0, 0.0)
    while i < len(tokens):
        t = tokens[i]
        if t in "MLQZz":
            cmd = t
            i += 1
            if t in "Zz":
                if cur:
                    polys.append(cur)
                cur = []
            continue
        if cmd == "M":
            if cur:
                polys.append(cur)
            pos = (float(tokens[i]), float(tokens[i + 1]))
            cur = [pos]
            i += 2
            cmd = "L"
        elif cmd == "L":
            pos = (float(tokens[i]), float(tokens[i + 1]))
            cur.append(pos)
            i += 2
        elif cmd == "Q":
            c = (float(tokens[i]), float(tokens[i + 1]))
            e = (float(tokens[i + 2]), float(tokens[i + 3]))
            for k in range(1, 9):
                u = k / 8
                cur.append(((1 - u) ** 2 * pos[0] + 2 * u * (1 - u) * c[0] + u * u * e[0], (1 - u) ** 2 * pos[1] + 2 * u * (1 - u) * c[1] + u * u * e[1]))
            pos = e
            i += 4
        else:
            raise SystemExit(f"unexpected path data in {path}")
    if cur:
        polys.append(cur)
    return colour, polys


def coverage(polys, size, ss=4):
    """Non-zero winding fill: a size x size list of 0..1."""
    k = size / 64
    segs = []
    for p in polys:
        for a, b in zip(p, p[1:] + p[:1]):
            if a[1] != b[1]:
                segs.append((a[0] * k, a[1] * k, b[0] * k, b[1] * k))
    cov = [0.0] * (size * size)
    for row in range(size):
        for sub in range(ss):
            y = row + (sub + 0.5) / ss
            hits = []
            for x0, y0, x1, y1 in segs:
                if (y0 <= y < y1) or (y1 <= y < y0):
                    hits.append((x0 + (y - y0) * (x1 - x0) / (y1 - y0), 1 if y1 > y0 else -1))
            hits.sort()
            wind = 0
            for j in range(len(hits) - 1):
                wind += hits[j][1]
                if wind:
                    a, b = max(0.0, hits[j][0]), min(float(size), hits[j + 1][0])
                    if b <= a:
                        continue
                    ia, ib = int(a), min(size - 1, int(b))
                    if ia == ib:
                        cov[row * size + ia] += (b - a) / ss
                    else:
                        cov[row * size + ia] += (ia + 1 - a) / ss
                        for x in range(ia + 1, ib):
                            cov[row * size + x] += 1 / ss
                        cov[row * size + ib] += (b - ib) / ss
    return [min(1.0, c) for c in cov]


def art(folder, name, size, colour=None, outline=True):
    """RGBA: the art with its cut-out holes filled dark, so letters and buttons read on any background, and a soft edge."""
    col, polys = read_svg(Path(folder) / "Vector" / (name + ".svg"))
    col = colour or col
    cov = coverage(polys, size)
    outside = [False] * (size * size)
    stack = [i for i in range(size)] + [(size - 1) * size + i for i in range(size)] + [i * size for i in range(size)] + [i * size + size - 1 for i in range(size)]
    while stack:
        i = stack.pop()
        if outside[i] or cov[i] >= 0.5:
            continue
        outside[i] = True
        y, x = divmod(i, size)
        if x:
            stack.append(i - 1)
        if x < size - 1:
            stack.append(i + 1)
        if y:
            stack.append(i - size)
        if y < size - 1:
            stack.append(i + size)
    edge = max(1, round(size / 40))
    px = bytearray(size * size * 4)
    for y in range(size):
        for x in range(size):
            i = y * size + x
            c = cov[i]
            if not outside[i]:      # the shape or a hole in it
                px[i * 4:i * 4 + 4] = bytes((*(int(col[n] * c + BACKING[n] * (1 - c)) for n in range(3)), 255))
            elif c > 0:             # the shape's outer edge
                px[i * 4:i * 4 + 4] = bytes((*col, int(c * 255)))
    if outline:
        src = bytes(px)
        for y in range(size):
            for x in range(size):
                o = (y * size + x) * 4
                if src[o + 3] == 255:
                    continue
                near = 0
                for dy in range(-edge, edge + 1):
                    for dx in range(-edge, edge + 1):
                        if 0 <= y + dy < size and 0 <= x + dx < size:
                            near = max(near, src[((y + dy) * size + x + dx) * 4 + 3])
                if near:
                    a = src[o + 3] / 255
                    keep = bytes((*(int(src[o + n] * a + BACKING[n] * (1 - a)) for n in range(3)), max(src[o + 3], int(near * 0.8))))
                    px[o:o + 4] = keep
    return px


def stamp(px, w, h, src, size, x0, y0):
    """Draw a size x size RGBA image over px."""
    for y in range(size):
        ty = y0 + y
        if not 0 <= ty < h:
            continue
        for x in range(size):
            tx = x0 + x
            if not 0 <= tx < w:
                continue
            s = (y * size + x) * 4
            a = src[s + 3]
            if not a:
                continue
            d = (ty * w + tx) * 4
            back = px[d + 3]
            out = a + back * (255 - a) // 255
            for n in range(3):
                px[d + n] = (src[s + n] * a + px[d + n] * back * (255 - a) // 255) // max(out, 1)
            px[d + 3] = out


def stroke(points, thick, px, w, h, colour):
    """Antialiased thick polyline over px."""
    r = thick / 2
    xs, ys = [p[0] for p in points], [p[1] for p in points]
    for y in range(max(0, int(min(ys) - r - 1)), min(h, int(max(ys) + r + 2))):
        for x in range(max(0, int(min(xs) - r - 1)), min(w, int(max(xs) + r + 2))):
            best = 1e9
            for (ax, ay), (bx, by) in zip(points, points[1:]):
                vx, vy = bx - ax, by - ay
                ll = vx * vx + vy * vy
                t = 0.0 if not ll else max(0.0, min(1.0, ((x + 0.5 - ax) * vx + (y + 0.5 - ay) * vy) / ll))
                dx, dy = x + 0.5 - ax - t * vx, y + 0.5 - ay - t * vy
                best = min(best, dx * dx + dy * dy)
            c = max(0.0, min(1.0, r + 0.5 - best ** 0.5))
            if c > 0:
                d = (y * w + x) * 4
                a = int(c * 255)
                back = px[d + 3]
                out = a + back * (255 - a) // 255
                for n in range(3):
                    px[d + n] = (colour[n] * a + px[d + n] * back * (255 - a) // 255) // max(out, 1)
                px[d + 3] = out


def ring(cx, cy, r, thick, px, w, h, colour=LINE):
    import math
    stroke([(cx + r * math.cos(2 * math.pi * i / 40), cy + r * math.sin(2 * math.pi * i / 40)) for i in range(41)], thick, px, w, h, colour)


def shade_disc(px, size, cx, cy, r, centre, edge):
    """A disc over px, shaded from its centre colour to its edge colour."""
    for y in range(max(0, int(cy - r - 1)), min(size, int(cy + r + 2))):
        for x in range(max(0, int(cx - r - 1)), min(size, int(cx + r + 2))):
            dist = ((x + 0.5 - cx) ** 2 + (y + 0.5 - cy) ** 2) ** 0.5
            cover = max(0.0, min(1.0, r + 0.5 - dist))
            if cover:
                t = min(1.0, dist / max(r, 1))
                o = (y * size + x) * 4
                for n in range(3):
                    want = centre[n] + (edge[n] - centre[n]) * t
                    px[o + n] = int(want * cover + px[o + n] * (1 - cover))
                px[o + 3] = max(px[o + 3], int(cover * 255))


def face_button(px, size, folder, name, colour, cx, cy, d):
    """Dark round button with its symbol in colour: the art's cut-out, painted."""
    d = max(8, int(d))
    _, polys = read_svg(Path(folder) / "Vector" / (name + ".svg"))
    cov = coverage(polys, d)
    outside = flood_outside(cov, d)
    shade_disc(px, size, cx, cy, d * 0.47, (30, 31, 35), (12, 12, 14))
    x0, y0 = int(cx - d / 2), int(cy - d / 2)
    for y in range(d):
        for x in range(d):
            i = y * d + x
            if not outside[i] and cov[i] < 0.75:
                tx, ty = x0 + x, y0 + y
                if 0 <= tx < size and 0 <= ty < size:
                    a = 1 - cov[i]
                    o = (ty * size + tx) * 4
                    for n in range(3):
                        px[o + n] = int(colour[n] * a + px[o + n] * (1 - a))


def flood_outside(cov, size):
    """Which pixels are connected to the image's edge through empty space."""
    outside = [False] * (size * size)
    stack = list(range(size)) + [(size - 1) * size + i for i in range(size)] + [i * size for i in range(size)] + [i * size + size - 1 for i in range(size)]
    while stack:
        i = stack.pop()
        if outside[i] or cov[i] >= 0.5:
            continue
        outside[i] = True
        y, x = divmod(i, size)
        if x:
            stack.append(i - 1)
        if x < size - 1:
            stack.append(i + 1)
        if y:
            stack.append(i - size)
        if y < size - 1:
            stack.append(i + size)
    return outside


def holes_of(cov, outside, size):
    """The cut-outs in the art: (centre x, centre y, radius, width, height) in pixels."""
    seen = [False] * (size * size)
    found = []
    for start in range(size * size):
        if seen[start] or outside[start] or cov[start] >= 0.5:
            continue
        stack, cells = [start], []
        seen[start] = True
        while stack:
            i = stack.pop()
            cells.append(i)
            y, x = divmod(i, size)
            for j, ok in ((i - 1, x > 0), (i + 1, x < size - 1), (i - size, y > 0), (i + size, y < size - 1)):
                if ok and not seen[j] and not outside[j] and cov[j] < 0.5:
                    seen[j] = True
                    stack.append(j)
        if len(cells) < 6:
            continue
        xs = [c % size for c in cells]
        ys = [c // size for c in cells]
        found.append((sum(xs) / len(xs) + 0.5, sum(ys) / len(ys) + 0.5, (len(cells) / 3.14159) ** 0.5, max(xs) - min(xs) + 1, max(ys) - min(ys) + 1))
    return found


def classify_holes(kind, holes, size):
    """Sticks, d-pad, face buttons and centre features, by where they sit on the controller."""
    h = [(a / size, b / size, r / size, c) for (a, b, r, _, _), c in zip(holes, holes)]
    face = sorted([p for p in h if p[0] > 0.56 and p[1] < 0.52], key=lambda p: p[2])[:4]
    if len(face) != 4:
        raise SystemExit(f"{kind}: expected four face buttons in the controller art, found {len(face)}")
    rest = [p for p in h if p not in face]
    out = {"face": face}
    if kind == "xbox":
        guide = [p for p in rest if 0.42 < p[0] < 0.58 and p[1] < 0.42]
        low = [p for p in rest if p not in guide and p[1] >= 0.42]
        high = [p for p in rest if p not in guide and p[1] < 0.42]
        if not guide or len(high) != 1 or len(low) != 2:
            raise SystemExit(f"xbox: unexpected controller art: {[(round(p[0], 2), round(p[1], 2), round(p[2], 3)) for p in rest]}")
        low.sort(key=lambda p: p[0])
        out.update(guide=guide[0], ls=high[0], dpad=low[0], rs=low[1])
    else:
        big = max(rest, key=lambda p: p[2])
        rest = [p for p in rest if p is not big]
        arrows = [p for p in rest if p[0] < 0.42 and p[1] < 0.5 and p[2] < 0.05]
        sticks = sorted([p for p in rest if p not in arrows and p[1] >= 0.42], key=lambda p: p[0])
        if not arrows or len(sticks) != 2:
            raise SystemExit(f"playstation: unexpected controller art: {[(round(p[0], 2), round(p[1], 2), round(p[2], 3)) for p in rest]}")
        cx = sum(p[0] for p in arrows) / len(arrows)
        cy = sum(p[1] for p in arrows) / len(arrows)
        out.update(touchpad=big, dpad_arrows=arrows, dpad=(cx, cy, max(abs(p[0] - cx) + p[2] for p in arrows), None), ls=sticks[0], rs=sticks[1])
    return out


PAD_CACHE = {}


def pad_picture(kind, root, size):
    """A shaded illustration of this controller, built on Kenney's outline. Returns RGBA and where its parts are."""
    if (kind, size) in PAD_CACHE:
        return PAD_CACHE[(kind, size)]
    folder = root / FOLDER[kind]
    look = PAD_LOOK[kind]
    _, polys = read_svg(folder / "Vector" / (CONTROLLER[kind] + ".svg"))
    cov = coverage(polys, size)
    outside = flood_outside(cov, size)
    parts = classify_holes(kind, holes_of(cov, outside, size), size)
    # depth inside the body, for the highlight along its edge
    rim = max(2, size // 45)
    depth = [0 if outside[i] else rim + 1 for i in range(size * size)]
    frontier = [i for i in range(size * size) if outside[i]]
    for step in range(1, rim + 1):
        nxt = []
        for i in frontier:
            y, x = divmod(i, size)
            for j, ok in ((i - 1, x > 0), (i + 1, x < size - 1), (i - size, y > 0), (i + size, y < size - 1)):
                if ok and depth[j] == rim + 1:
                    depth[j] = step
                    nxt.append(j)
        frontier = nxt
    ys = [i // size for i in range(size * size) if not outside[i]]
    xs = [i % size for i in range(size * size) if not outside[i]]
    top, bottom, left, right = min(ys), max(ys), min(xs), max(xs)
    px = bytearray(size * size * 4)
    # the bumpers sit behind the body's top edge
    for a, b in ((0.20, 0.40), (0.60, 0.80)):
        stroke([(left + (right - left) * a, top + size * 0.012), (left + (right - left) * b, top + size * 0.012)], size * 0.05, px, size, size, look["bumper"])
    for y in range(size):
        v = (y - top) / max(bottom - top, 1)
        base = [look["top"][n] + (look["bottom"][n] - look["top"][n]) * min(1.0, max(0.0, v)) for n in range(3)]
        for x in range(size):
            i = y * size + x
            c = cov[i] if outside[i] else 1.0
            if c <= 0:
                continue
            k = max(0.0, 1 - depth[i] / rim) if depth[i] <= rim else 0.0
            colour = [base[n] + (look["rim"][n] - base[n]) * k * 0.8 for n in range(3)]
            o = i * 4
            back = px[o + 3] / 255
            a = c + back * (1 - c)
            for n in range(3):
                px[o + n] = int((colour[n] * c + px[o + n] * back * (1 - c)) / max(a, 0.001))
            px[o + 3] = int(a * 255)
    # the parts, painted over the cut-outs
    pos = lambda p: (p[0] * size, p[1] * size)
    for key in ("ls", "rs"):
        p = parts[key]
        x, y, r = *pos(p), p[2] * size
        shade_disc(px, size, x, y, r * 1.08, (8, 8, 10), (20, 20, 24))
        shade_disc(px, size, x, y, r * 0.86, (30, 31, 36), (70, 72, 80))
        shade_disc(px, size, x, y, r * 0.62, (46, 47, 53), (28, 29, 33))
    if kind == "xbox":
        p = parts["dpad"]
        x, y, r = *pos(p), p[2] * size
        shade_disc(px, size, x, y, r * 1.08, (10, 10, 12), (24, 24, 28))
        arm = r * 0.34
        reach = r * 0.92
        for wire in ([(x - reach, y), (x + reach, y)], [(x, y - reach), (x, y + reach)]):
            stroke(wire, arm * 2 + 1, px, size, size, (56, 58, 64))
        for wire in ([(x - reach, y - arm * 0.3), (x + reach, y - arm * 0.3)], [(x - arm * 0.3, y - reach), (x - arm * 0.3, y + reach)]):
            stroke(wire, arm * 0.5, px, size, size, (74, 76, 84))
        g = parts["guide"]
        x, y, r = *pos(g), g[2] * size
        shade_disc(px, size, x, y, r * 1.12, (18, 18, 21), (34, 35, 40))
        shade_disc(px, size, x, y, r * 0.8, (205, 208, 214), (150, 153, 160))
        for dx in (-0.14, 0.14):   # View and Menu
            shade_disc(px, size, g[0] * size + dx * (right - left), g[1] * size + (bottom - top) * 0.13, max(1.5, size * 0.011), (72, 74, 82), (24, 25, 28))
    else:
        t = parts["touchpad"]
        for arrow in parts["dpad_arrows"]:
            shade_disc(px, size, *pos(arrow), arrow[2] * size * 1.05, (60, 62, 72), (32, 34, 40))
        # the touchpad's own shape is the cut-out: fill it
        for y in range(size):
            for x in range(size):
                i = y * size + x
                if not outside[i] and cov[i] < 0.5 and abs(x / size - t[0]) < 0.17 and abs(y / size - t[1]) < 0.12:
                    o = i * 4
                    px[o:o + 4] = bytes((232 - (y % size) // 8, 233 - (y % size) // 8, 238 - (y % size) // 8, 255))
    cols = {"N": "X", "E": "B", "S": "A", "W": "Y"}
    tints = {"xbox": {"X": XBOX_LETTER["Y"], "B": XBOX_LETTER["B"], "A": XBOX_LETTER["A"], "Y": XBOX_LETTER["X"]},
             "playstation": {"X": (92, 214, 170), "B": (240, 96, 96), "A": (130, 160, 240), "Y": (240, 130, 205)}}[kind]
    f = parts["face"]
    by = {"N": min(f, key=lambda p: p[1]), "S": max(f, key=lambda p: p[1]), "W": min(f, key=lambda p: p[0]), "E": max(f, key=lambda p: p[0])}
    for way, p in by.items():
        key = cols[way]
        face_button(px, size, folder, ART[kind][key], tints[key], p[0] * size, p[1] * size, p[2] * size * 2.5)
    # a fine line around it, so it stands out from the page behind
    edge = max(1, size // 160)
    src = bytes(px)
    for y in range(size):
        for x in range(size):
            o = (y * size + x) * 4
            if src[o + 3] >= 250:
                continue
            near = 0
            for dy in range(-edge, edge + 1):
                for dx in range(-edge, edge + 1):
                    if 0 <= y + dy < size and 0 <= x + dx < size:
                        near = max(near, src[((y + dy) * size + x + dx) * 4 + 3])
            if near:
                px[o:o + 4] = bytes((*look["edge"], max(src[o + 3], int(near * 0.85))))
    spots = {"ls": parts["ls"][:2], "rs": parts["rs"][:2], "dpad": parts["dpad"][:2],
             "face": (sum(p[0] for p in f) / 4, sum(p[1] for p in f) / 4)}
    PAD_CACHE[(kind, size)] = (px, spots)
    return px, spots


def clear_box(px, w, x0, y0, x1, y1):
    for y in range(y0, y1):
        for x in range(x0, x1):
            px[(y * w + x) * 4 + 3] = 0

# ---------------------------------------------------------------- the icon set


def transposed(px, size=64):
    """Mirror across the main diagonal: east and south swap in the game's position diagrams."""
    out = bytearray(len(px))
    for y in range(size):
        for x in range(size):
            out[(y * size + x) * 4:(y * size + x) * 4 + 4] = px[(x * size + y) * 4:(x * size + y) * 4 + 4]
    return out


def icon_set(kind, root, game_icons):
    """Texture name -> 64x64 RGBA. North and west keep the game's position diagrams; A and B swap, so theirs do too."""
    folder = root / FOLDER[kind]
    a = ART[kind]
    out = {}
    plain = {"btn_A_icon": "A", "btn_B_icon": "B", "btn_X_icon": "X", "btn_Y_icon": "Y", "btn_L_icon": "L", "btn_R_icon": "R",
             "btn_ZL_icon": "ZL", "btn_ZR_icon": "ZR", "btn_Plus_icon": "Plus", "btn_Minus_icon": "Minus",
             "btn_Plus_JOY_icon": "Plus", "btn_Minus_JOY_icon": "Minus"}
    for name, key in plain.items():
        out[name] = art(folder, a[key], 64)
    for name in ("btn_A_icon_hold", "btn_Y_icon_hold"):
        px = bytearray(out[name[:-5]])
        ring(32, 32, 26, 4.0, px, 64, 64, ORANGE)
        out[name] = px
    out["btn_L_icon_hold"] = art(folder, a["L"], 64, ORANGE)
    # the four face buttons together, where they sit on the pad
    diamond = bytearray(64 * 64 * 4)
    for key, (x, y) in {"X": (19, 0), "B": (38, 19), "A": (19, 38), "Y": (0, 19)}.items():
        stamp(diamond, 64, 64, art(folder, a[key], 26), 26, x, y)
    out["btn_dir_all_ABXY_icon"] = diamond
    for name in ("btn_dir_R_icon", "btn_dir_R_icon_hold", "btn_dir_DOWN_icon"):
        out[name] = transposed(decode_texture(game_icons, name))
    return out

# ---------------------------------------------------------------- BC3

EMPTY_BLOCK = bytes((255, 0)) + sum(1 << (3 * i) for i in range(16)).to_bytes(6, "little") + bytes(8)


def to565(c):
    return ((c[0] >> 3) << 11) | ((c[1] >> 2) << 5) | (c[2] >> 3)


def from565(v):
    return ((v >> 11) & 31) * 255 // 31, ((v >> 5) & 63) * 255 // 63, (v & 31) * 255 // 31


def encode_block(texels):
    alphas = [t[3] for t in texels]
    if not any(alphas):
        return EMPTY_BLOCK
    a0, a1 = max(alphas), min(alphas)
    if a0 == a1:
        a_bits, a0, a1 = 0, a0, a0
        if a0 == 0:
            a0, a1 = 255, 0
            a_bits = sum(1 << (3 * i) for i in range(16))
    else:
        table = [a0, a1] + [((6 - i) * a0 + (i + 1) * a1) // 7 for i in range(6)]
        a_bits = 0
        for i, v in enumerate(alphas):
            best = min(range(8), key=lambda k: abs(table[k] - v))
            a_bits |= best << (3 * i)
    colored = [t[:3] for t in texels if t[3] > 8] or [(0, 0, 0)]
    c0, c1, far = colored[0], colored[0], -1
    for p in colored:
        for q in colored:
            d = sum((u - v) ** 2 for u, v in zip(p, q))
            if d > far:
                far, c0, c1 = d, p, q
    v0, v1 = to565(c0), to565(c1)
    if v0 < v1:
        v0, v1 = v1, v0
    bits = 0
    if v0 != v1:
        p0, p1 = from565(v0), from565(v1)
        table = [p0, p1, tuple((2 * u + v) // 3 for u, v in zip(p0, p1)), tuple((u + 2 * v) // 3 for u, v in zip(p0, p1))]
        for i, t in enumerate(texels):
            best = min(range(4), key=lambda k: sum((u - v) ** 2 for u, v in zip(table[k], t[:3])))
            bits |= best << (2 * i)
    return bytes((a0, a1)) + a_bits.to_bytes(6, "little") + struct.pack("<HHI", v0, v1, bits)


def decode_block(b, out, w, x0, y0, h):
    a0, a1 = b[0], b[1]
    abits = int.from_bytes(b[2:8], "little")
    al = [a0, a1] + ([((6 - i) * a0 + (i + 1) * a1) // 7 for i in range(6)] if a0 > a1 else [((4 - i) * a0 + (i + 1) * a1) // 5 for i in range(4)] + [0, 255])
    c0, c1, bits = struct.unpack_from("<HHI", b, 8)
    p0, p1 = from565(c0), from565(c1)
    cols = [p0, p1, tuple((2 * u + v) // 3 for u, v in zip(p0, p1)), tuple((u + 2 * v) // 3 for u, v in zip(p0, p1))]
    for j in range(16):
        x, y = x0 + j % 4, y0 + j // 4
        if x < w and y < h:
            o = (y * w + x) * 4
            out[o:o + 4] = bytes((*cols[(bits >> (2 * j)) & 3], al[(abits >> (3 * j)) & 7]))


def encode_box(px, w, h, data, x0, y0, x1, y1):
    """Write the blocks that touch the box into data."""
    bw = (w + 3) // 4
    for by in range(max(0, y0) // 4, min((h + 3) // 4, (y1 + 3) // 4)):
        for bx in range(max(0, x0) // 4, min(bw, (x1 + 3) // 4)):
            texels = []
            for j in range(16):
                x, y = min(bx * 4 + j % 4, w - 1), min(by * 4 + j // 4, h - 1)
                o = (y * w + x) * 4
                texels.append(tuple(px[o:o + 4]))
            data[(by * bw + bx) * 16:(by * bw + bx + 1) * 16] = encode_block(texels)

# ---------------------------------------------------------------- KSLT


def read_table(d):
    if d[:4] != b"TLSK":
        raise SystemExit("not a KSLT file")
    count = struct.unpack_from("<I", d, 8)[0]
    offs_at = 0x40 + count * 56
    pos = offs_at + count * 20
    table = {}
    for i in range(count):
        n = struct.unpack_from("<I", d, 0x40 + i * 56)[0]
        name = d[pos:pos + n].decode("ascii")
        pos += n + 1
        table[name] = struct.unpack_from("<I", d, offs_at + i * 20)[0]
    return table


def texture_info(d, off):
    fmt, w, h = struct.unpack_from("<IHH", d, off)
    if fmt != BC3_FORMAT:
        raise SystemExit(f"unexpected texture format {fmt}: this tool only knows BC3")
    return w, h, off + HEADER, ((w + 3) // 4) * ((h + 3) // 4) * 16


def decode_texture(d, name):
    w, h, start, _ = texture_info(d, read_table(d)[name])
    px = bytearray(w * h * 4)
    bw = (w + 3) // 4
    for by in range((h + 3) // 4):
        for bx in range(bw):
            decode_block(d[start + (by * bw + bx) * 16:start + (by * bw + bx + 1) * 16], px, w, bx * 4, by * 4, h)
    return bytes(px)


def patch_icons(src, icons):
    d = bytearray(src)
    table = read_table(d)
    for name, px in icons.items():
        w, h, start, size = texture_info(d, table[name])
        if (w, h) != (64, 64):
            raise SystemExit(f"{name} is {w}x{h}, expected 64x64")
        blocks = bytearray(size)
        encode_box(px, w, h, blocks, 0, 0, w, h)
        d[start:start + size] = blocks
    return bytes(d)


def patch_press(src, kind, root):
    """Swap the + at the end of the baked PRESS + title text for this controller's menu button. None if it can't be found safely."""
    d = bytearray(src)
    table = read_table(d)
    if "GText_Press" not in table:
        return None
    w, h, start, size = texture_info(d, table["GText_Press"])
    blocks = bytearray(d[start:start + size])
    px = bytearray(decode_texture(d, "GText_Press"))
    used = [any(px[(y * w + x) * 4 + 3] > 40 for y in range(h)) for x in range(w)]
    right = max((x for x in range(w) if used[x]), default=-1)
    if right < 0:
        return None
    left, gap, x = right, 0, right
    while x >= 0 and gap < 5:     # the last run of ink, allowing for small breaks inside the symbol
        gap = 0 if used[x] else gap + 1
        if used[x]:
            left = x
        x -= 1
    sym_w = right - left + 1
    rows = [y for y in range(h) if any(px[(y * w + xx) * 4 + 3] > 40 for xx in range(left, right + 1))]
    if not rows or sym_w > h * 1.6 or sym_w < 8:
        return None
    x0, x1 = max(0, left - 2), min(w, right + 3)
    clear_box(px, w, x0, 0, x1, h)
    size_px = min(int((rows[-1] - rows[0] + 1) * 1.15), x1 - x0 + 8, h)
    stamp(px, w, h, art(root / FOLDER[kind], ART[kind]["Plus"], size_px), size_px, (left + right + 1 - size_px) // 2, (rows[0] + rows[-1] + 1 - size_px) // 2)
    encode_box(px, w, h, blocks, max(0, x0 - 6), 0, min(w, x1 + 6), h)
    d[start:start + size] = blocks
    return bytes(d)


# The settings picture's label boxes, as drawn in the game's own image: what to show at each, by Switch button.
CONFIG_ICONS = [("btn_L_icon", 346, 88), ("btn_R_icon", 398, 88), ("btn_L_icon", 295, 141), ("btn_ZR_icon", 591, 140),
                ("btn_dir_all_ABXY_icon", 640, 141), ("btn_R_icon", 591, 183), ("btn_dir_all_ABXY_icon", 640, 183),
                # rows: Light Attack, Heavy Attack, Jump, Interact. Jump is Switch A here and Interact Switch B (runtime/main.c)
                ("btn_Y_icon", 617, 263), ("btn_X_icon", 617, 305), ("btn_A_icon", 617, 347), ("btn_B_icon", 617, 390)]
CONFIG_LEFT, CONFIG_SHIFT = 900, 417    # the main panel's width in the image, and how far it moves to be centred
CONFIG_LAYOUT = "UI/screenlayout/09_option_btn_config/09_option_btn_config.kscl"


def patch_config(src, kind, decoded, icons, root):
    """Redraw the Joy-Con pictures in the settings image with this controller, and its button labels."""
    d = bytearray(src)
    w, h, start, size = texture_info(d, read_table(d)["option_btn_config_img"])
    px = bytearray(decoded)
    blocks = bytearray(d[start:start + size])
    folder = root / FOLDER[kind]
    # the main picture. Its leader lines ran up to the Joy-Con's buttons, so they are redrawn to this controller's
    clear_box(px, w, 300, 200, 590, 400)
    clear_box(px, w, 320, 400, 345, 470)
    clear_box(px, w, 500, 400, 520, 470)
    pad = 320
    x0, y0 = 445 - pad // 2, 300 - int(pad * 0.49)
    picture, spots = pad_picture(kind, root, pad)
    stamp(px, w, h, picture, pad, x0, y0)
    at = {k: (x0 + u * pad, y0 + v * pad) for k, (u, v) in spots.items()}
    ls, dp, rs, fc = at["ls"], at["dpad"], at["rs"], at["face"]
    for spot, r in ((ls, 20), (dp, 21), (rs, 20), (fc, 29)):
        ring(*spot, r, 3.0, px, w, h)
    wires = [[(297, 262), (316, 262), (316, ls[1]), (ls[0] - 20, ls[1])],
             [(320, 465), (342, 465), (342, dp[1] + 40), (dp[0], dp[1] + 40), (dp[0], dp[1] + 21)],
             [(fc[0] + 29, fc[1]), (575, fc[1]), (575, 262), (592, 262)],
             [(rs[0], rs[1] + 20), (rs[0], 465), (570, 465)],
             [(370, 141), (370, 232)], [(382, 121), (382, 232)], [(508, 121), (508, 232)], [(522, 142), (522, 232)]]
    for wire in wires:
        stroke(wire, 2.0, px, w, h, LINE)
    # the labels: a bar's own colour and alpha behind each, the bars being slightly see-through
    o = (141 * w + 100) * 4
    back = bytes(px[o:o + 4])
    for name, cx, cy in CONFIG_ICONS:
        for y in range(cy - 16, cy + 16):
            for x in range(cx - 16, cx + 16):
                px[(y * w + x) * 4:(y * w + x) * 4 + 4] = back
        scaled = shrink(icons[name], 64, 32)
        stamp(px, w, h, scaled, 32, cx - 16, cy - 16)
    # A full controller has no sideways mode: only the main panel stays, centred (patch_layout moves its text to match)
    centred = bytearray(w * h * 4)
    for y in range(h):
        row = y * w * 4
        centred[row + CONFIG_SHIFT * 4:row + (CONFIG_SHIFT + CONFIG_LEFT) * 4] = px[row:row + CONFIG_LEFT * 4]
    encode_box(centred, w, h, blocks, 0, 0, w, h)
    d[start:start + size] = blocks
    return bytes(d)


def patch_layout(src):
    """The settings page's layout: send the sideways panel off screen and centre the main one. Children follow their parent."""
    d = bytearray(src)
    for index, was, now in ((18, 447.0, 6000.0), (5, -417.0, -417.0 + CONFIG_SHIFT)):   # Null_sideways, Null_grip
        tag = struct.pack("<HHI", index, index, 1)
        at = d.find(tag)
        if at < 0 or d.find(tag, at + 1) >= 0:
            raise SystemExit(f"settings layout: pane {index} not found once")
        x = struct.unpack_from("<f", d, at + 8)[0]
        if abs(x - was) > 0.01:
            raise SystemExit(f"settings layout: pane {index} is at x={x}, expected {was}")
        struct.pack_into("<f", d, at + 8, now)
    return bytes(d)


def shrink(src, size, to):
    """Box filter, premultiplied so dark edges don't bleed."""
    out = bytearray(to * to * 4)
    k = size / to
    for y in range(to):
        for x in range(to):
            r = g = b = a = n = 0
            for sy in range(int(y * k), max(int(y * k) + 1, int((y + 1) * k))):
                for sx in range(int(x * k), max(int(x * k) + 1, int((x + 1) * k))):
                    o = (sy * size + sx) * 4
                    al = src[o + 3]
                    r += src[o] * al; g += src[o + 1] * al; b += src[o + 2] * al; a += al; n += 1
            if a:
                out[(y * to + x) * 4:(y * to + x) * 4 + 4] = bytes((r // a, g // a, b // a, a // n))
    return out


def patch_ax(src, kind, root):
    """The ultimate attack's baked L + R, in this controller's art."""
    d = bytearray(src)
    w, h, start, size = texture_info(d, read_table(d)["AX_text_LR_button"])
    px = bytearray(decode_texture(d, "AX_text_LR_button"))
    inked = [(x, y) for y in range(h) for x in range(w) if px[(y * w + x) * 4 + 3] > 40]
    x0, x1 = min(p[0] for p in inked), max(p[0] for p in inked) + 1
    y0, y1 = min(p[1] for p in inked), max(p[1] for p in inked) + 1
    clear_box(px, w, x0, y0, x1, y1)
    folder = root / FOLDER[kind]
    bh = y1 - y0
    glyph = min(int(bh * 1.5), h)
    cy = (y0 + y1) // 2
    mid = (x0 + x1) // 2
    for name, cx in ((ART[kind]["L"], mid - glyph // 2 - bh // 3), (ART[kind]["R"], mid + glyph // 2 + bh // 3)):
        stamp(px, w, h, art(folder, name, glyph), glyph, cx - glyph // 2, cy - glyph // 2)
    arm = bh * 0.22
    for wire in ([(mid - arm, cy), (mid + arm, cy)], [(mid, cy - arm), (mid, cy + arm)]):
        stroke(wire, bh * 0.16, px, w, h, BACKING)
    for wire in ([(mid - arm, cy), (mid + arm, cy)], [(mid, cy - arm), (mid, cy + arm)]):
        stroke(wire, bh * 0.09, px, w, h, (250, 250, 250))
    blocks = bytearray(d[start:start + size])
    encode_box(px, w, h, blocks, 0, 0, w, h)
    d[start:start + size] = blocks
    return bytes(d)


def patch_pad_icons(src, kind, root):
    d = bytearray(src)
    table = read_table(d)
    for name in PAD_ICONS:
        if name in table:
            w, h, start, size = texture_info(d, table[name])
            blocks = bytearray(size)
            encode_box(shrink(pad_picture(kind, root, 256)[0], 256, w), w, h, blocks, 0, 0, w, h)
            d[start:start + size] = blocks
    return bytes(d)


STRINGS = "UI/string/mes_system_{}.bin"
# The settings page's panel titles: Joy-Con Grip, Sideways Joy-Con.
TITLES = {"eng": ("Controller", "Quick Reference"), "fra": ("Manette", "Aide-mémoire"), "ger": ("Controller", "Kurzübersicht"),
          "ita": ("Controller", "Riepilogo"), "esp": ("Mando", "Guía rápida"), "jpn": ("コントローラー", "クイックガイド"),
          "kor": ("컨트롤러", "빠른 참고"), "chn": ("控制器", "快速參考"), "smp": ("控制器", "快速参考")}


def string_table(d):
    """mes files: u32 9, then offsets of nine language sections, only the file's own one filled in. A section is a u32
    count, then that many u32 string offsets from the section's start. Strings are UTF-16, NUL terminated."""
    sections = struct.unpack_from("<9I", d, 4)
    base = max(sections, key=lambda s: struct.unpack_from("<I", d, s)[0])
    count = struct.unpack_from("<I", d, base)[0]
    return [base + struct.unpack_from("<I", d, base + 4 + i * 4)[0] for i in range(count)]


def read_string(d, off):
    end = off
    while d[end:end + 2] != b"\0\0":
        end += 2
    return d[off:end].decode("utf-16-le", "replace")


def title_indexes(eng):
    table = string_table(eng)
    found = [i for i, off in enumerate(table) if read_string(eng, off).strip() in ("Joy-Con Grip", "Sideways Joy-Con")]
    if len(found) != 2:
        raise SystemExit(f"expected two Joy-Con titles in the text, found {len(found)}")
    return sorted(found, key=lambda i: read_string(eng, table[i]).strip() != "Joy-Con Grip")


def patch_titles(src, indexes, words, lang):
    """Same-size copy. A title that wouldn't fit its slot stays as it is."""
    d = bytearray(src)
    table = string_table(d)
    for index, word in zip(indexes, words):
        off = table[index]
        room = min((o for o in table if o > off), default=off) - off
        data = word.encode("utf-16-le")
        if len(data) + 2 > room:
            print(f"{lang}: left a title as it is: {word!r} needs {len(data) + 2} bytes, there are {room}")
            continue
        d[off:off + room] = data + bytes(room - len(data))
    return bytes(d)


def patch_action_tags(src):
    """Gameplay text names actions (JUMP_BTN, INTERACT_BTN) and menus name buttons (A_BTN, B_BTN). The action table in
    runtime/main.c puts jump on Switch A and interact on Switch B, so only the action tags change. Each string only gets shorter."""
    d = bytearray(src)
    table = string_table(d)
    ends = sorted(set(table))
    done = 0
    for off in table:
        s = read_string(d, off)
        new = s.replace("~JUMP_BTN~", "~A_BTN~").replace("~INTERACT_BTN~", "~B_BTN~")
        if new == s:
            continue
        old_len = (len(s) + 1) * 2
        data = new.encode("utf-16-le")
        d[off:off + old_len] = data + bytes(old_len - len(data))
        done += 1
    return bytes(d), done


ESHOP_PARTS = "UI/screenlayout/10_title_menu_parts/10_title_menu_parts_{}.kslt"
ESHOP_TEXTURES = ("GText_DLC", "GText_DLC_on")  # the title menu's "Nintendo eShop" item, a picture per language


LABEL_DIR = Path(__file__).resolve().parent   # pc_settings_label*.rgba: our own art (drawn for this project)
LABEL_FILES = {"GText_DLC": "pc_settings_label.rgba", "GText_DLC_on": "pc_settings_label_on.rgba"}


def pc_settings_label(src):
    """The title menu's eShop item becomes PC SETTINGS (the runtime opens its settings menu instead of the shop):
    our label pictures, raw RGBA at the textures' own sizes, into GText_DLC / GText_DLC_on. A size that doesn't
    match (another game version) leaves that picture blank instead."""
    d = bytearray(src)
    table = read_table(d)
    done = 0
    for name, fname in LABEL_FILES.items():
        if name not in table:
            continue
        w, h, start, size = texture_info(d, table[name])
        path = LABEL_DIR / fname
        px = path.read_bytes() if path.is_file() else b""
        if len(px) != w * h * 4:
            d[start:start + size] = bytes(size)
        else:
            blocks = bytearray(size)
            encode_box(bytearray(px), w, h, blocks, 0, 0, w, h)
            d[start:start + size] = blocks
        done += 1
    return bytes(d), done


def blank_textures(src, names):
    """Same-size copy with the named BC3 textures fully transparent (all-zero blocks: alpha 0)."""
    d = bytearray(src)
    table = read_table(d)
    done = 0
    for name in names:
        if name in table:
            _, _, start, size = texture_info(d, table[name])
            d[start:start + size] = bytes(size)
            done += 1
    return bytes(d), done


COOP_PARTS = "UI/screenlayout/30_online_parts/30_online_parts.ext.kslt"
COOP_LOCAL_LABEL = 241  # mes_system: 240 "ONLINE", 241 "LOCAL", 228/229 their descriptions on the CO-OP screen
COOP_GLOW = {"on": ((255, 224, 0), (238, 190, 64, 170)), "off": ((242, 244, 242), (222, 202, 135, 200))}


def pad_mask(kind, root, size):
    _, polys = read_svg(Path(root) / FOLDER[kind] / "Vector" / (CONTROLLER[kind] + ".svg"))
    cov = coverage(polys, size)
    xs = [i % size for i, c in enumerate(cov) if c > 0.05]
    ys = [i // size for i, c in enumerate(cov) if c > 0.05]
    return cov, min(xs), max(xs), min(ys), max(ys)


def offline_pads(px, w, root, fill, glow):
    """OFFLINE's picture: keep the TV, draw an Xbox and a PlayStation pad where the two Joy-Con were."""
    for y in range(160, w):
        px[y * w * 4:(y + 1) * w * 4] = bytes(w * 4)
    size, r = 100, 4
    for kind, cx in (("xbox", 62), ("playstation", 178)):
        cov, x0, x1, y0, y1 = pad_mask(kind, root, size)
        ox, oy = cx - (x0 + x1) // 2, 202 - (y0 + y1) // 2
        for y in range(size):
            for x in range(size):
                tx, ty = ox + x, oy + y
                if not (0 <= tx < w and 0 <= ty < w):
                    continue
                near = 0.0
                for dy in range(-r, r + 1):
                    for dx in range(-r, r + 1):
                        yy, xx = y + dy, x + dx
                        if 0 <= yy < size and 0 <= xx < size and cov[yy * size + xx] > 0.5:
                            d = (dx * dx + dy * dy) ** 0.5
                            if d <= r:
                                near = max(near, 1 - d / (r + 1))
                o, c, ga = (ty * w + tx) * 4, cov[y * size + x], int(glow[3] * near)
                if c > 0:
                    px[o:o + 4] = bytes((*(int(fill[n] * c + glow[n] * (1 - c)) for n in range(3)), max(int(255 * c), ga)))
                elif ga > px[o + 3]:
                    px[o:o + 4] = bytes((*glow[:3], ga))


def patch_coop_parts(src, root):
    d = bytearray(src)
    table = read_table(d)
    for state, (fill, glow) in COOP_GLOW.items():
        name = "offline_mark_" + state
        w, h, start, size = texture_info(d, table[name])
        px = bytearray(decode_texture(bytes(d), name))
        offline_pads(px, w, root, fill, glow)
        blocks = bytearray(size)
        encode_box(px, w, h, blocks, 0, 0, w, h)
        d[start:start + size] = blocks
    # the LOCAL slot (our rooms) shows ONLINE's globe; the middle ONLINE slot is hidden and skipped
    for state in ("on", "off"):
        _, _, gs, gsize = texture_info(d, table["Internet_mark_" + state])
        _, _, ls, lsize = texture_info(d, table["local_mark_" + state])
        if gsize == lsize:
            d[ls:ls + lsize] = d[gs:gs + gsize]
    data, _ = blank_textures(bytes(d), ("Internet_mark_on", "Internet_mark_off"))
    return data


def coop_labels(src):
    """CO-OP screen text, same-size: the middle (ONLINE) label becomes a space (its slot is hidden), and the LOCAL
    slot shows ONLINE's name and description. Entries are offsets, so they are repointed: 241's own storage holds
    the space for 240, 241 points at 240's text, 229 (LOCAL's description) at 228 (ONLINE's)."""
    d = bytearray(src)
    sections = struct.unpack_from("<9I", d, 4)
    base = max(sections, key=lambda s: struct.unpack_from("<I", d, s)[0])
    table = string_table(d)
    if len(table) <= COOP_LOCAL_LABEL or len(read_string(d, table[241])) < 1:
        return src
    rel = lambda i: struct.unpack_from("<I", d, base + 4 + i * 4)[0]
    online, local, online_desc = rel(240), rel(241), rel(228)
    n = (len(read_string(d, table[241])) + 1) * 2
    d[table[241]:table[241] + n] = " ".encode("utf-16-le") + bytes(n - 2)
    struct.pack_into("<I", d, base + 4 + 240 * 4, local)
    struct.pack_into("<I", d, base + 4 + 241 * 4, online)
    struct.pack_into("<I", d, base + 4 + 229 * 4, online_desc)
    return bytes(d)


def write_copy(root, rel, data):
    out = root / rel
    out.parent.mkdir(parents=True, exist_ok=True)
    tmp = out.with_name(out.name + ".tmp")
    tmp.write_bytes(data)
    tmp.replace(out)


def main():
    if not 3 <= len(sys.argv) <= 6:
        raise SystemExit(__doc__)
    romfs, data_dir = Path(sys.argv[1]), Path(sys.argv[2])
    art_root = Path(sys.argv[3]) if len(sys.argv) >= 4 and sys.argv[3] else DEFAULT_ART
    if len(sys.argv) >= 5:
        if sys.argv[4] not in ("xboxone", "xboxseries", "xbox360"):
            raise SystemExit(f"unknown Xbox model {sys.argv[4]}")
        CONTROLLER["xbox"] = "controller_" + sys.argv[4]
    if len(sys.argv) >= 6:
        if sys.argv[5] not in ("black", "white"):
            raise SystemExit(f"unknown Xbox colour {sys.argv[5]}")
        if sys.argv[5] == "white":
            PAD_LOOK["xbox"] = PAD_LOOK["xbox-white"]
    if not (art_root / FOLDER["xbox"] / "Vector").is_dir():
        raise SystemExit(f"Kenney's Input Prompts not found in {art_root}")
    src = (romfs / ICONS).read_bytes()
    titles = [TITLE.format(lang) for lang in LANGS if (romfs / TITLE.format(lang)).is_file()]
    config_src = (romfs / CONFIG).read_bytes()
    config_px = decode_texture(config_src, "option_btn_config_img")
    listed = [ICONS] + titles + [CONFIG] + list(PAD_ICON_FILES) + [AX_FILE]
    for kind in ("xbox", "playstation"):
        root = data_dir / "prompts" / kind
        icons = icon_set(kind, art_root, src)
        patched = patch_icons(src, icons)
        if len(patched) != len(src):
            raise SystemExit("size changed: refusing to write")
        write_copy(root, ICONS, patched)
        write_copy(root, CONFIG, patch_config(config_src, kind, config_px, icons, art_root))
        write_copy(root, CONFIG_LAYOUT, patch_layout((romfs / CONFIG_LAYOUT).read_bytes()))
        for rel in PAD_ICON_FILES:
            write_copy(root, rel, patch_pad_icons((romfs / rel).read_bytes(), kind, art_root))
        write_copy(root, AX_FILE, patch_ax((romfs / AX_FILE).read_bytes(), kind, art_root))
        # CO-OP screen: OFFLINE shows PC pads; LOCAL (our rooms) shows ONLINE's globe; the ONLINE slot is hidden
        write_copy(root, COOP_PARTS, patch_coop_parts((romfs / COOP_PARTS).read_bytes(), art_root))
        if COOP_PARTS not in listed:
            listed.append(COOP_PARTS)
        # the title menu's Nintendo eShop item becomes PC SETTINGS (runtime/svc_core.c opens the PC Settings menu)
        for lang in LANGS:
            rel = ESHOP_PARTS.format(lang)
            if (romfs / rel).is_file():
                data, n = pc_settings_label((romfs / rel).read_bytes())
                if n:
                    write_copy(root, rel, data)
                    if rel not in listed:
                        listed.append(rel)
        indexes = title_indexes((romfs / STRINGS.format("eng")).read_bytes())
        tagged = 0
        for path in sorted((romfs / "UI" / "string").glob("mes_*.bin")):
            lang = path.stem.rsplit("_", 1)[-1]
            rel = "UI/string/" + path.name
            original = path.read_bytes()
            data = original
            if rel == STRINGS.format(lang) and lang in TITLES:
                data = patch_titles(data, indexes, TITLES[lang], lang)
            data, n = patch_action_tags(data)
            tagged += n
            if rel == STRINGS.format(lang):
                data = coop_labels(data)
            if data != original:
                if len(data) != len(original):
                    raise SystemExit("text size changed: refusing to write")
                write_copy(root, rel, data)
        print(f"{kind}: {tagged} text lines point at the new jump and interact buttons")
        done = 0
        for rel in titles:
            original = (romfs / rel).read_bytes()
            title = patch_press(original, kind, art_root)
            if title is None:
                print(f"{kind}: left title text as it is for {rel}")
            elif len(title) == len(original):
                write_copy(root, rel, title)
                done += 1
        print(f"{kind}: icons, settings picture, controller icons and {done} title texts in {root}")
    # Nintendo set (Nintendo controllers, the keyboard, and PC Settings "Button pictures: Nintendo"): the game's own
    # button icons and text, with the PC changes that aren't about buttons - the CO-OP screen and the PC SETTINGS item.
    # Files left out here load as the game's own (runtime/svc_fs.c, las/host.c).
    root = data_dir / "prompts" / "nintendo"
    write_copy(root, COOP_PARTS, patch_coop_parts((romfs / COOP_PARTS).read_bytes(), art_root))
    for lang in LANGS:
        rel = ESHOP_PARTS.format(lang)
        if (romfs / rel).is_file():
            data, n = pc_settings_label((romfs / rel).read_bytes())
            if n:
                write_copy(root, rel, data)
    for path in sorted((romfs / "UI" / "string").glob("mes_*.bin")):
        lang = path.stem.rsplit("_", 1)[-1]
        rel = "UI/string/" + path.name
        if rel == STRINGS.format(lang):
            original = path.read_bytes()
            data = coop_labels(original)
            if data != original and len(data) == len(original):
                write_copy(root, rel, data)
    print(f"nintendo: CO-OP screen, PC SETTINGS item and CO-OP text in {root}")
    (data_dir / "prompts" / "files.txt").write_text("\n".join(listed) + "\n")


if __name__ == "__main__":
    main()
