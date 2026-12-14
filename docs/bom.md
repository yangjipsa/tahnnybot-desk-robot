# Bill of materials

Everything needed to build one TahnnyBot v1.0, as on our robot. Links are examples, not endorsements; check the
specs in the "Check" column when buying elsewhere.

## Contents

1. Electronics
2. Mechanical parts
3. Screws and nuts
4. Cables
5. Printed parts
6. Tools and supplies
7. Computer and accounts

## 1. Electronics

| Part | Qty | Check | Where (example) | Notes |
|---|---|---|---|---|
| Seeed Studio XIAO ESP32S3 **Sense** | 1 | the Sense version (camera + microphone board), 8 MB flash + 8 MB PSRAM | Seeed SKU 113991115; [DigiKey](https://www.digikey.com/en/products/detail/seeed-technology-co-ltd/113991115/18724504) | camera on our units: OV3660. Recent batches ship OV5640 or OV3660; the firmware's camera driver supports both, but only OV3660 was tested |
| TahnnyBot HEAD v1 board | 1 | - | on request, see `docs/hardware.md` | servo bus driver, amplifier, LCD / speaker / button connectors |
| TahnnyBot BASE v1 board | 1 | - | on request | USB-C power input, power switch, servo connector |
| GC9A01 1.28" round IPS LCD, 240 x 240, SPI | 1 | **7-pin** module: VCC GND SCL SDA DC CS RST | search "GC9A01 1.28 inch round LCD 7 pin" | the Waveshare 1.28" module has a different 8-pin cable; it also works if wired by signal name |
| KPOWER EM3 serial bus servo | 3 | EM3 (EM-2030), TTL serial bus, 5 V | [KPOWER EM3](https://www.kpower.com/em3_servo) | ships with ID 1; set IDs as in `docs/assembly.md` section 2. Firmware talks at 1 Mbps (servo default) |
| Speaker 20 mm, 8 ohm, 1 W, with leads | 1 | 20 mm diameter fits the head seat | search "20mm 8ohm 1W speaker" | the firmware caps the volume for a 1 W speaker |
| XIAO female headers 1 x 7, 2.54 mm | 2 | low profile if you can | search "1x7 female header 2.54mm" | the XIAO plugs into the head board; solder these first |
| Wi-Fi antenna (U.FL) | 1 | - | included with the XIAO ESP32S3 Sense | connect it and put it inside the head; Wi-Fi is weak without it |
| USB-C power supply 5 V, 3 A | 1 | 5 V 3 A (15 W) or more | any reputable brand | USB-PD supplies give 5 V by default, which is what the robot uses |
| USB-C cable, 3 A | 1 | rated 3 A | - | power to the base board |

## 2. Mechanical parts

| Part | Qty | Check | Where (example) | Notes |
|---|---|---|---|---|
| Ball bearing 6806-2RS | 1 | 30 x 42 x 7 mm, rubber sealed | search "6806-2RS bearing" | yaw turntable |
| Neodymium block magnets | 14 | 10 x 5 x 3 mm, N35 or stronger | search "magnet 10x5x3 N52" | case: head 3 pairs, body 4 pairs; press-fit, no glue |

## 3. Screws and nuts

Hole sizes are taken from the 3D files; "self-tapping" = a screw that cuts its own thread in a printed pilot hole
(plain machine screws also work in PLA/PETG if driven gently). Exact lengths are not critical; within +-2 mm is fine.

| Where | Qty | Screw | Holes in the model |
|---|---|---|---|
| U-joint pitch axle (center_link + cross_cube) | 1 | M3 x 16 + M3 lock nut | 3.2 mm through |
| U-joint roll axle (head_frame + cross_cube) | 1 | M3 x 16 + M3 lock nut | 3.2 mm through |
| Push-rod balls, lower (crank) | 2 | M3 x 12 + M3 lock nut | 3.2 mm, head in the crank's counterbore |
| Push-rod balls, upper (head_frame ears) | 2 | M3 x 10 + M3 lock nut | 3.2 mm |
| Crank to neck servo horn | 8 | M2 x 6 | 2.3 mm, counterbored |
| yaw_coupler to yaw servo horn | 4 | M2 x 6, countersunk | 2.1 mm, countersunk |
| yaw_coupler to neck_chassis | 4 | M3 x 8 self-tapping | 3.2 mm / pilot 2.8 mm |
| center_link to the chassis post (cross pin) | 1 | M2 x 8 | 2.3 mm |
| Base board to base_plate | 2 | M2 x 6 | 2.3 mm, counterbored |
| base_plate to the case body (from below) | 4 | M3 x 8 self-tapping | 3.2 mm / pilot 2.6 mm in the body |
| head_frame to head_bracket | 4 | M2.5 x 6 self-tapping | 2.7 mm / pilot 2.3 mm |
| head_bracket lower part to upper part | 2 | M2.5 x 10 self-tapping | pilot 2.3 mm |
| Head board to head_bracket | 4 | M2.5 x 8 self-tapping | pilot 2.3 mm |
| LCD module to head_bracket | 2 | M2 x 6 self-tapping | pilot 1.7 mm |
| Case head front to head_bracket wings (from behind) | 2 | M2.5 x 10 self-tapping | 2.7 mm counterbored / pilot 2.1 mm |
| Servos into their pockets | 10 | the screws supplied with the EM3 | yaw 4, each neck servo 3 |

Total (approx.): M3 lock nuts 6; M3 x 16: 2; M3 x 12: 2; M3 x 10: 2; M3 x 8: 8; M2.5 x 6-10: 12; M2 x 6-8: 17.
A small M2 / M2.5 / M3 assortment box covers everything.

## 4. Cables

| Cable | Qty | Length (ours) | Ends | Notes |
|---|---|---|---|---|
| Servo chain | 3 | 100 mm | 3-pin 1.25 mm pitch (as on the EM3) | base board -> ID 1 -> ID 2 -> ID 3; the EM3 cables we got fit directly |
| Neck cable, 6 wires | 1 | 220 mm | JST PH 2.0 mm 6-pin on both ends, **straight** (pin 1 to pin 1) | 24 AWG or thicker for the 5 V lines; check pin 1 to pin 1 with a multimeter |
| LCD cable, 7 wires | 1 | 55 mm | JST PH 2.0 mm 8-pin housing (head board J4, pin 8 unused) to 2.54 mm female (LCD header) | on v1 boards the order differs from the module: wire by signal name (board set-up sheet) |
| Speaker cable | 1 | as supplied | JST PH 2.0 mm 2-pin to the head board | |

Pre-crimped JST PH cables (search "JST PH2.0 pre-crimped cable") save a lot of time.

## 5. Printed parts

| Folder | Files | Notes |
|---|---|---|
| `3d/frame/` | 11 parts: base_plate, yaw_coupler, neck_chassis, crank, crank_mirror, rod_1, rod_2, center_link, cross_cube, head_frame, head_bracket | do not print the `ref_` files |
| `3d/case_v3/` | 5 parts: head front, head back, body front, body back, switch plunger | |

Print settings and orientation: `docs/printing.md`.

## 6. Tools and supplies

| Tool | Used for |
|---|---|
| 3D printer (build plate 150 x 150 mm or larger) + PLA filament (we used PLA, 20 % infill), about 250 g including supports | frame and case |
| Soldering iron, solder | XIAO headers, cables (if not pre-crimped) |
| Phillips / hex drivers for M2, M2.5, M3; small pliers or a 5.5 mm wrench for M3 nuts | assembly |
| 3.2 mm drill bit (by hand) | clean the axle holes if a joint binds |
| Flush cutters, deburring knife | removing supports |
| Multimeter (recommended) | checking the 5 V supply and cables before the first power-on |

## 7. Computer and accounts

| Item | Notes |
|---|---|
| Computer with macOS, Linux or Windows | ESP-IDF 5.5, see `docs/development.md` |
| USB-C data cable | to the XIAO (first flash and logs) |
| Google account + Gemini API key | see `docs/setup.md`. Spoken answers and web search need quota beyond the free tier |
| 2.4 GHz Wi-Fi | the ESP32 has no 5 GHz |
