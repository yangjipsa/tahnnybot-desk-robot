# Hardware overview

The circuit design files (schematics, PCB layout) are not published. This page lists what the two custom boards do,
which modules they connect, and the XIAO pin map, so you can rebuild the electronics with off-the-shelf modules
(for example on a breadboard or perfboard).

## Modules

Full list with quantities, screws, cables and tools: [bom.md](bom.md).

| Part | Qty | Notes |
|---|---|---|
| Seeed Studio XIAO ESP32S3 **Sense** | 1 | camera (OV3660 on our units) and PDM microphone are on the Sense board |
| GC9A01 1.28" round LCD, 240x240, SPI | 1 | 7-pin module: VCC GND SCL SDA DC CS RST |
| MAX98357A I2S amplifier | 1 | on our head board as a chip; a breakout module works the same |
| Speaker 20 mm, 8 ohm, 1 W | 1 | firmware caps the volume for a 1 W speaker |
| KPOWER EM3 serial bus servo | 3 | ID 1 = yaw (body), ID 2 / ID 3 = neck pitch/roll pair; half-duplex TTL bus, 1 Mbps |
| 6806-2RS bearing | 1 | yaw turntable |
| Push button | 1 | back of the head |
| USB-C power input, 5 V 3 A | 1 | power only; the XIAO's own USB-C is for flashing |
| Slide switch | 1 | power |
| Block magnets 10 x 5 x 3 mm | 14 | case: head 3 pairs, body 4 pairs |
| Screws M2 / M2.5 / M3 | some | sizes per joint in [bom.md](bom.md) |

## Boards

<table align="center">
  <tr>
    <td align="center"><img src="images/pcb_head_front.png" width="380" alt="TahnnyBot HEAD v1 board"></td>
    <td align="center"><img src="images/pcb_base_top.png" width="380" alt="TahnnyBot BASE v1 board"></td>
  </tr>
  <tr>
    <td align="center"><b>TahnnyBot HEAD v1</b> (head board)</td>
    <td align="center"><b>TahnnyBot BASE v1</b> (base board)</td>
  </tr>
</table>

Two 4-layer boards, v1. The XIAO plugs into the back of the head board, camera facing forward.

**The board design files (schematics, PCB layout, Gerbers) are not public.** If you would like the boards or the
design files, please get in touch: making.yangjipsa@gmail.com (or open an issue in this repository). This may be paid.


- **TahnnyBot BASE v1 - base board** (in the body, under the turntable): USB-C 5 V input, fuse, soft-start power switch, one-point power
  split into three branches (servos / XIAO / amplifier), servo bus connector with bulk capacitors, 6-wire cable up to
  the head.
- **TahnnyBot HEAD v1 - head board** (behind the face): XIAO on sockets (camera facing forward), single-wire servo bus driver
  (TX/RX buffer with direction control), MAX98357A amplifier + speaker connector, LCD connector, button.
- **Neck cable** (6 wires): 5 V for the XIAO, GND, 5 V for the amplifier, GND, servo data, GND. Servo current never
  goes through the head.

On these v1 boards the LCD connector does not follow the 7-pin module's order, so the LCD cable is wired crossed.
Lessons from our first boards: match every off-board connector to the real module's pin order before ordering, and
keep the servo power branch separate from the XIAO branch.

## Board set-up sheet

Boards ordered from us come with a set-up sheet: XIAO socket side and orientation, jumper settings, connector pin
order and how to wire the LCD and neck cables. The basics:

- The XIAO plugs into the side of the head board that faces the LCD, USB-C toward the top edge.
- Connect the Wi-Fi antenna that comes with the XIAO ESP32S3 Sense and put it inside the head.
- Keep the jumper JP1 ("5V LINK") on the head board fitted.

## XIAO pin map (all 11 pins used)

| XIAO | GPIO | Function |
|---|---|---|
| D0 | 1 | servo bus direction (UART1 RTS); pull-down so the bus listens during boot |
| D1 | 2 | button (external pull-up, active low) |
| D2 | 3 | LCD CS (pull-up) |
| D3 | 4 | I2S DIN (amplifier) |
| D4 | 5 | I2S BCLK |
| D5 | 6 | I2S LRC |
| D6 | 43 | servo TX |
| D7 | 44 | servo RX |
| D8 | 7 | LCD SCL |
| D9 | 8 | LCD DC |
| D10 | 9 | LCD SDA |

LCD RST is tied to 3V3. D8-D10 are shared with the Sense board's microSD slot, so no SD card is used.
