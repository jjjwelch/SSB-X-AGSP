Super Smash Bros. (SSB-X native port) - extract at the ROOT of the SD card. Hold Home for about a second to quit.

Controls (by position; DualSense names): Square = Attack, Circle = Special, Cross = Jump in a match / A (confirm) in menus,
Triangle or right stick = Smash Attack, L1/R1 = Shield, L2/R2 = Grab, D-pad = Taunt (and costume in character select), Options = Start.
Console pad: A = Attack, B = Special, bumpers = Shield / Grab; jump with the stick up.
Player 1 is the first pad that is plugged in or paired; the console's own pads come after those.
To change any of this use the Controls tab of the AGSP Game Tool (it writes buttons.txt next to the game).

ssbhd.dat holds finer textures, made from GhostlyDark's SSB Reloaded pack (https://github.com/GhostlyDark/SSB-Reloaded). It is for your
own use; without the file, or with hdtextures 0, the game has its own textures.

ssbx.ini, one setting per line:
renderheight 720   lines the picture is drawn with: 720 is the sharpest, 480 is easier on the console
renderwidth 0      how wide it is drawn, 0 = as wide as the screen's shape asks for (use 640 with 480)
keepspeed 1        when a picture takes too long the game skips one instead of slowing down; 0 = slow down instead
hdtextures 1       1 = the finer textures, if ssbhd.dat is there; 0 = the game's own
border 0           1 = the black border the N64 game leaves around its picture
renderthread 1     draw on the second processor core; 0 = everything on one
novsync 0          1 = don't wait for the television (the picture can tear)
Delete a line to get the standard value.
The log is ssbx.log (the previous run's is ssbx.prev.log); send it with any bug report.
