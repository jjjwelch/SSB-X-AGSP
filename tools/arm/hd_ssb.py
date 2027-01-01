#!/usr/bin/env python3
"""hd_ssb.py ROM PACK OUT --tree DIR --recipe FILE -- finer pictures for the game's textures, made from a texture pack for emulators (GhostlyDark's SSB
Reloaded) into what the console's program reads (Platform/arm/tex_hd.c). The port's textures aren't the N64's any more: a sprite's strips are one texture,
what the N64 repeats or mirrors is written out. So the exporters are run once more, by way of hd_hook.py, which writes down what each texture is made of,
and the pack's pictures are put together in the same way. DIR: the tree they run in (the AGSP Game Tool's app/data/ssbx/exporters.tgz, unpacked); FILE: its recipe.txt.
Needs pillow, numpy, etcpak."""
import argparse, json, os, pickle, re, shlex, shutil, struct, subprocess, sys
from concurrent.futures import ProcessPoolExecutor, ThreadPoolExecutor
HERE = os.path.dirname(os.path.abspath(__file__)); sys.path.insert(0, HERE)
import hdpack as P
FMT = 7                 # (not one of the N64's: our own sum of our own texture)

def compose(job):
    """one of our textures of the pack's pictures"""
    import numpy as np
    from PIL import Image
    W, H, pvr, parts, cols, rows, tex = job
    v = np.frombuffer(bytes.fromhex(tex), "<u2").reshape(H, W).astype(np.int32)
    if pvr == 1: low = np.dstack([(v >> 10 & 31) * 255 / 31, (v >> 5 & 31) * 255 / 31, (v & 31) * 255 / 31, (v >> 15) * 255.0])
    else: low = np.dstack([(v >> 8 & 15) * 17.0, (v >> 4 & 15) * 17.0, (v & 15) * 17.0, (v >> 12) * 17.0])
    seen = (max(cols) + 1, max(rows) + 1); big = max(W, H)
    S = 4 if big <= 64 else 2           # (more is not to be seen at 720 lines, and has to come from the card while a match begins)
    if big >= 256 and min(seen) >= 200: S = 1024 // big if big <= 512 else 1
    cols, rows = np.array(cols), np.array(rows); out = np.zeros((H * S, W * S, 4), np.float32)
    def fine(ix):                       # each texel's own part of the picture, from the other side where it is a mirrored one
        n = len(ix); back = np.zeros(n, bool); back[1:] = ix[1:] < ix[:-1]; back[:-1] |= ix[1:] < ix[:-1]; back &= ~np.append(ix[1:] > ix[:-1], False)
        f = np.tile(np.arange(S), n); b = np.repeat(back, S); still = np.repeat(np.append(False, ix[1:] == ix[:-1]), S); f = np.where(b, S - 1 - f, np.where(still, S - 1, f)); return np.repeat(ix, S) * S + f
    cx = fine(cols); ry = fine(rows); ends = [p[1] for p in parts[1:]] + [1 << 30]
    for (pic, first), end in zip(parts, ends):
        at = (ry >= first * S) & (ry < end * S)
        if not at.any(): continue
        if pic is None:                 # (one that the pack doesn't have: as it is, among the others)
            big_low = np.dstack([np.asarray(Image.fromarray((low[..., c] * (low[..., 3] / 255.0 if c < 3 else 1)).astype(np.float32)).resize((W * S, H * S), Image.BICUBIC)) for c in range(4)]).clip(0, 255); out[at] = big_low[at]; continue
        path, w, h = pic; im = Image.open(P.fetch(path)).convert("RGBA"); a = np.asarray(im).astype(np.float32); al = a[..., 3:] / 255.0; pre = np.dstack([a[..., :3] * al, a[..., 3]])
        pre = np.dstack([np.asarray(Image.fromarray(pre[..., c]).resize((w * S, h * S), Image.BOX if im.size[0] % (w * S) == 0 and im.size[1] % (h * S) == 0 else Image.LANCZOS)) for c in range(4)]).clip(0, 255)
        out[at] = pre[np.minimum(ry[at] - first * S, h * S - 1)][:, np.minimum(cx, w * S - 1)]
    # the port has taken some apart: an alpha with white, a grey without its alpha. Which of these it is, the small one says
    un = np.dstack([out[..., :3] * 255.0 / np.maximum(out[..., 3:], 1), out[..., 3:]]).clip(0, 255); grey = un[..., :3].mean(2); full = np.full_like(grey, 255.0)
    ways = {"as it is": un, "its alpha": np.dstack([full, full, full, un[..., 3]]), "its light as alpha": np.dstack([full, full, full, out[..., :3].mean(2)]), "no alpha": np.dstack([un[..., :3], full]), "its alpha as light": np.dstack([un[..., 3]] * 3 + [full]), "over black": np.dstack([out[..., :3], full])}
    best = None; sx = seen[0] if (cols[:seen[0]] == np.arange(seen[0])).all() else W; sy = seen[1] if (rows[:seen[1]] == np.arange(seen[1])).all() else H; lp = np.dstack([low[..., :3] * low[..., 3:] / 255.0, low[..., 3]])
    for n, u in ways.items():
        p = np.dstack([u[..., :3] * u[..., 3:] / 255.0, u[..., 3]]); s = p.reshape(H, S, W, S, 4).mean((1, 3)); e = float(np.abs(s - lp)[:sy, :sx].mean())        # (what lies past a sprite's edge is no part of it)
        if best is None or e < best[0] - 0.5: best = (e, n, p)
    pre = best[2].astype(np.float32); clear = pre[..., 3].min() < 250
    if low[:sy, :sx, 3].min() >= 255: clear = False
    if not clear: pre[..., 3] = 255
    return P.encode(np, Image, pre, clear), best[0], best[1]

