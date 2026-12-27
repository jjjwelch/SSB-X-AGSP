Super Smash Bros. (SSB-X native port) - extract at the ROOT of the SD card. Hold Home for about a second to quit.

Controls (by position; DualSense names): Square = Attack, Circle = Special, Cross = Jump in a match / A (confirm) in menus,
Triangle or right stick = Smash Attack, L1/R1 = Shield, L2/R2 = Grab, D-pad = Taunt (and costume in character select), Options = Start.
Console pad: A = Attack, B = Special, bumpers = Shield / Grab; jump with the stick up.
To change any of this use the Controls tab of the AGSP Game Tool (it writes buttons.txt next to the game).

ssbx.ini, one setting per line:
renderheight 480   lines the picture is drawn with, 720 is the sharpest and the slowest
renderwidth 640    how wide it is drawn, 0 = as wide as the screen's shape asks for
keepspeed 1        when a picture takes too long the game skips one instead of slowing down; 0 = slow down instead
border 0           1 = the black border the N64 game leaves around its picture
renderthread 1     draw on the second processor core; 0 = everything on one
novsync 0          1 = don't wait for the television (the picture can tear)
Delete a line to get the standard value.
The log is ssbx.log (the previous run's is ssbx.prev.log); send it with any bug report.
