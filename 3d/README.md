# 3D files (licence: CC BY-NC-SA 4.0, see LICENSE in this folder)

All files are STL in millimetres, Z up, in one shared coordinate system: load them together and they appear assembled
(rest pose). The face looks toward +Y; the yaw axis is the Z axis through the origin.

## case_v3/ (printed shell, the version on our robot)

| File | Part |
|---|---|
| 01_head_front.stl | head front with ears; screws to the head bracket |
| 02_head_back.stl | back of the head; held by magnets |
| 03_body_front.stl | body front |
| 04_body_back.stl | body back with tail and the rear USB-C / power-switch port |
| 05_switch_plunger.stl | plunger that presses the button on the back of the head |

Magnet pockets are press-fit for 10 x 5 x 3 mm block magnets (check the polarity of each pair before pressing them in).

## frame/ (the moving skeleton)

Printed parts: base_plate, yaw_coupler, neck_chassis, crank, crank_mirror, rod_1, rod_2, center_link, cross_cube,
head_frame, head_bracket.
Reference shapes only (do not print): files starting with `ref_` (boards, XIAO, LCD, bearing).
The three servos are not included (use the vendor's model of the KPOWER EM3).

Print settings were not recorded for this release. `head_frame.stl` has a few small mesh gaps from the CAD export;
most slicers repair them automatically.
