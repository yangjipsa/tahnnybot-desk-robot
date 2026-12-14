# 3D files (licence: CC BY-NC-SA 4.0, see LICENSE in this folder)

All files are STL in millimetres, Z up, in one shared coordinate system: load them together and they appear assembled
(rest pose). The face looks toward +Y; the yaw axis is the Z axis through the origin.

## case_v3/ (printed shell, the version on our robot)

<p align="center"><img src="../docs/images/case_open.png" width="80%" alt="Case opened around the frame: back halves left, front halves right"></p>

Back halves (left) and front halves (right) around the frame. Front and back are held together by magnets; the body
is screwed to base_plate from below, the head front to head_bracket from behind.

| File | Part |
|---|---|
| 01_head_front.stl | head front with ears; screws to the head bracket |
| 02_head_back.stl | back of the head; held by magnets |
| 03_body_front.stl | body front |
| 04_body_back.stl | body back with tail and the rear USB-C / power-switch port |
| 05_switch_plunger.stl | plunger that presses the button on the back of the head |

Magnet pockets are press-fit for 10 x 5 x 3 mm block magnets (check the polarity of each pair before pressing them in).

## frame/ (the moving skeleton)

<p align="center">
  <img src="../docs/images/frame_assembled.png" width="48%" alt="Frame, assembled">
  <img src="../docs/images/frame_exploded.png" width="48%" alt="Frame, exploded view">
</p>

The frame carries the three servos, both boards and the LCD; the case only covers it. From the bottom up:

| File | Part | Job |
|---|---|---|
| base_plate.stl | base | fixed part. Yaw servo (ID 1) in the pocket underneath, base board under the plate, bearing seat on top, legs screwed to the body bottom |
| yaw_coupler.stl | yaw coupler | joins the yaw servo horn to the turntable; runs inside the 6806 bearing |
| neck_chassis.stl | neck chassis (turntable) | turns with the yaw servo; holds the two neck servos (ID 2 right, ID 3 left, horns to the back) and the centre post |
| crank.stl / crank_mirror.stl | cranks | on the neck servo horns (crank = right / ID 2, crank_mirror = left / ID 3); ball joint at the end |
| rod_1.stl / rod_2.stl | push rods | crank to the ears of the head frame; each file = rod + 2 ball ends (rod_1 right, rod_2 left) |
| center_link.stl | centre link | sits on the chassis post; fork for the pitch axle |
| cross_cube.stl | U-joint cross | pitch axle (left-right) below, roll axle (front-back) about 4 mm above |
| head_frame.stl | head frame | top of the U-joint; ears for the push rods; carries the head bracket |
| head_bracket.stl | head bracket | holds the head board (XIAO toward the face), the round LCD and the case head front (2 bodies in one file) |

How it moves: the yaw servo turns everything above the base (about +-60 deg). The two neck servos push the head frame
through the rods: both rods up or down together = **nod**, one up and one down = **tilt**.

Reference shapes only (do not print): files starting with `ref_` (base board, head board, XIAO, LCD, 6806 bearing)
show where the bought parts sit. The three servos are not included (use the vendor's model of the KPOWER EM3).
Step-by-step assembly, screws and servo set-up: `docs/assembly.md`.

Print settings and orientation: `docs/printing.md`. All printed parts are closed (watertight) meshes.
