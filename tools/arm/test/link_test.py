#!/usr/bin/env python3
"""link_test.py OUT -- the console program with an off-screen Mesa context instead of SDL's video half (testsdl.c, testgame.c), from the objects
of the last build_arm.py, for qemu-arm. The EGL headers come from KHR (an SDL source's src/video/khronos)."""
import os, re, subprocess, sys
HERE = os.path.dirname(os.path.abspath(__file__)); ROOT = os.path.dirname(os.path.dirname(os.path.dirname(HERE))); sys.path.insert(0, os.path.dirname(HERE))
import build_arm as B
W = os.path.join(B.OUT, "test"); os.makedirs(W, exist_ok=True)
out = sys.argv[1]
def cc(src, extra=[]):
    o = os.path.join(W, os.path.splitext(os.path.basename(src))[0] + ".o")
    c = B.compile_cmd(src, o); subprocess.check_call(c[:4] + extra + c[4:] + ["-w"]); return o
src = open(os.path.join(HERE, "testsdl.c")).read()
names = sorted(set(re.findall(r"\bTS_(\w+)\(", src)))
objs = [cc(os.path.join(HERE, "testsdl.c"), ["-I", os.environ.get("KHR", "/tmp/sdl2/src/video/khronos")]), cc(os.path.join(HERE, "testgame.c"))]
sdl = sum([["--redefine-sym", "SDL_%s=TS_%s" % (n, n)] for n in names], [])
for o in open(os.path.join(B.OUT, "objs.txt")).read().split("\n"):
    if not o: continue
    b = os.path.basename(o); red = []
    if re.search(r"arm_window|kos_maple|gl_shim|hold_screen", b): red = list(sdl)
    if b.endswith("hold_screen.o"): red[red.index("SDL_GL_SwapWindow=TS_GL_SwapWindow")] = "SDL_GL_SwapWindow=T_no_swap"
    if re.search(r"gen_tu_main\.o$", b): red = ["--redefine-sym", "scManagerRunScene=T_scManagerRunScene"]
    if re.search(r"sysshim", b): red = ["--redefine-sym", "timer_us_gettime64=T_timer_us_gettime64"]
    if red:
        n = os.path.join(W, b); subprocess.check_call(["arm-linux-gnueabihf-objcopy"] + red + [o, n]); o = n
    objs.append(o)
r = subprocess.run(B.ZIG + ["c++"] + B.TARGET + ["-o", out] + objs + [os.path.join(B.SDL, "libSDL2.a"), "-L" + os.path.join(B.OUT, "link"), "-Wl,--no-as-needed", "-l:libmali.so.1", "-Wl,--gc-sections", "-lm", "-lpthread", "-ldl", "-lrt"], capture_output=True, text=True)
if r.returncode: print(r.stderr[-4000:]); sys.exit(1)
print("linked", out)
