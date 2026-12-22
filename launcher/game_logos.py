"""Per-game title logos from the games' own menu.pak files (for individual Steam library entries).

The Collection's PS4 menu.pak stores each game's wide title wordmark as a BC1 colour texture plus
a BC4 alpha texture, tiled for the PS4 GPU and stored upside down. The three games keep the same
layout under their own data folders, with their own pak number: Uncharted 1 uses
u1data/build/main/pak19/ps4/menu.pak, Uncharted 2 pak22 and Uncharted 3 pak23. Nothing is
downloaded or bundled: the picture is decoded from the player's own copy when a shortcut is added.
"""
from functools import lru_cache
from pathlib import Path
import struct


class Pak:
    """PS4 pak pages and pointer fixups (layout after alphaZomega's nd_pak.bt)."""

    def __init__(self, data):
        self.data = data
        if len(data) < 0x20 or struct.unpack_from("<I", data, 0)[0] != 0xA79:
            raise ValueError("not a PS4 Uncharted pak")
        n, table, nfix, fixtab, self.tex_size = struct.unpack_from("<IIIII", data, 0x10)
        self.pages = [struct.unpack_from("<III", data, table + 12 * i) for i in range(n)]
        self.fix = {}
        for t in range(nfix):
            _, off, cnt = struct.unpack_from("<III", data, fixtab + 12 * t)
            for i in range(cnt):
                p1, p2, o = struct.unpack_from("<HHI", data, off + 8 * i)
                self.fix[(p1, o)] = p2
        self.tex_base = self.pages[-1][0] + self.pages[-1][1]

    def abs(self, page, off):
        return self.pages[page][0] + off

    def ptr(self, page, off):
        dst = self.fix.get((page, off))
        return None if dst is None else (dst, struct.unpack_from("<Q", self.data, self.abs(page, off))[0])

    def cstr(self, page, off):
        a = self.abs(page, off)
        return self.data[a:self.data.find(b"\0", a)].decode("ascii", "replace")

    def texture_slots(self):
        """{'<file>.tga/<hash>.ndb': absolute offset of its VRAM descriptor}."""
        for p, (base, _, _) in enumerate(self.pages):
            for e in range(struct.unpack_from("<H", self.data, base + 0x12)[0]):
                item = struct.unpack_from("<I", self.data, base + 0x14 + 0x10 * e + 8)[0]
                kind = struct.unpack_from("<Q", self.data, self.abs(p, item) + 8)[0]
                if self.cstr(p, kind) != "TEXTURE_TABLE":
                    continue
                count = struct.unpack_from("<i", self.data, self.abs(p, item) + 0x20)[0]
                names = self.ptr(p, item + 0x30)
                out = {}
                for i in range(count):
                    name, desc = self.ptr(names[0], names[1] + 8 * i), self.ptr(p, item + 0x40 + 8 * i)
                    if name and desc:
                        out["/".join(self.cstr(*name).split("/")[-2:])] = self.abs(*desc)
                return out
        raise ValueError("no TEXTURE_TABLE")


def _morton(x, y):
    return (x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3)


def _texture(pak, slots, basename):
    key = next((name for name in slots if name.split("/", 1)[0].lower() == basename.lower()), None)
    if key is None:
        return None
    desc = slots[key]
    offset = struct.unpack_from("<I", pak.data, desc + 0x08)[0]
    size = struct.unpack_from("<I", pak.data, desc + 0x10)[0]
    fmt, width, height = (struct.unpack_from("<I", pak.data, desc + 0x1C)[0],
                          *struct.unpack_from("<II", pak.data, desc + 0x28))
    start = pak.tex_base + offset
    return fmt, width, height, pak.data[start:start + size]


def _logo_slots(slots, key):
    """(colour slot basename, alpha slot basename) for one game, or None when not present."""
    names = {name.split("/", 1)[0].lower() for name in slots}
    number = key[-1] if key[-1:].isdigit() else ""
    colours = []
    if number:
        colours += [f"logo{number}.tga", f"logo{number}-eng.tga"]
    colours += ["logo.tga", "menu-logo.tga"]
    if number:
        colours += [f"menu-logo{number}.tga"]
    for colour in colours:
        if colour not in names:
            continue
        stem = colour[:-4]
        for alpha in (f"{stem}-alpha.tga", f"{stem}_alpha.tga"):
            if alpha in names:
                return colour, alpha
    return None


