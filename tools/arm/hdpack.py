#!/usr/bin/env python3
"""hdpack.py PACK OUT [--max 512] [--not REGEX] [--any-palette] [--sprites REGEX] [--also LIST] -- a texture pack for emulators (its folder of NAME#sum#format#size... pictures) made into
what the console's program reads (tex_hd.c). Needs Pillow, numpy and etcpak (pip install pillow numpy etcpak).

The pack's pictures are named by what an emulator adds a texture's texels up to. They are made as large as is of use on the console: a quarter of
the pack's (that is 4 to 8 times what the game has) and at most --max texels; a power of two, with all the smaller copies. One without transparency becomes ETC1, half a byte a texel, which the
graphics chip reads as it is; others 16 bits a texel. --sprites: pictures of which there are very many, each shown for a moment: 128 texels at most, 256
colours, and no smaller copies.

The file: "GEHD", version 2, the number of pictures, 0; then for each, sorted by sum, format, size, palette, 24 bytes: u32 sum, u32 the palette's sum (0:
goes with any), u8 format, u8 size (the N64's), u8 kind, u8 levels, u16 width, u16 height, u32 where, u32 bytes; then the pictures, each at a multiple of 16. A sprite's: its 256 colours, and where
its plane of a byte a texel is (those that differ by the palette only share it)."""
import argparse, glob, os, re, struct, sys
from concurrent.futures import ProcessPoolExecutor
ETC1, RGBA4444, RGBA5551, LA88, ROW8, PAL5551, PAL4444 = range(7)

def pot(v):
    p = 1
    while p * 1.42 < v: p *= 2
    return p

def shared(np, imgs):
    """256 colours for several pictures of one drawing at once (a kart's wheels turn by palette): one plane of numbers, a palette for each"""
    h, w = imgs[0].shape[:2]; x = np.concatenate([m.reshape(-1, 4) for m in imgs], 1).astype(np.float32); cost = []; boxes = []
    def add(ix):
        v = x[ix]; d = v - v.mean(0); q = (d * d).sum(0); boxes.append(ix); cost.append((float(q.sum()), int(q.argmax())))
    add(np.arange(len(x)))
    while len(boxes) < 256:
        b = max(range(len(cost)), key=lambda j: cost[j][0]); c, dim = cost[b]
        if c < 1: break
        ix = boxes[b]; v = x[ix, dim]; lo = v <= v.mean()
        if lo.all(): cost[b] = (0.0, 0); continue
        del boxes[b], cost[b]; add(ix[lo]); add(ix[~lo])
    plane = np.zeros(len(x), np.uint8); pals = np.zeros((len(imgs), 256, 4), np.uint16)
    for j, ix in enumerate(boxes): plane[ix] = j; pals[:, j] = np.rint(x[ix].mean(0)).reshape(-1, 4)
    return plane.tobytes(), pals

def small(np, Image, path, W, H):
    a = np.asarray(Image.open(path).convert("RGBA")).astype(np.float32); al = a[..., 3:]; h, w = a.shape[:2]; pre = np.dstack([a[..., :3] * al / 255.0, al])
    s = np.dstack([np.asarray(Image.fromarray(pre[..., c]).resize((W, H), Image.BOX if w % W == 0 and h % H == 0 else Image.LANCZOS)) for c in range(4)]); return np.clip(np.dstack([s[..., :3] * 255.0 / np.maximum(s[..., 3:], 1), s[..., 3]]), 0, 255)

def sprites(job):
    """(one sum's pictures, which differ by palette) -> the plane, width, height, [(kind, palette)]"""
    import numpy as np
    from PIL import Image
    w, h = Image.open(job[0]).size; k = min(1.0, 128 / max(w, h)); W, H = max(4, pot(w * k)), max(4, pot(h * k)); imgs = [np.rint(small(np, Image, p, W, H)).astype(np.uint8) for p in job]
    a = np.stack([m[..., 3] for m in imgs]); hard = ((a > 40) & (a < 215)).mean() < 0.06
    for m in imgs:
        if hard: m[..., 3] = np.where(m[..., 3] >= 128, 255, 0)
        m[m[..., 3] == 0] = 0
    plane, pals = shared(np, imgs); out = []
    for p in pals: out.append((PAL5551, ((p[:, 0] >> 3) << 11 | (p[:, 1] >> 3) << 6 | (p[:, 2] >> 3) << 1 | (p[:, 3] >= 128)).astype("<u2").tobytes()) if hard else (PAL4444, ((p[:, 0] >> 4) << 12 | (p[:, 1] >> 4) << 8 | (p[:, 2] >> 4) << 4 | p[:, 3] >> 4).astype("<u2").tobytes()))
    return plane, W, H, out

