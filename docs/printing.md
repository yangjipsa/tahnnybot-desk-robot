# Printing the parts

All STL files are in millimetres and placed in the robot's coordinates (Z up, face toward +Y), so they load
"assembled". **Every part has to be laid down on a good face in the slicer before printing** (table below).

## Recommended settings

Our robot was printed in **PLA with 20 % infill** (frame and case). The other values are sensible starting points for an
FDM printer with a 0.4 mm nozzle.

| Setting | Frame parts | Case parts |
|---|---|---|
| Material | PLA (ours); PETG also works and is tougher | PLA (ours), any colour |
| Layer height | 0.16-0.2 mm (0.12 mm for cross_cube, rods, cranks) | 0.2 mm |
| Walls (perimeters) | 4 | 3 |
| Top / bottom layers | 5 / 4 | 4 / 4 |
| Infill | 20 % (ours) | 20 % (ours) |
| Supports | where the slicer marks overhangs; tree supports | tree supports, touching the build plate only where possible |
| Brim | small parts (rods, cross_cube, center_link, plunger) | not needed |

Screw holes are modelled at their final size. Printers often make small holes slightly smaller: run a 3.2 mm drill bit
through the axle holes by hand, and a screw through every pilot hole once before assembly.

## Orientation (suggested)

| Part | Lay it on | Notes |
|---|---|---|
| base_plate | the top face of the plate (upside down) | the servo cradle then points up; support under the cradle opening |
| yaw_coupler | its wide flat face | countersinks facing up |
| neck_chassis | its round bottom face | supports inside the servo pockets |
| crank, crank_mirror | the flat face that touches the servo horn | |
| rod_1, rod_2 | flat (rod lying down) | each file has 3 bodies: the rod and 2 ball ends |
| center_link | its side, fork lying flat | the axle hole is then vertical and round |
| cross_cube | one of the faces without a hole | both holes horizontal: check they are round, drill 3.2 mm if not |
| head_frame | its flat top face (upside down) | rod ears point up |
| head_bracket | 2 bodies in one file: separate them in the slicer ("split to objects") and lay each on its largest flat face | |
| 01_head_front | the flat joint face (back edge) | face up; supports inside the ears and the LCD pocket |
| 02_head_back | the flat joint face | supports inside |
| 03_body_front, 04_body_back | the flat joint face (where front and back meet) | supports inside; the bottom opening needs none |
| 05_switch_plunger | its D-shaped flat side | prints without supports |

## After printing

- Remove supports carefully from the magnet pockets: the magnets are press-fit and need the small ribs intact.
- Check the moving joints before assembly: the axles should turn freely without play; rod balls should swivel in the rods.
- Test-fit the bearing in base_plate and the servos in their pockets; sand lightly if too tight.
