#!/usr/bin/env python3
"""Makes a texture pack for testing from a texture dump (docs/graphics.md, "Texture packs").

    python tools/test_texture_pack.py <dump folder> <pack folder> [--scale 4] [--plain KIND] [--bad] [--smaller KIND]

Each dumped texture becomes a picture 4 times as large, each texel a square, tinted by the kind
of file it is in, so a frame shows at a glance which kinds load:

    png      red      PNG, one level (the renderer makes the rest)
    pngmip   magenta  PNG, with a file for each smaller level
    bc1      green    DDS BC1
    bc3      blue     DDS BC3
    bc7      yellow   DDS BC7
    bgra     cyan     DDS, 32 bits a pixel
    wild     grey     a palette texture found by a "$" in its name's palette (PNG)

In the files that bring their smaller levels, those are darker, a step for each. --plain leaves
the colours alone and makes one kind only: with png the frames should be close to the game's
own, and with bc7 the pack is what a real one costs. --bad damages some of the files. --scale 3
gives sizes that are not powers of two, which some drivers treat differently. --smaller gives the
files' smaller levels nothing but black, white, or no bytes other than zero: the frames should
look as they do without it, and the log says how many files have such levels.

A pack made this way holds the game's pictures: keep it out of any repository. Needs Pillow
and NumPy.
"""
import argparse, os, struct
import numpy as np
from PIL import Image

KINDS = ["png", "pngmip", "bc1", "bc3", "bc7", "bgra"]
TINT = {"png": (1, .15, .15), "pngmip": (1, .15, 1), "bc1": (.15, 1, .15), "bc3": (.2, .3, 1),
        "bc7": (1, 1, .1), "bgra": (.1, 1, 1), "wild": (.8, .8, .8)}