def _decode_logo(colour, alpha, width, height):
    """BC1 colour + BC4 alpha, tiled in 8x8-block Morton tiles and stored upside down -> RGBA."""
    from PIL import Image
    if width % 4 or height % 4 or width <= 0 or height <= 0:
        raise ValueError("logo size is not a multiple of 4")
    bw, bh = width // 4, height // 4
    tw = (bw + 7) // 8
    if len(colour) < bw * bh * 8 or len(alpha) < bw * bh * 8:
        raise ValueError("logo texture data is truncated")
    out = bytearray(width * height * 4)
    for by in range(bh):
        for bx in range(bw):
            src = (((by >> 3) * tw + (bx >> 3)) * 64 + _morton(bx & 7, by & 7)) * 8
            cb = colour[src:src + 8]
            ab = alpha[src:src + 8]
            c0 = cb[0] | (cb[1] << 8)
            c1 = cb[2] | (cb[3] << 8)
            r0, g0, b0 = ((c0 >> 11) & 31) * 255 // 31, ((c0 >> 5) & 63) * 255 // 63, (c0 & 31) * 255 // 31
            r1, g1, b1 = ((c1 >> 11) & 31) * 255 // 31, ((c1 >> 5) & 63) * 255 // 63, (c1 & 31) * 255 // 31
            if c0 > c1:
                palette = ((r0, g0, b0), (r1, g1, b1), ((2 * r0 + r1) // 3, (2 * g0 + g1) // 3, (2 * b0 + b1) // 3),
                           ((r0 + 2 * r1) // 3, (g0 + 2 * g1) // 3, (b0 + 2 * b1) // 3))
            else:
                palette = ((r0, g0, b0), (r1, g1, b1), ((r0 + r1) // 2, (g0 + g1) // 2, (b0 + b1) // 2), (0, 0, 0))
            a0, a1 = ab[0], ab[1]
            if a0 > a1:
                apal = (a0, a1, *[((7 - i) * a0 + i * a1) // 7 for i in range(1, 7)])
            else:
                apal = (a0, a1, *[((5 - i) * a0 + i * a1) // 5 for i in range(1, 5)], 0, 255)
            cbits = int.from_bytes(cb[4:8], "little")
            abits = int.from_bytes(ab[2:8], "little")
            for py in range(4):
                y = height - 1 - (by * 4 + py)
                row = (y * width + bx * 4) * 4
                for px in range(4):
                    index = (py * 4 + px) * 2
                    r, g, b = palette[(cbits >> index) & 3]
                    a = apal[(abits >> ((py * 4 + px) * 3)) & 7]
                    out[row + px * 4:row + px * 4 + 4] = bytes((r, g, b, a))
    return Image.frombytes("RGBA", (width, height), bytes(out))


@lru_cache(maxsize=4)
def _load_cached(path, mtime_ns, size, key):
    data = Path(path).read_bytes()
    pak = Pak(data)
    slots = pak.texture_slots()
    pair = _logo_slots(slots, key)
    if pair is None:
        return None
    colour = _texture(pak, slots, pair[0])
    alpha = _texture(pak, slots, pair[1])
    if not colour or not alpha:
        return None
    cfmt, cw, ch, cdata = colour
    afmt, aw, ah, adata = alpha
    if cfmt != 0x47 or afmt != 0x50 or (cw, ch) != (aw, ah):
        return None
    image = _decode_logo(cdata, adata, cw, ch)
    box = image.getchannel("A").getbbox()
    return image.crop(box) if box else None


def game_logo(game_dir, key):
    """The game's wide title logo as an RGBA PIL image, or None when its data is not present."""
    if key not in ("u1", "u2", "u3"):
        return None
    preferred = {"u1": "pak19", "u2": "pak22", "u3": "pak23"}[key]
    main = Path(game_dir) / f"{key}data" / "build" / "main"
    candidates = [main / preferred / "ps4" / "menu.pak"]
    candidates += sorted(path for path in main.glob("pak*/ps4/menu.pak")
                         if path not in candidates)
    for path in candidates:
        try:
            stat = path.stat()
            logo = _load_cached(str(path.resolve()), stat.st_mtime_ns, stat.st_size, key)
        except (OSError, ValueError, struct.error):
            continue
        if logo is not None:
            return logo
    return None
