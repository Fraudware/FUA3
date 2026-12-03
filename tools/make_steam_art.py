"""Steam library artwork for the "Add to Steam" shortcut, made on the player's PC from their own game data.

    make_steam_art.py <romfs folder> <output folder>
    make_steam_art.py --icon <romfs folder> <output .ico>    (the launcher and game window icon, see make_icon)

Reads the game's own key art (UI/screenlayout/81_gallery_art_fullscreen_img/img_keyart_L, the gallery's) and title
logo (UI/screenlayout/10_title_menu_01, "logo") and composes Steam's four custom images:
    cover.png  600 x 900   library cover (portrait), key art with the logo at the bottom
    hero.png   1920 x 620  banner at the top of the game's page
    logo.png   the logo alone, transparent, shown over the banner
    wide.png   920 x 430   wide capsule (recent games), logo left, heroes right
No artwork ships with FUA3: everything comes from the player's dump. Exit 0 and four files, else a message and exit 1.
Pure Python (the bundled interpreter), a few seconds.
"""
import importlib.util
import struct
import sys
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent


def load_kslt_tools():
    """the KSLT reader and BC3 decoder of make_mua3_prompts.py (shipped next to this file)"""
    spec = importlib.util.spec_from_file_location("mua3_prompts", HERE / "make_mua3_prompts.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class Img:
    def __init__(self, w, h, px=None):
        self.w, self.h = w, h
        self.px = bytearray(px) if px is not None else bytearray(w * h * 4)

    def crop(self, x0, y0, w, h):
        out = Img(w, h)
        for y in range(h):
            s = ((y0 + y) * self.w + x0) * 4
            out.px[y * w * 4:(y + 1) * w * 4] = self.px[s:s + w * 4]
        return out

    def resize(self, w, h):
        """area average when shrinking, bilinear when enlarging"""
        out = Img(w, h)
        sx, sy = self.w / w, self.h / h
        src, sw = self.px, self.w
        for y in range(h):
            if sy >= 1:
                ya, yb = int(y * sy), max(int(y * sy) + 1, int((y + 1) * sy))
                ys = range(ya, min(yb, self.h))
                for x in range(w):
                    xa, xb = int(x * sx), max(int(x * sx) + 1, int((x + 1) * sx))
                    acc = [0, 0, 0, 0]; n = 0
                    for yy in ys:
                        row = yy * sw
                        for xx in range(xa, min(xb, sw)):
                            o = (row + xx) * 4
                            acc[0] += src[o]; acc[1] += src[o + 1]; acc[2] += src[o + 2]; acc[3] += src[o + 3]; n += 1
                    o = (y * w + x) * 4
                    out.px[o:o + 4] = bytes(v // n for v in acc)
            else:
                fy = (y + 0.5) * sy - 0.5; y0 = max(0, int(fy)); y1 = min(self.h - 1, y0 + 1); ty = max(0.0, fy - y0)
                for x in range(w):
                    fx = (x + 0.5) * sx - 0.5; x0 = max(0, int(fx)); x1 = min(sw - 1, x0 + 1); tx = max(0.0, fx - x0)
                    a, b, c, d = (y0 * sw + x0) * 4, (y0 * sw + x1) * 4, (y1 * sw + x0) * 4, (y1 * sw + x1) * 4
                    o = (y * w + x) * 4
                    for k in range(4):
                        top = src[a + k] + (src[b + k] - src[a + k]) * tx
                        bot = src[c + k] + (src[d + k] - src[c + k]) * tx
                        out.px[o + k] = int(top + (bot - top) * ty + 0.5)
        return out

    def paste(self, other, x0, y0):
        """alpha-blend other over this image at (x0, y0)"""
        for y in range(other.h):
            ty = y0 + y
            if ty < 0 or ty >= self.h:
                continue
            for x in range(other.w):
                tx = x0 + x
                if tx < 0 or tx >= self.w:
                    continue
                s = (y * other.w + x) * 4
                a = other.px[s + 3]
                if not a:
                    continue
                o = (ty * self.w + tx) * 4
                if a == 255:
                    self.px[o:o + 3] = other.px[s:s + 3]
                else:
                    for k in range(3):
                        self.px[o + k] = (other.px[s + k] * a + self.px[o + k] * (255 - a) + 127) // 255
                self.px[o + 3] = max(self.px[o + 3], a)

    def opaque(self):
        for i in range(3, len(self.px), 4):
            self.px[i] = 255
        return self

    def save(self, path):
        raw = b"".join(b"\x00" + bytes(self.px[y * self.w * 4:(y + 1) * self.w * 4]) for y in range(self.h))
        def chunk(t, b):
            return struct.pack(">I", len(b)) + t + b + struct.pack(">I", zlib.crc32(t + b) & 0xFFFFFFFF)
        Path(path).write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", self.w, self.h, 8, 6, 0, 0, 0))
                               + chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))


def texture(mod, path, name):
    d = Path(path).read_bytes()
    w, h, _, _ = mod.texture_info(d, mod.read_table(d)[name])
    return Img(w, h, mod.decode_texture(d, name))


def bars(img):
    """rows of black bars at the top and bottom of the key art: (first, last) row with picture"""
    def dark(y):
        row = img.px[y * img.w * 4:(y + 1) * img.w * 4]
        return max(row[k] for k in range(0, len(row), 16) if k % 4 != 3) < 12
    top = 0
    while top < img.h // 4 and dark(top):
        top += 1
    bot = img.h - 1
    while bot > img.h * 3 // 4 and dark(bot):
        bot -= 1
    return top, bot