def halve(a):
    """The next smaller level: the mean of each 2x2, or of a pair at the end of a side."""
    h, w = a.shape[:2]
    a = a[:max(h // 2 * 2, 1), :max(w // 2 * 2, 1)].astype(np.uint16)
    if h > 1: a = (a[0::2] + a[1::2] + 1) // 2
    if w > 1: a = (a[:, 0::2] + a[:, 1::2] + 1) // 2
    return a.astype(np.uint8)


def blocks(a):
    """The 4x4 blocks as (n, 16, 4) integers, the edges repeated to fill the last ones."""
    h, w = a.shape[:2]
    a = np.pad(a, ((0, -h % 4), (0, -w % 4), (0, 0)), "edge")
    h, w = a.shape[:2]
    return a.reshape(h // 4, 4, w // 4, 4, 4).swapaxes(1, 2).reshape(-1, 16, 4).astype(np.int64)


def fit(c, steps, seen=None):
    """For each block of colours: its darkest and lightest, and how far each texel is between
    them, 0 to steps. Texels outside `seen` do not count."""
    luma = c @ np.array([2, 5, 1][:c.shape[2]])
    dark, light = luma.copy(), luma.copy()
    if seen is not None: dark[~seen], light[~seen] = 1 << 30, -1
    n = np.arange(len(c))
    lo, hi = c[n, dark.argmin(1)], c[n, light.argmax(1)]
    d = hi - lo
    t = ((c - lo[:, None]) * d[:, None]).sum(2) / np.maximum((d * d).sum(1), 1)[:, None]
    return lo, hi, np.clip(np.rint(t * steps), 0, steps).astype(np.int64)


class Bits:
    """Blocks of 128 bits, filled from the lowest."""
    def __init__(self, n): self.v, self.at = np.zeros((n, 2), np.uint64), 0
    def put(self, x, bits):
        x = np.asarray(x).astype(np.uint64)
        k, s = self.at // 64, self.at % 64
        self.v[:, k] |= x << np.uint64(s)
        if s + bits > 64: self.v[:, k + 1] |= x >> np.uint64(64 - s)
        self.at += bits
    def bytes(self): return self.v.astype("<u8").tobytes()


def pack565(c):
    return (c[:, 0] >> 3) << 11 | (c[:, 1] >> 2) << 5 | c[:, 2] >> 3


def colours(b, out, clear):
    """A BC1 colour block. With `clear`, blocks with see-through texels take BC1's form for them."""
    solid = b[:, :, 3] >= 128
    holes = clear & ~solid.all(1)
    lo, hi, q = fit(b[:, :, :3], 3)
    lo2, hi2, q2 = fit(b[:, :, :3], 2, solid)
    lo[holes], hi[holes] = lo2[holes], hi2[holes]
    first, second = pack565(hi), pack565(lo)
    index = np.array([1, 3, 2, 0])[q]                         # four colours: the first end is the larger
    turn = (first < second) & ~holes
    index[turn] = np.array([0, 2, 3, 1])[q][turn]
    index[(first == second) & ~holes] = 0
    index[holes] = np.where(solid, np.array([0, 2, 1])[q2], 3)[holes]
    turn2 = holes & (second > first)                          # three and a hole: the first is not
    index[turn2] = np.where(solid, np.array([1, 2, 0])[q2], 3)[turn2]
    a, c = np.where(turn, second, first), np.where(turn, first, second)
    out.put(np.where(holes, np.minimum(first, second), a), 16)
    out.put(np.where(holes, np.maximum(first, second), c), 16)
    for i in range(16): out.put(index[:, i], 2)


def bc1(a):
    b = blocks(a)
    out = Bits(len(b))
    colours(b, out, True)
    return out.v[:, 0].astype("<u8").tobytes()


def bc3(a):
    b = blocks(a)
    out = Bits(len(b))
    lo, hi, q = fit(b[:, :, 3:], 7)
    out.put(hi[:, 0], 8)
    out.put(lo[:, 0], 8)
    index = np.array([1, 7, 6, 5, 4, 3, 2, 0])[q]
    index[hi[:, 0] == lo[:, 0]] = 0
    for i in range(16): out.put(index[:, i], 3)
    lo, hi, q = fit(b[:, :, :3], 3)
    first, second = pack565(hi), pack565(lo)
    turn = first < second
    index = np.where(turn[:, None], np.array([0, 2, 3, 1])[q], np.array([1, 3, 2, 0])[q])
    index[first == second] = 0
    out.put(np.maximum(first, second), 16)
    out.put(np.minimum(first, second), 16)
    for i in range(16): out.put(index[:, i], 2)
    return out.bytes()


def bc7(a):
    """Mode 5: two ends of 7 bits a colour and 8 of alpha, and four steps between them."""
    b = blocks(a)
    out = Bits(len(b))
    parts = []
    for part in (b[:, :, :3], b[:, :, 3:]):
        lo, hi, q = fit(part, 3)
        turn = q[:, 0] >= 2  # the first index has one bit
        lo[turn], hi[turn] = hi[turn], lo[turn].copy()
        q[turn] = 3 - q[turn]
        parts.append((lo, hi, q))
    out.put(np.full(len(b), 1 << 5), 8)
    for ch in range(3):
        for end in parts[0][:2]: out.put(end[:, ch] >> 1, 7)
    for end in parts[1][:2]: out.put(end[:, 0], 8)
    for _, _, q in parts:
        for i in range(16): out.put(q[:, i], 2 if i else 1)
    return out.bytes()


def dds(levels, kind, zero=False):
    h, w = levels[0].shape[:2]
    four = {"bc1": b"DXT1", "bc3": b"DXT5", "bc7": b"DX10", "bgra": None}[kind]
    head = struct.pack("<4s7I44x", b"DDS ", 124, 0x21007, h, w, 0, 0, len(levels))
    if four: head += struct.pack("<II4s5I", 32, 4, four, 0, 0, 0, 0, 0)
    else: head += struct.pack("<II4s5I", 32, 0x41, b"\0" * 4, 32, 0xFF0000, 0xFF00, 0xFF, 0xFF000000)
    head += struct.pack("<5I", 0x401008, 0, 0, 0, 0)
    if kind == "bc7": head += struct.pack("<5I", 98, 3, 0, 1, 0)
    code = {"bc1": bc1, "bc3": bc3, "bc7": bc7, "bgra": lambda a: a[:, :, [2, 1, 0, 3]].tobytes()}[kind]
    return head + b"".join(bytes(len(code(a))) if zero and l else code(a) for l, a in enumerate(levels))


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("dump"); p.add_argument("out")
    p.add_argument("--scale", type=int, default=4)
    p.add_argument("--plain", choices=KINDS)
    p.add_argument("--bad", action="store_true")
    p.add_argument("--smaller", choices=["black", "white", "zero"])
    o = p.parse_args()
    names = sorted(f[:-4] for f in os.listdir(o.dump) if f.startswith("tex1_") and f.endswith(".png") and "_mip" not in f)
    count, size = {}, 0
    for i, name in enumerate(names):
        kind = o.plain or KINDS[i % len(KINDS)]
        folder = os.path.join(o.out, kind)  # packs can have folders in them
        parts = name.split("_")
        paletted = len([x for x in parts if len(x) == 16]) == 2
        if paletted and not o.plain and i % 4 == 0:
            kind = "wild"
            parts[-2] = "$"
            name = "_".join(parts)
        os.makedirs(folder, exist_ok=True)
        src = np.asarray(Image.open(os.path.join(o.dump, names[i] + ".png")).convert("RGBA"))
        a = src.astype(np.float32)
        if not o.plain:
            grey = a[:, :, :3].mean(2, keepdims=True) * .6 + 90
            a[:, :, :3] = grey * np.array(TINT[kind], np.float32)
        base = np.clip(a, 0, 255).astype(np.uint8)
        levels = [base.repeat(o.scale, 0).repeat(o.scale, 1)]
        while max(levels[-1].shape[:2]) > 1: levels.append(halve(levels[-1]))
        if not o.plain:
            for l in range(1, len(levels)): levels[l][:, :, :3] = levels[l][:, :, :3] * .85 ** l
        if o.smaller:
            for l in range(1, len(levels)): levels[l][:] = {"black": (0, 0, 0, 255), "white": 255, "zero": 0}[o.smaller]
        path = os.path.join(folder, name)
        if kind in ("png", "wild", "pngmip"):
            files = levels if kind == "pngmip" else levels[:1]
            for l, im in enumerate(files): Image.fromarray(im).save(path + (f"_mip{l}" if l else "") + ".png")
            size += sum(im.size for im in files)
        else:
            data = dds(levels, kind, o.smaller == "zero")
            if o.bad and i % 3 == 0: data = data[:140]
            with open(path + ".dds", "wb") as f: f.write(data)
            size += len(data)
        if o.bad and kind == "png":
            how = i // len(KINDS) % 5
            with open(path + ".png", "rb") as f: data = bytearray(f.read())
            if how == 0: data = data[:len(data) // 2]
            elif how == 1: data = b""
            elif how == 2: data[16:20] = struct.pack(">I", 60000)
            elif how == 3: data = b"this is not a picture"
            else:
                side = 8193
                Image.fromarray(np.zeros((4, side, 4), np.uint8)).save(path + ".png")
                data = None
            if data is not None:
                with open(path + ".png", "wb") as f: f.write(data)
        if o.bad and kind == "pngmip" and len(levels) > 2:
            Image.fromarray(levels[1]).save(path + "_mip2.png")  # the wrong size
        count[kind] = count.get(kind, 0) + 1
    if o.bad:
        with open(os.path.join(o.out, "my picture.png"), "wb") as f: f.write(b"not a texture's name")
    print(f"{sum(count.values())} textures, {size >> 20} MB as loaded:", count)


main()
