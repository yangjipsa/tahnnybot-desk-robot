# Assembly guide

How the printed frame, the servos, the boards and the case go together. Build the frame and the electronics first,
check that everything moves, and close the case last.

<p align="center">
  <img src="images/frame_exploded.png" width="48%" alt="Frame, exploded view">
  <img src="images/frame_assembled.png" width="48%" alt="Frame, assembled">
</p>

Directions in this guide: **front** = the side the face looks at, **right / left** = seen from the front (facing the robot).

## Contents

1. Parts and tools
2. Before you start: servo IDs and centre position
3. Base and yaw turntable
4. Neck servos and cranks
5. U-joint and head frame
6. Push rods
7. Head bracket, head board and LCD
8. Wiring
9. First power-on and motion check
10. Case

## 1. Parts and tools

Everything to buy and print, including every screw: [bom.md](bom.md). Print settings and orientation:
[printing.md](printing.md). Tools: small Phillips / hex drivers, pliers for M3 nuts, soldering iron, a 3.2 mm drill bit
to clean axle holes, and a computer with the firmware tools ([development.md](development.md)).

Order of work:

1. Print all parts ([printing.md](printing.md)), clean the holes.
2. Solder the XIAO headers, make the cables (section 8).
3. Flash the firmware once over USB ([development.md](development.md)).
4. Set the servo IDs and centre the servos (section 2).
5. Build the frame (sections 3-7), wire it (section 8), test it (section 9).
6. Close the case (section 10), then set up Wi-Fi and the API key ([setup.md](setup.md)).

## 2. Before you start: servo IDs and centre position

The firmware talks to the servos by ID on one bus:

| ID | Servo | Where |
|---|---|---|
| 1 | yaw (turns the head and neck) | under base_plate |
| 2 | neck, right | neck_chassis, right side |
| 3 | neck, left | neck_chassis, left side |

**Every new EM3 ships as ID 1**, so give each servo its ID before assembly, **one servo at a time** (with several on
the bus they would all take the new ID). The robot firmware does this itself:

1. Flash the firmware ([development.md](development.md)), put the XIAO on the head board, connect the head and base
   boards with the neck cable, and plug **one** servo into the base board servo connector.
2. Power the robot (base USB-C, switch ON) and connect the computer to the XIAO's USB-C.
3. Send the commands with `tahnny_cmd.py` (replace the port with yours, e.g. `COM5` on Windows):

   ```
   python3 tahnny_cmd.py /dev/cu.usbmodemXXXX "@SERVO scan"     # -> "1 servo(s) answer, IDs: 1"
   python3 tahnny_cmd.py /dev/cu.usbmodemXXXX "@SERVO id 2"     # this servo becomes ID 2 (saved in the servo)
   ```

4. Label the servo, unplug it, plug in the next one and repeat (`@SERVO id 3`). The yaw servo can stay ID 1.
5. Finally connect all three in a chain and check: `@SERVO scan` should answer `IDs: 1 2 3`.

Every horn, the coupler and the cranks must be fitted with the servo at its **centre position (150 deg)**,
because the firmware treats 150 deg as "looking straight ahead". With all three servos connected, power on and send
`@TRACK off`: the servos drive to the centre and then release. Do not turn the output shafts by hand afterwards,
fit the parts as described below in this position. `@TRACK on` resumes normal operation.

## 3. Base and yaw turntable

1. **Yaw servo (ID 1):** into the pocket under `base_plate`, output shaft pointing up through the centre.
2. **Base board:** under `base_plate`, components facing down, the USB-C and power-switch edge toward the back
   (the back of the case has the port opening). The `ref_base_board_shape` file shows where it sits.
3. **Bearing:** press the 6806-2RS bearing into the round seat on top of `base_plate`.
4. **yaw_coupler:** with the yaw servo at centre, put the coupler on the horn through the bearing and screw it to the
   horn (4 countersunk screws from the top).
5. **neck_chassis:** set it on the coupler, front of the chassis toward the front of the base, and screw it to the
   coupler. The chassis now turns with the yaw servo; turn it by hand gently only when the servo is unpowered.

## 4. Neck servos and cranks

1. **ID 2** goes into the **right** pocket of `neck_chassis`, **ID 3** into the left one, output shafts (horns)
   facing the **back**. The two servos are mirror images of each other, which the firmware expects.
2. With both servos at centre, fit **`crank`** on the right servo (ID 2) and **`crank_mirror`** on the left one
   (ID 3). At centre each crank arm points straight **outward** (sideways, level), as in the assembled picture.
3. Route the servo cables now: chain ID 1 -> ID 2 -> ID 3 (section 8) and leave enough slack for the yaw turn
   (about +-60 deg).

## 5. U-joint and head frame

