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

## The re-write of the emulated chips (December 2026)
The Dreamcast code no longer runs on an imitation of the PowerVR; what follows replaces the older notes above where they differ.
* **Drawing** (`Platform/arm/gpu_arm.c`, `gpu_draw_arm.c`): the game's polygons go straight into one GL vertex/index buffer per picture, sorted
  by what the Mali needs: opaque groups near to far, translucent triangles back to front by their nearest point (as the PVR's autosort). Nothing of
  the TA's register format or tile lists is built any more; a polygon header is read once and becomes a `GpuMat`. Triangles off the screen or turned
  away are dropped on the CPU, those reaching past 3 screens are cut (guard band), depth is a piecewise map onto 24 bits.
  Per picture about 100 draws and 38 KB (were 123 and 67 KB).
* The window is cleared before the picture is put on it, or the Mali reads the old 1280x720 picture back in; the depth buffer is discarded.
* **A 16-bit depth buffer loses the sky** (the old `depth16`): 24 bits are asked for.
* **No black border** (`border`): the game blackens ten N64 pixels on each side (syTaskmanDrawBorder); `gpu_border()` notes how much, and the picture is
  cropped by that when it goes on the screen, per picture, since a few scenes use the whole of it.
* Translucent things at exactly the same depth are all drawn (GEQUAL, what the PVR's autosort does): Dream Land's water ripples, light pillars,
  shields and spawn rays had missing pieces before. Effects (`EF*`) and projectiles (`WP*`) don't write depth (`gGpuGhost`); stage leaves and signs do.
* The cross-fade with a translucent tile A (the boss stage's clouds and its fade to white) is one shader reading both tiles.
* **Drawing thread** (`renderthread`): the game makes step n+1 while picture n is drawn; at most one picture waits. GL is only touched there.
* **keepspeed**: a step is 1/60 s. `show()` counts the display's beats a picture took, `gpu_step_late()` lets a step go without a picture
  when it is behind (never two in a row): 30 pictures a second still play at full speed.
* **Sound** (`Platform/arm/aica/aica_mixer_arm.c`): 100 samples at a time with NEON, the reverb program turned into straight code
  (`tools/arm/gen_reverb_arm.py`). Bit-exact with the sample-at-a-time mixer (`tools/arm/test/mixtest.c`).
* **Coroutines**: `arm_co_switch` (registers only) in place of swapcontext, which makes system calls. The music thread sleeps between looks.
* **Fighters** (`src/dc/fighter.c`, `mtx.h`, `ftshade.h`): vertex and matrix maths with NEON on ARM.
* **Start and end** (`arm_window.c`): the console's own LOADING picture while it starts, and a small helper that keeps the screen until RetroArch is back.
* **Players**: the pads that aren't the console's own come first (the system lists the two built-in ones before them). `SB_PADS=3 SB_STOCK=2` tests it.
* **Testing** (`tools/arm/test`): `link_test.py` links the console program with an off-screen GL for qemu-arm. SB_SCENE/SB_STAGE/SB_KINDS boot a scene,
  SB_SHOT=every:from:to saves pictures (compare old and new builds), SB_PACE=n is a 60 Hz display on which a picture takes n beats,
  SB_HOME=n holds Home from picture n. `#define DB_BOSS_TOUR` in sc1pgameboss.c plays the boss stage's backgrounds.

### Status
Plays on the console (December 27): 56-60 pictures a second in matches at 640x480 and at 1280x720, the game at full speed; clean way back to RetroArch.
Pictures equal to the old version's (0.00-0.03 % of the pixels) in all VS stages, menus, 1P matches, results, credits and the opening film, apart from
the pieces listed above that were missing before.
