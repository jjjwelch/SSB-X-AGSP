# SSB-X for the AGSP console (RK3036, 2x Cortex-A7, Mali-400 MP, SDL2 KMSDRM)

Native `.arm` port of this Xbox port: the Dreamcast game code (src/dc, the decomp) is compiled unchanged for
32-bit ARM Linux (zig cc, `arm-linux-gnueabihf.2.29`), and the KallistiOS slice it runs on is reimplemented in
`Platform/arm/` (a copy of Platform/xbox with Win32/D3D8/XInput/DirectSound swapped for pthreads, POSIX files,
GLES2, ALSA and SDL2 joysticks). Built by `tools/arm/build_arm.py`. The Windows "AGSP Game Tool" (jjjwelch/AGSPGameTool,
app/ssbx_conv.py + app/data/ssbx) converts the user's own US v1.0 ROM into `data/` and packages
`Games/Native/Super Smash Bros/`.

The first ARM build of this port was written in an earlier session and its source was lost in a container reset;
this file records what that build was and what it learned, so none of it is rediscovered. (Binary of that build:
AGSPGameTool app/data/ssbx/Super Smash Bros.arm; its logs showed ~60 fps in matches.)

## What the earlier build did (all of it worked on the console)
* Render at the game's own 640x480 (not native), stretched by the GPU to the full 1280x720 window (no plane
  scaling: it left a bar; `keep43` keeps 4:3 with side bars). `depth16 rgb565` ini words: 16-bit depth/colour.
* GLES2: one small shader per drawing state (~68), all built at start, because the one big shader with `if`
  branches was far too slow on the Mali-400 (texturing was the cost). Texture coordinates highp (fallback mediump).
* Face culling had to be flipped relative to the first guess (stages and fighter parts vanished otherwise).
* PVR texture memory + palette RAM kept as on the PVR; textures untwiddled (16-bit, paletted, VQ) when a polygon names
  them. The texture table slot must be REUSED when dead (it filled after long demo loops and broke all textures).
* Overlay `.bss` statics: `#pragma clang section bss="ovlN_noload"` so lld makes `__start_/__stop_ovlN_noload`.
* GObj coroutines (src/dc/sysshim.c osCreateThread/osStartThread/osStopThread): ucontext (makecontext/swapcontext)
  inside the main thread, NOT kernel threads handing off by semaphores (that cost ~25% of the main thread with 3+
  fighters). Stack 64 KB each.
* The game's own 60-tick clock holds each tick to its slot (matches draw every 2nd tick = 30 fps; menus ~60);
  late ticks made up to 3, a long stall restarts the clock. `nopace` ini word turns it off.
* Vertex buffers: ring of 6, refilled in place. Opaque batches merged across interleaved translucent triangles
  (450 -> 215 draws/frame). Redundant GL state (depth/cull/blend) skipped, but the memory MUST be reset at
  frame start and render-target switches or it shows blocky glitches.
* Boss-stage fog uses the PVR's secondary accumulation buffer; its opaque first pass drew a big square. Skipped.
* GPU clock 304 -> 400 MHz via devfreq while running (restored at exit), `noboost` ini word disables.
* Home held ~1 s quits. Fault handler logs registers/stack. `ssbx.log` perf: line each second.
* Pad (by position; DualSense names): Square=Attack, Circle=Special, Cross=Jump in a match / A in menus,
  Triangle or right stick (>~60%) = smash attack (A + snap stick), L1/R1=Shield (Z), L2/R2=Grab (R), D-pad=taunt
  (costume in char select), Options=Start. Console stock pad: A=Attack, B=Special, bumpers Shield/Grab;
  `joymap.txt` = five raw button numbers A B L R Start, default `1 3 17 0 6`.
* No black border cropping (the game's own black inset was removed instead of zooming).
* Audio: the Xbox port's software AICA (64 channels, Yamaha ADPCM/PCM, reverb) mixed on the CPU into ALSA "default".
* Saves: VMU emulated in a save folder.

## Lessons from the SSB rebuild (carry to every port)
* **The console's libmali.so.1 does NOT export the DRM/GBM calls** SDL's KMSDRM driver makes (drmModeFreeResources, gbm_*...).
  Without a shim the .arm dies at start: `symbol lookup error: undefined symbol: drmModeFreeResources`
  (launch.log rc=127, in `<Game>.err`). Every port must compile `Platform/arm/drm_shim.c` (late-binds each drm*/gbm_* call
  through dlsym on first use; copy it from star-fox-64-x-agsp). The link's own libmali stub only hides this at link time.
* Link with `-Wl,--gc-sections` drops `ovlN_noload` sections; keep a retained pad word in each (`used, retain`) so
  `__start_/__stop_` exist (zig's lld rejects `-z nostart-stop-gc`).
* ssbx.ini accepts `key=value` or bare words (`depth16 rgb565`, `renderwidth 640`). `headless` runs the game under
  qemu-arm with no GL (sanity test of startup/frame loop); check `readelf --dyn-syms` for unexpected UND symbols too.
* Test package check before shipping: run it headless under qemu, and confirm no `undefined symbol` at load.

### Clear texels in blended draws must not write depth (SSB Dream Land)
Sprites drawn alpha-blended with depth writes on (stars in the Dream Land tree) hid whatever was drawn behind them inside the
sprite's whole quad, because a fully clear texel still wrote depth. Symptom: opaque-looking triangles that come and go with
camera angle. Fix in the fragment shader: textured draws that use alpha discard `a < 0.004`. Check for this on every port.

### Status
SSB-X ARM port: boots, plays at 45-57 fps, pads (DualSense/console), jump on Cross, Yoshi/Dream Land glitches fixed
(user-confirmed test 8). Open: overdraw in heavy scenes (9-10 screens/frame) causes the 35-45 fps dips; converter
(ssbx_conv.py) not yet run end to end.