The neck is a U-joint with two offset axes: the **pitch** axis (left-right) is lower, the **roll** axis
(front-back) is about 4 mm higher.

1. **center_link** into the post on top of `neck_chassis`, fork on top, fixed with the small cross screw.
2. **cross_cube** into the fork of `center_link`: M3 through the fork and the cube's lower, left-right hole (pitch).
3. **head_frame** over the cube: M3 through the head frame's tabs and the cube's upper, front-back hole
   (roll).
4. The head frame should now tip forward/back and tilt left/right freely without play. If it binds, open the
   holes slightly with a 3.2 mm drill.

## 6. Push rods

Each file `rod_1.stl` / `rod_2.stl` prints three bodies: the rod and its two ball ends.

1. Push the ball ends into the rod.
2. Lower end: screw the ball to the end of the crank (M3, head in the crank's counterbore).
   Upper end: screw the ball to the ear at the back of `head_frame` (M3).
3. `rod_1` is on the right (with ID 2), `rod_2` on the left.
4. With both servos at centre the head frame should sit level. If it does not, refit a crank one spline tooth
   over rather than bending anything.

How the neck moves: both cranks turning **the same way** as seen from the back lift both rods together and the head
**nods**; turning **opposite** ways lifts one rod and lowers the other and the head **tilts**. The yaw servo turns
the whole neck. Expect roughly +-60 deg yaw, about 15 deg nod and tilt in normal use.

## 7. Head bracket, head board and LCD

1. **head_bracket** onto the top of `head_frame` and screw it down.
2. **XIAO ESP32S3 Sense** into the sockets on the back of the head board, camera facing **forward** (toward the face).
   Do not insert a microSD card (its pins are used by the LCD).
3. **Head board** into the bracket with the XIAO side toward the front.
4. **Round LCD** into the round seat at the front of the bracket, pins down. On case v3 the picture needs no
   rotation (`ROT 0`); if your face appears turned, fix it with the `ROT` command (saved).
5. **Speaker** (20 mm): its seat is the grille ring at the top of `02_head_back` (glue it or clip it in). Plug its cable
   into the head board speaker connector before closing the head.

## 8. Wiring

<p align="center"><img src="images/wiring.png" width="80%" alt="Wiring overview"></p>


| Cable | From | To | Notes |
|---|---|---|---|
| Servo bus (3 wires) | base board servo connector | ID 1 -> ID 2 -> ID 3 | the servos' own chain cables; leave the last connector of ID 3 empty |
| Neck cable (6 wires, about 220 mm) | base board | head board | 5 V XIAO, GND, 5 V amplifier, GND, servo data, GND; run it through the middle of the turntable with slack for the yaw turn |
| LCD (7 wires, about 55 mm) | head board LCD connector | LCD module | on v1 boards the order differs from the module: wire it pin by pin by name (`docs/hardware.md`) |
| Speaker (2 wires) | head board | speaker | either polarity works |

Building without our boards: follow the XIAO pin map and the module list in `docs/hardware.md`.

## 9. First power-on and motion check

1. Flash the firmware (`docs/development.md`) and set up Wi-Fi and the API key.
2. Power from the base board USB-C (5 V, 3 A). The XIAO's own USB-C is only for flashing and logs.
3. Send `TRACK`: the answer ends with `servos 123` when all three servos answer. A `-` in place of a number = wrong
   ID or cable.
4. `TRACK center`, then let it follow your face. If the head turns or nods the wrong way, flip the direction with
   `TRACK yaw -1`, `TRACK pitch -1` or `TRACK roll -1`.
5. Watch the full range once (turn, nod, tilt) for rubbing cables or rods before closing the case.

## 10. Case

<p align="center"><img src="images/case_open.png" width="80%" alt="Case opened around the frame"></p>


1. Press the magnets into the case pockets (head 3 pairs, body 4 pairs). **Check that each facing pair attracts
   before pressing it in.** The pockets hold the magnets without glue.
2. **Body:** set `03_body_front` and `04_body_back` around the base (the back has the USB-C / power-switch port)
   and fix the base to the body bottom with 4 screws from underneath (we used M3 x 8 self-tapping; the body bottom
   has recesses for the driver).
3. **Head front:** `01_head_front` screws to the two wings of `head_bracket`, M2.5 screws from behind.
4. **Switch plunger:** print `05_switch_plunger` lying on its flat side. Insert it from the inside into the guide
   tube of `02_head_back` before closing the head; its pad presses the button on the head board.
5. **Head back:** `02_head_back` closes with magnets.

The head and the body are separate shells with a gap between them. Very large nod or tilt angles, or tilting while
turned far to one side, can touch the body rim; the firmware's default limits stay inside the free range.
