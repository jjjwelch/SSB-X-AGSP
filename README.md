# Super Smash Bros. for the AGSP console

A native ARM version of *Super Smash Bros.* (N64, 1999) for the AGSP, an RK3036 retro console (two Cortex-A7 cores at 1.2 GHz, Mali-400 graphics, 32-bit ARM Linux). It is the game's own code compiled for the console, with its own drawing and sound. It is not an emulator.

**Status:** finished, tested on the console, and in the AGSP Game Tool.

The console port is on the [`agsp-arm-port`](https://github.com/jjjwelch/SSB-X-AGSP/tree/agsp-arm-port) branch. The default branch is the project it was made from.

## You need your own ROM

The **US v1.0** release, `.z64`, SHA-1 `e2929e10fccc0aa84e5776227e798abc07cedabf`. No game data is in this repository.

## What it does

* The whole game, one player and versus
* Drawn at 1280x720: 56 to 60 pictures a second in matches on the console
* When a picture takes too long the game leaves one out and keeps its speed
* The N64's black border around the picture is gone (`border 1` brings it back)
* Jump and smash attacks on buttons of their own

## Getting it onto the console

The [AGSP Game Tool](https://github.com/jjjwelch/AGSPGameTool) (Windows) makes the finished game folder from your ROM. Copy it to `Games/Native/` on the SD card and start it from the Native Launcher.

## Controls

| Game | Standard / PlayStation pad | The console's own joystick |
| --- | --- | --- |
| Attack | X / Square | A |
| Special | B / Circle | B |
| Jump (A in the menus) | A / Cross | stick up |
| Smash attack | Y / Triangle, or the right stick | |
| Shield | L1 or R1 | Menu (left bumper) |
| Grab | L2 or R2 | Trigger (right bumper) |
| Taunt, costume | D-pad | |

Player 1 is the first pad that is plugged in or paired; the console's own joystick comes after those. Any button can be moved on the
[AGSP Game Tool](https://github.com/jjjwelch/AGSPGameTool)'s Controls tab, which writes a `buttons.txt` next to the game. Hold **Home** (the PS button) for about a second to leave.

## Settings

`ssbx.ini` next to the game: `renderheight` (720), `renderwidth`, `keepspeed`, `border` and more, explained in the [README that comes with the game](https://github.com/jjjwelch/SSB-X-AGSP/blob/agsp-arm-port/tools/arm/package/README.txt).

## How it is put together

The Dreamcast version's graphics and sound chips are no longer imitated: the game's polygons go straight into one buffer a picture, drawn by a thread of its own, and the sound is mixed with NEON. [ARM_PORT.md](https://github.com/jjjwelch/SSB-X-AGSP/blob/agsp-arm-port/ARM_PORT.md) has the details, what was learned, and how it is tested on a PC.

## Building

```
python3 tools/arm/build_arm.py
```

The compiler is `pip install ziglang`; the static SDL2 all these ports use is built by [`build_sdl.sh`](https://github.com/jjjwelch/Diddy-Kong-Racing-X-AGSP/blob/agsp-arm-port/tools/arm/build_sdl.sh).

## Where it comes from

[SSB-X](https://github.com/Team-Resurgent/SSB-X) by Team Resurgent, made from [ssb64-dc](https://github.com/jnmartin84/ssb64-dc), jnmartin84's Dreamcast port of the Super Smash Bros. decompilation.

The original README, about the Xbox version, is kept as [README.xbox.md](README.xbox.md), and the Dreamcast one as [README.dreamcast.md](README.dreamcast.md).
