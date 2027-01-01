"""hd_hook.py SCRIPT ARGS... -- runs one of tools/export's scripts as it is, and writes down which of the N64's textures each texture that comes out of it
was made from: for finer pictures of them (hd_ssb.py, which runs this). HD_SUMS: the pack's sums (pickled), HD_LOG: the list, a line of JSON a texture."""
import json, os, pickle, runpy, struct, sys
HERE = os.path.dirname(os.path.abspath(__file__)); TOOLS = os.path.dirname(HERE)
SCRIPT = os.path.abspath(sys.argv[1]); TREE = os.path.dirname(os.path.dirname(SCRIPT))
sys.path[:0] = [os.path.join(TREE, "lib"), os.path.join(TREE, "export")]
SUMS = pickle.load(open(os.environ["HD_SUMS"], "rb")); M = 0xFFFFFFFF; BITS = (4, 8, 16, 32); seen = set(); out = open(os.environ["HD_LOG"], "a")

def crc(d, at, siz, w, h, stride):
    """what the emulators add a texture up to (src: GLideN64's RiceCRC32)"""
    line = (w << siz) >> 1; c = e = 0; n = len(d)
    if at < 0 or at + stride * (h - 1) + line > n: return None
    for y in range(h - 1, -1, -1):
        for x in range(line - 4, -1, -4):
            o = at + x
            if o & 3: w4 = d[o ^ 3] | d[(o + 1) ^ 3] << 8 | d[(o + 2) ^ 3] << 16 | d[(o + 3) ^ 3] << 24
            else: w4 = int.from_bytes(d[o:o + 4], "big")
            e = w4 ^ x; c = ((c << 4 | c >> 28) + e) & M
        c = (c + (e ^ y)) & M; at += stride
    return c

def palette_sum(d, at, siz, w, h, stride, pal):
    most = 0
    for y in range(h):
        for b in d[at + y * stride:at + y * stride + ((w << siz) >> 1)]: most = max(most, b >> 4, b & 15) if siz == 0 else max(most, b)
    p = struct.pack(">%dH" % len(pal), *pal) + bytes(8); c = e = 0
    for x in range((most + 1) * 2 - 4, -1, -4):
        o = x
        w4 = int.from_bytes(p[o:o + 4], "big") if not o & 3 else p[o ^ 3] | p[(o + 1) ^ 3] << 8 | p[(o + 2) ^ 3] << 16 | p[(o + 3) ^ 3] << 24
        e = w4 ^ x; c = ((c << 4 | c >> 28) + e) & M
    return (c + e) & M

def find(d, at, fmt, siz, stride, sizes, pal):
    """the pack's picture of it: [sum, format, size, palette's sum or 0, width, height]"""
    done = set()
    for w, h in sizes:
        if w < 1 or h < 1 or (w, h) in done: continue
        done.add((w, h)); c = crc(d, at, siz, w, h, stride); there = SUMS.get((c, fmt, siz))
        if there is None: continue
        if fmt != 2: return [c, fmt, siz, 0, w, h]
        p = palette_sum(d, at, siz, w, h, stride, pal)
        return [c, fmt, siz, p if p in there else 0 if 0 in there else sorted(there)[0], w, h]
    return None

