#!/usr/bin/env python3
"""Link the console executable.  link_arm.py OUT SDLDIR OBJ...
SDL's KMS/DRM driver calls libdrm, gbm and EGL; on the console those come from libmali.so.1. The program names that
library as one it needs; for the link a stand-in of the same name exports whatever the first link found undefined
(the real one is used at run time). GLES2 calls go through late-bound trampolines (gen_gl_shim.py), drm/gbm calls
through arm/src/drm_shim.c."""
import os, re, subprocess, sys
HERE = os.path.dirname(os.path.abspath(__file__))
out, sdl = sys.argv[1], sys.argv[2]
args = sys.argv[3:]
objs = args[:args.index("--libs")] if "--libs" in args else args
libs = args[args.index("--libs") + 1:] if "--libs" in args else []
ZIG = [sys.executable, "-m", "ziglang"]
TARGET = ["-target", "arm-linux-gnueabihf.2.29", "-mcpu=cortex_a7", "-mfloat-abi=hard", "-mfpu=neon-vfpv4"]
work = os.path.join(os.path.dirname(out), "link"); os.makedirs(work, exist_ok=True)

def link(extra, stubnames, gc=True):
    with open(os.path.join(work, "stub.c"), "w") as f:
        f.write("int agsp_mali_stub;\n" + "".join("void %s(void){}\n" % n for n in stubnames))
    r = subprocess.run(ZIG + ["cc"] + TARGET + ["-shared", "-Wl,-soname,libmali.so.1", "-o", os.path.join(work, "libmali.so.1"), os.path.join(work, "stub.c")], capture_output=True, text=True)
    if r.returncode: sys.stdout.write(r.stderr); sys.exit(1)
    cmd = ZIG + ["c++"] + TARGET + ["-o", out] + objs + extra + ["-Wl,--start-group"] + libs + ["-Wl,--end-group"] + [os.path.join(sdl, "libSDL2.a"), "-L" + work,
           "-Wl,--no-as-needed", "-l:libmali.so.1", "-Wl,--gc-sections", "-lm", "-lpthread", "-ldl", "-lrt"]
    return subprocess.run(cmd, capture_output=True, text=True)

extra, stubs = [], []
for attempt in range(4):
    r = link(extra, stubs)
    if r.returncode == 0: break
    names = sorted(set(re.findall(r"undefined symbol: (\w+)", r.stderr)))
    gl = [n for n in names if re.match(r"gl[A-Z]", n)]
    other = [n for n in names if n not in gl]
    if gl and not extra:
        src = os.path.join(work, "gl_shim.c")
        open(src, "w").write(subprocess.run([sys.executable, os.path.join(HERE, "gen_gl_shim.py")] + gl, capture_output=True, text=True).stdout)
        o = os.path.join(work, "gl_shim.o")
        c = subprocess.run(ZIG + ["cc"] + TARGET + ["-O2", "-I" + sdl, "-I" + os.path.join(sdl, "include"), "-c", src, "-o", o], capture_output=True, text=True)
        if c.returncode: sys.stdout.write(c.stderr); sys.exit(1)
        extra = [o]
        print("gl shim:", len(gl), "calls")
        continue
    if other and all(re.match(r"(drm|gbm_|egl|EGL)", n) for n in other) and not stubs:
        stubs = other; print("libmali provides:", " ".join(other)); continue
    break
lines = r.stderr.splitlines()
if r.returncode:
    undef = sorted(set(re.findall(r"undefined symbol: (.+)", r.stderr)))
    print("link failed: %d undefined symbols" % len(undef))
    for u in undef[:150]: print("  " + u)
    if not undef: print("\n".join(lines[:40]))
    open(os.path.join(work, "link.log"), "w").write(r.stderr)
    sys.exit(1)
open(os.path.join(os.path.dirname(out), "objs.txt"), "w").write("\n".join(objs + extra))     # for tools/arm/test/link_test.py
import shutil; shutil.copy2(out, out + ".unstripped")
subprocess.run(["arm-linux-gnueabihf-strip", out], capture_output=True)
print("linked", out, os.path.getsize(out))