def make(job):
    path, most, folder, orig = job
    import numpy as np
    from PIL import Image
    im = Image.open(path).convert("RGBA"); w, h = im.size
    top = min(most, max(256, max(w, h) // 4))
    if min(w, h) <= 64 and max(w, h) >= 8 * min(w, h): top = 1024; k = min(1.0, 1024 / max(w, h), max(8 / min(w, h), 0.4)); W, H = max(4, pot(w * k)), max(4, pot(h * k))     # a strip of a large one
    else: k = min(1.0, top / max(w, h)); W, H = max(4, min(most, pot(w * k))), max(4, min(most, pot(h * k)))
    if w >= 1280 and w * 3 == h * 4: W = H = 1024; orig = None         # a whole picture of the screen
    a = np.asarray(im).astype(np.float32)
    al = a[..., 3]
    clear = al.min() < 250
    if orig and orig[0] >= 2 and orig[1] >= 2:          # 8 times the game's own where the chip can keep it small, 4 times where it can't
        k = 4 if clear else 8; W, H = max(4, min(W, pot(orig[0] * k))), max(4, min(H, pot(orig[1] * k)))
    if clear:
        pre = np.dstack([a[..., :3] * al[..., None] / 255.0, al])
        pre = np.dstack([np.asarray(Image.fromarray(pre[..., c]).resize((W, H), Image.BOX if w % W == 0 and h % H == 0 else Image.LANCZOS)) for c in range(4)])
    else: pre = np.dstack([np.asarray(Image.fromarray(a[..., c]).resize((W, H), Image.LANCZOS)) for c in range(3)] + [np.full((H, W), 255, np.float32)]).clip(0, 255)
    return encode(np, Image, pre, clear)

def encode(np, Image, small, clear):
    """a picture, its colours multiplied by its alpha -> kind, levels, width, height, what the chip reads"""
    import etcpak
    H, W = small.shape[:2]
    if clear:   # what is seen through has a colour too, which the edge's texels are mixed with: that of its surroundings
        low = np.dstack([np.asarray(Image.fromarray(small[..., c]).resize((max(1, W // 16), max(1, H // 16)), Image.BOX).resize((W, H), Image.BILINEAR)) for c in range(4)])
        mean = small.reshape(-1, 4).mean(0)
        col = np.where(small[..., 3:] > 8, small[..., :3] * 255.0 / np.maximum(small[..., 3:], 1), np.where(low[..., 3:] > 1, low[..., :3] * 255.0 / np.maximum(low[..., 3:], 1), mean[:3] * 255.0 / max(mean[3], 1)))
        cur = np.clip(np.dstack([col, small[..., 3]]), 0, 255)
        grey = np.abs(cur[..., 0] - cur[..., 1]).max() < 6 and np.abs(cur[..., 1] - cur[..., 2]).max() < 6
        hard = ((cur[..., 3] > 40) & (cur[..., 3] < 215)).mean() < 0.03
        kind = LA88 if grey else RGBA5551 if hard else RGBA4444
    else:
        cur = small
        kind = ETC1
    out, levels = b"", 0
    while True:
        ch, cw = cur.shape[:2]; u = np.rint(cur).astype(np.uint8)
        if kind == ETC1:
            pad = np.pad(u, ((0, max(0, 4 - ch)), (0, max(0, 4 - cw)), (0, 0)), "edge") if ch < 4 or cw < 4 else u
            pad = np.ascontiguousarray(pad); out += etcpak.compress_etc1_rgb(pad.tobytes(), pad.shape[1], pad.shape[0])
        elif kind == LA88: out += np.ascontiguousarray(u[..., [1, 3]]).tobytes()
        else:
            v = cur.astype(np.float32)
            if kind == RGBA4444: q = np.rint(v / 17).astype(np.uint16); p = q[..., 0] << 12 | q[..., 1] << 8 | q[..., 2] << 4 | q[..., 3]
            else: q = np.rint(v[..., :3] * 31 / 255).astype(np.uint16); p = q[..., 0] << 11 | q[..., 1] << 6 | q[..., 2] << 1 | (v[..., 3] >= 128)
            out += p.astype("<u2").tobytes()
        levels += 1
        if cw == 1 and ch == 1: break
        if cw > 1: cur = (cur[:, 0::2] + cur[:, 1::2]) / 2
        if ch > 1: cur = (cur[0::2] + cur[1::2]) / 2
    return kind, levels, W, H, out

def sizes(pack):
    """the game's own sizes of the textures, where the pack has them (NAME.tdb: name;WxH)"""
    d = {}
    for f in glob.glob(os.path.join(glob.escape(pack), "*.tdb")):
        for l in open(f, encoding="utf-8", errors="replace"):
            m = re.search(r"#([0-9A-Fa-f]{8})#(\d)#(\d).*;(\d+)x(\d+)", l)
            if m: d[(int(m[1], 16), int(m[2]), int(m[3]))] = (int(m[4]), int(m[5]))
    return d

def write(out, all):
    """all: {(sum, format, size, palette): ((kind, levels, width, height, data), what it belongs to)} -> the file, and what was made"""
    keys = sorted(all); made = [all[k][0] for k in keys]
    body, at, same = [], 16 + 24 * len(keys), {}; at = at + 15 & ~15; first = at
    lines = {}
    for i in sorted(range(len(keys)), key=lambda i: (all[keys[i]][1], keys[i])):      # what is used together lies together
        k, (kind, levels, w, h, data) = keys[i], made[i]
        if kind > ROW8:
            pal, plane = data
            if plane not in same: same[plane] = at; body.append(plane + bytes(-len(plane) & 15)); at += len(body[-1])
            data = pal + struct.pack("<I", same[plane])
        new = data not in same
        if new: same[data] = at
        lines[i] = struct.pack("<IIBBBBHHII", k[0], k[3], k[1], k[2], kind, levels, w, h, same[data], len(data))
        if new: data += bytes(-len(data) & 15); body.append(data); at += len(data)
    head = b"".join(lines[i] for i in range(len(keys)))
    with open(out, "wb") as f:
        f.write(struct.pack("<4sIII", b"GEHD", 2, len(keys), 0) + head); f.write(bytes(first - f.tell())); [f.write(b) for b in body]
    n = {}
    for m in made: n[m[0]] = n.get(m[0], 0) + 1
    print("%d pictures, %.1f MB; ETC1 %d, 4444 %d, 5551 %d, grey %d, sprites %d" % (len(keys), at / 1e6, *(n.get(i, 0) for i in range(4)), n.get(5, 0) + n.get(6, 0)))

def main():
    ap = argparse.ArgumentParser(); ap.add_argument("pack"); ap.add_argument("out"); ap.add_argument("--max", type=int, default=512)
    ap.add_argument("--not", dest="no", default="^$"); ap.add_argument("--any-palette", action="store_true"); ap.add_argument("--sprites", default="^$"); ap.add_argument("--also", default=""); o = ap.parse_args(); files = {}
    for f in sorted(glob.glob(os.path.join(glob.escape(o.pack), "**", "*.png"), recursive=True)):
        d = os.path.relpath(f, o.pack).replace(os.sep, "/")
        if re.search(o.no, d): continue
        m = re.search(r"#([0-9A-Fa-f]{8})#(\d)#(\d)(?:#([0-9A-Fa-f]{8}|\$))?_", os.path.basename(f))
        if m: files.setdefault((int(m[1], 16), int(m[2]), int(m[3]), int(m[4], 16) if m[4] and m[4] != "$" and not o.any_palette else 0), (f, d))
    if o.also:          # lines "sum format size FILE": a texture of ours that is one of the pack's pictures, by another sum
        for l in open(o.also, encoding="utf-8"):
            p = l.split(None, 3)
            if len(p) == 4 and l[0] != ";" and os.path.isfile(os.path.join(o.pack, p[3].strip())): files[(int(p[0], 16), int(p[1]), int(p[2]), 0)] = (os.path.join(o.pack, p[3].strip()), p[3].strip())
    size = sizes(o.pack); keys = sorted(files); few = [k for k in keys if re.search(o.sprites, files[k][1])]; group = {}
    for k in few: group.setdefault(k[:3], []).append(k)
    rest = [k for k in keys if k[:3] not in group]
    for k in keys:
        if k[:3] in group and k not in group[k[:3]]: group[k[:3]].append(k)
    with ProcessPoolExecutor() as ex:
        made = dict(zip(rest, ex.map(make, [(files[k][0], o.max, files[k][1], size.get(k[:3])) for k in rest], chunksize=4)))
        for g, (plane, w, h, pals) in zip(list(group), ex.map(sprites, [[files[k][0] for k in g] for g in group.values()], chunksize=4)):
            for k, (kind, pal) in zip(group[g], pals): made[k] = (kind, 1, w, h, (pal, plane))
    write(o.out, {k: (made[k], os.path.dirname(files[k][1])) for k in keys})

if __name__ == "__main__": main()