def key(words):
    """the texels' own sum: gpu_arm.c's tex_sum"""
    b = struct.pack("<%dH" % len(words), *words); h = 2166136261
    for v in struct.unpack("<%dI" % (len(b) // 4), b): h = ((h ^ v) * 16777619) & M
    return h

def put(words, pvr, w, h, parts, cols, rows):
    """parts: [the picture, its first row in ours]; cols, rows: which of its columns, and of all the parts' rows, each of ours shows"""
    k = key(words)
    if (k, pvr, w, h) in seen: return
    seen.add((k, pvr, w, h))
    if not any(p[0] for p in parts) and not os.environ.get("HD_ALL"): return
    print(json.dumps(dict(key=k, pvr=pvr, w=w, h=h, by=os.path.basename(SCRIPT), parts=parts, cols=cols, rows=rows, tex=struct.pack("<%dH" % len(words), *words).hex())), file=out)

import ssb_assets as A
last = [None]; bake, enc = A.bake_tile, A.pvr_encoding

def bake_tile(d, t):
    r = bake(d, t); texels, W, H, cu, cv = r; rw, _ = A._axis_plan(t.masks, t.cms, t.ext_w, t.force[0]); rh, _ = A._axis_plan(t.maskt, t.cmt, t.ext_h, t.force[1]); ow, oh = A._pot(rw), A._pot(rh)
    cols = [A._axis_fetch(min(x, rw - 1), t.masks, t.cms, t.ext_w, t.phys_w) for x in range(ow)]; rows = [A._axis_fetch(min(y, rh - 1), t.maskt, t.cmt, t.ext_h, t.phys_h) for y in range(oh)]
    cols = [cols[min(x, ow - 1) if cu else x % ow] for x in range(W)]; rows = [rows[min(y, oh - 1) if cv else y % oh] for y in range(H)]
    w = min(t.ext_w, 1 << t.masks) if t.masks else t.ext_w; h = min(t.ext_h, 1 << t.maskt) if t.maskt else t.ext_h
    d8 = bytes(d); at = t.img + t.origin * BITS[t.siz] // 8; stride = t.stride * BITS[t.siz] // 8
    pal = t.tlut if t.fmt == 2 and t.pal < 0 else (0,) * 16
    last[0] = (find(d8, at, t.fmt, t.siz, stride, [(w, h), (w, t.phys_h), (t.phys_w, h), (t.phys_w, t.phys_h), (t.stride, t.phys_h), (1 << t.masks, 1 << t.maskt)], pal), W, H, cols, rows)
    return r

def pvr_encoding(texels, paletted):
    r = enc(texels, paletted)
    if last[0] and not paletted:
        pic, W, H, cols, rows = last[0]; last[0] = None
        if len(r[1]) == W * H: put(r[1], {A.PVRTEX_ARGB1555: 1, A.PVRTEX_ARGB4444: 2}[r[0]], W, H, [[pic, 0]], cols, rows)
    return r
A.bake_tile, A.pvr_encoding = bake_tile, pvr_encoding

def rgba(v): return ((v << 1) & 0xFFFF) | v >> 15                # (the PVR's order of a colour's bits -> the N64's)

def sprites(S):
    plain = S["stitch"]
    def stitch(f, sp, lut=None):
        r = plain(f, sp, lut); pvrfmt, texw, texh, imgw, imgh, data, row0 = r; parts = []; siz = sp["bmsiz"]; real = 0 if siz == S["G_IM_SIZ_4c"] else siz
        pal = [rgba(v) for v in (sp["lut"] if lut is None else lut) or ()]
        for i, st in enumerate(sp["strips"]):
            wi = st["width_img"]; stride = wi * BITS[real] // 8; d = f; at = st["buf"]
            if siz == S["G_IM_SIZ_4c"]:
                d = bytearray()
                for b in f[at:at + (stride * st["actual_height"] + 1) // 2]: d.append((S["nib2"](b >> 6) << 4) | S["nib2"]((b >> 4) & 3)); d.append((S["nib2"]((b >> 2) & 3) << 4) | S["nib2"](b & 3))
                at = 0
            hs = [st["actual_height"], sp["bmheight"], sp["bmhreal"], row0[i + 1] - row0[i] if i + 1 < len(row0) else imgh - row0[i]]
            parts.append([find(bytes(d), at, sp["bmfmt"], real, stride, [(w, h) for h in hs for w in (st["width"], wi)], pal), row0[i]])
        put(struct.unpack("<%dH" % (len(data) // 2), data), 1 if pvrfmt == S["PVRFMT_ARGB1555"] else 2, texw, texh, parts, [min(x, imgw - 1) for x in range(texw)], [min(y, imgh - 1) for y in range(texh)])
        return r
    S["stitch"] = stitch

def particles(S):
    plain, tw = S["convert"], S["twiddle_16bpp"]; flat = []
    def twiddle(words, w, h): flat.append(list(words)); return tw(words, w, h)
    S["twiddle_16bpp"] = twiddle
    def convert(d, t):
        del flat[:]; r = plain(d, t); fmt, W, H, frames = r; w, h = t["width"], t["height"]; n = t["count"]; d8 = bytes(d)
        for i, words in enumerate(flat[-n:] if n else []):
            pal = S["tlut_words"](d, t["data"][n:][0 if t["flags"] & 1 else i], 16 if t["siz"] == 0 else 256) if t["fmt"] == 2 else ()
            put(words, 1 if fmt == A.PVRTEX_ARGB1555 else 2, W, H, [[find(d8, t["data"][i], t["fmt"], t["siz"], (w * BITS[t["siz"]] + 7) // 8, [(w, h)], pal), 0]], [min(x, w - 1) for x in range(W)], [min(y, h - 1) for y in range(H)])
        return r
    S["convert"] = convert

def stage(S):
    plain = S["read_wallpaper"]
    def wall(rom, which):
        r = plain(rom, which)
        if r is None: return r
        L, half, word = S["L"], S["be16s"], struct.unpack_from; cfg = S["STAGES"][which]; f, e, intern, sites, ids = L.file_info(rom, cfg["map_file"])
        fid, at = {s: (t, o) for (s, o), t in zip(sites, ids)}[S["ground_off"](cfg["map_file"]) + 0x48]; f, _, intern, sites, ids = L.file_info(rom, fid); ext = {s: o for (s, o), t in zip(sites, ids)}
        ptr = lambda o: ext[o] if o in ext else intern[o]
        texw, texh, imgw, imgh, data = r; rows = half(f, at + 44); maps = ptr(at + 52); d = bytes(f); parts = []
        for i in range(half(f, at + 40)):
            if i * rows >= imgh: break
            o = maps + i * 16; wi = half(f, o + 2); real = half(f, o + 12); parts.append([find(d, ptr(o + 8), 0, 2, wi * 2, [(w, h) for h in (rows, real, rows + 1, half(f, at + 46), imgh - i * rows) for w in (half(f, o), wi)], ()), i * rows])
        put(struct.unpack("<%dH" % (len(data) // 2), data), 1, texw, texh, parts, [min(x, imgw - 1) for x in range(texw)], [min(y, imgh - 1) for y in range(texh)])
        return r
    S["read_wallpaper"] = wall

# the script itself, with its own functions wrapped once they are there
name = os.path.basename(SCRIPT); src = open(SCRIPT, encoding="utf-8").read(); sys.argv = sys.argv[1:]
hook = {"ssb_stageexport.py": stage, "ssb_spriteexport.py": sprites, "ssb_particletexexport.py": particles}
for m, f in hook.items():
    if m != name and os.path.isfile(os.path.join(TREE, "export", m)) and m[:-3] in src: f(vars(__import__(m[:-3])))
g = {"__name__": "__main__", "__file__": SCRIPT, "__builtins__": __builtins__}
i = src.rfind('\nif __name__ == "__main__":'); assert i > 0, name
exec(compile(src[:i], SCRIPT, "exec"), g)
if name in hook: hook[name](g)
exec(compile("\n" * src[:i].count("\n") + src[i:], SCRIPT, "exec"), g)