def main():
    ap = argparse.ArgumentParser(); ap.add_argument("rom"); ap.add_argument("pack"); ap.add_argument("out"); ap.add_argument("--tree", required=True); ap.add_argument("--recipe", required=True)
    ap.add_argument("--not", dest="no", default="Hacks|Ports|rt64"); ap.add_argument("--keep", default=""); ap.add_argument("--jobs", type=int, default=0); o = ap.parse_args()
    files = {}
    pack = P.listing(o.pack)
    for d in sorted(pack):
        m = re.search(r"#([0-9A-Fa-f]{8})#(\d)#(\d)(?:#([0-9A-Fa-f]{8}|\$))?_", os.path.basename(d))
        if m and d.lower().endswith(".png") and not re.search(o.no, d): files.setdefault((int(m[1], 16), int(m[2]), int(m[3])), {}).setdefault(int(m[4], 16) if m[4] and m[4] != "$" else 0, pack[d])
    if not files: sys.exit("hd_ssb: no pictures of the kind that this game's packs have (NAME#sum#format#size...) in %s" % o.pack)
    log = os.path.join(o.tree, "hd.jsonl"); sums = os.path.join(o.tree, "hd_sums.bin")
    if not (o.keep and os.path.isfile(log)):
        pickle.dump({k: sorted(v) for k, v in files.items()}, open(sums, "wb")); open(log, "w").close()
        for d in ("romdisk", "disc"): os.makedirs(os.path.join(o.tree, "src", "game", "ssb64", d), exist_ok=True)
        rom = open(o.rom, "rb").read(); open(os.path.join(o.tree, "baserom.z64"), "wb").write(rom)
        cmds = [shlex.split(l) for l in open(o.recipe, encoding="utf-8") if l.strip()]
        cmds = [c for c in cmds if re.search(r"(pack|stage|sprite|effect|itemmodel|scenemodel|particletex|trans|staffroll|shadow|emblem|arrow|magnify|explain|spot|roomwipe)export", c[0])]
        env = dict(os.environ, SSB_DECOMP_DIR=os.path.join(o.tree, "extern", "ssb-decomp-re"), PYTHONUTF8="1", HD_SUMS=sums)
        def run(i):
            part = "%s.%d" % (log, i); r = subprocess.run([sys.executable, os.path.join(HERE, "hd_hook.py")] + cmds[i], cwd=o.tree, env=dict(env, HD_LOG=part), capture_output=True, text=True, encoding="utf-8", errors="replace", creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0)); return i, r, part
        with ThreadPoolExecutor(o.jobs or os.cpu_count() or 2) as ex:
            for i, r, part in ex.map(run, range(len(cmds))):
                if i % 25 == 24 or i + 1 == len(cmds): print("progress %d %d" % (i + 1, len(cmds) * 2), flush=True)
                if r.returncode: print("FAILED", " ".join(cmds[i])[:150], r.stderr[-700:])
                if os.path.isfile(part): open(log, "a").write(open(part).read()); os.remove(part)
    recs = {}
    for l in open(log):
        r = json.loads(l); k = (r["key"], FMT, r["pvr"], 0); recs.setdefault(k, r)
    keys = sorted(recs); jobs = []
    for k in keys:
        r = recs[k]; jobs.append((r["w"], r["h"], r["pvr"], [[None if p is None else (files[tuple(p[:3])][p[3]], p[4], p[5]), f] for p, f in r["parts"]], r["cols"], r["rows"], r["tex"]))
    made, why = {}, {}
    with ProcessPoolExecutor(o.jobs or min(os.cpu_count() or 2, 61)) as ex:
        for k, m in zip(keys, ex.map(compose, jobs, chunksize=8)):
            made[k] = m[0]; why[m[2]] = why.get(m[2], 0) + 1
            if len(made) % 100 == 0: print("progress %d %d" % (len(keys) + len(made), len(keys) * 2), flush=True)
    P.write(o.out, {k: (v, "") for k, v in made.items()}); print("%d of %d textures" % (len(made), len(keys)), why)

if __name__ == "__main__": main()