def png_bytes(img):
    raw = b"".join(b"\x00" + bytes(img.px[y * img.w * 4:(y + 1) * img.w * 4]) for y in range(img.h))
    def chunk(t, b):
        return struct.pack(">I", len(b)) + t + b + struct.pack(">I", zlib.crc32(t + b) & 0xFFFFFFFF)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", img.w, img.h, 8, 6, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))


def make_icon(romfs, out_file):
    """FUA3's window and taskbar icon: Spider-Man from the game's key art (the square the launcher and game windows
    show), 256 down to 16 pixels (256 as PNG, the rest as bitmaps). Made on the player's PC from their own dump;
    the launcher and FUA3.exe load it from cache\\fua3.ico."""
    art_file = Path(romfs) / "UI" / "screenlayout" / "81_gallery_art_fullscreen_img" / "img_keyart_L.kslt"
    if not art_file.is_file():
        print("The game's key art was not found under", romfs); return 1
    art = texture(load_kslt_tools(), art_file, "img_keyart_L").opaque()
    top, bot = bars(art)
    art = art.crop(0, top, art.w, bot - top + 1)
    # (1600 x 902 without the bars: Spider-Man's head and raised hand, left of Captain Marvel)
    x, y, s = int(art.w * 692 / 1600), int(art.h * 248 / 902), int(art.w * 192 / 1600)
    face = art.crop(x, y, s, s)
    def dib(img):   # 32-bit bitmap entry (what Windows reads at the small sizes): BGRA bottom-up, then an empty AND mask
        rows = [bytes(img.px[y * img.w * 4:(y + 1) * img.w * 4]) for y in range(img.h - 1, -1, -1)]
        bgra = b"".join(bytes(r[i + k] for i in range(0, len(r), 4) for k in (2, 1, 0, 3)) for r in rows)
        mask = bytes(((img.w + 31) // 32) * 4 * img.h)
        return struct.pack("<IiiHHIIiiII", 40, img.w, img.h * 2, 1, 32, 0, len(bgra) + len(mask), 0, 0, 0, 0) + bgra + mask
    sizes = (256, 64, 48, 32, 24, 16)
    pngs = [png_bytes(face.resize(n, n)) if n == 256 else dib(face.resize(n, n)) for n in sizes]
    head = struct.pack("<HHH", 0, 1, len(sizes))
    offset = 6 + 16 * len(sizes); entries = b""
    for n, p in zip(sizes, pngs):
        entries += struct.pack("<BBBBHHII", n % 256, n % 256, 0, 0, 1, 32, len(p), offset); offset += len(p)
    out_file = Path(out_file); out_file.parent.mkdir(parents=True, exist_ok=True)
    tmp = out_file.with_suffix(".tmp")
    tmp.write_bytes(head + entries + b"".join(pngs)); tmp.replace(out_file)
    print("App icon made:", out_file)
    return 0


def main():
    if len(sys.argv) == 4 and sys.argv[1] == "--icon":
        return make_icon(sys.argv[2], sys.argv[3])
    if len(sys.argv) != 3:
        print(__doc__); return 1
    romfs, out = Path(sys.argv[1]), Path(sys.argv[2])
    layouts = romfs / "UI" / "screenlayout"
    art_file = layouts / "81_gallery_art_fullscreen_img" / "img_keyart_L.kslt"
    logo_file = layouts / "10_title_menu_01" / "10_title_menu_01.kslt"
    if not art_file.is_file() or not logo_file.is_file():
        print("The game's key art or title logo was not found under", romfs); return 1
    mod = load_kslt_tools()
    art = texture(mod, art_file, "img_keyart_L").opaque()
    logo = texture(mod, logo_file, "logo")
    top, bot = bars(art)
    art = art.crop(0, top, art.w, bot - top + 1)          # (1600 x ~900, no black bars)
    out.mkdir(parents=True, exist_ok=True)

    # cover 600 x 900: the heroes' middle (Wolverine at the centre), the logo at the bottom
    ch = art.h; cw = ch * 2 // 3
    cx = min(max(int(art.w * 0.60) - cw // 2, 0), art.w - cw)
    cover = art.crop(cx, 0, cw, ch).resize(600, 900)
    lw = 540; lg = logo.resize(lw, logo.h * lw // logo.w)
    cover.paste(lg, (600 - lw) // 2, 900 - lg.h - 24)
    cover.save(out / "cover.png")

    # hero 1920 x 620: the faces band, edge to edge
    big = art.resize(1920, art.h * 1920 // art.w)
    hero = big.crop(0, min(int(big.h * 0.05), big.h - 620), 1920, 620)
    hero.save(out / "hero.png")

    # logo: as the game has it, transparent around it
    logo.save(out / "logo.png")

    # wide 920 x 430: the key art at full height, moved right so the heroes start after the logo; its open space on the
    # left (stars) fills the strip it leaves
    ws = art.resize(art.w * 430 // art.h, 430)
    shift = 920 - ws.w
    wide = Img(920, 430)
    for y in range(430):   # (the strip mirrored at the join: no visible seam)
        for x in range(shift):
            s = (y * ws.w + min(shift - 1 - x, ws.w - 1)) * 4
            wide.px[(y * 920 + x) * 4:(y * 920 + x) * 4 + 4] = ws.px[s:s + 4]
    wide.paste(ws, shift, 0)
    lw = 380; lg = logo.resize(lw, logo.h * lw // logo.w)
    wide.paste(lg, 16, (430 - lg.h) // 2)
    wide.save(out / "wide.png")
    print("Steam artwork made in", out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
