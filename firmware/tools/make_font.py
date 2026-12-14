#!/usr/bin/env python3
"""Build the LCD text font (main/font_kr.bin) from an OFL-licensed TTF.

    python3 tools/make_font.py [font.ttf] [px] [weight]

Default: Pretendard Variable (SIL OFL 1.1, https://github.com/orioncactus/pretendard), 18 px, weight 500.
Glyphs: printable ASCII, the 2,350 KS X 1001 Hangul syllables, Hangul compatibility jamo, a few symbols.
4-bit anti-aliased bitmaps; all glyphs share one line height so they can be drawn row by row.

Binary layout (little endian):
    "KF01", u16 count, u8 height, u8 ascent
    count x { u32 codepoint, u32 offset, u8 width, u8 advance, u16 reserved }   sorted by codepoint
    bitmaps: height rows of ceil(width/2) bytes, high nibble = left pixel
"""
import os
import struct
import sys

from PIL import Image, ImageDraw, ImageFont

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "..", "main", "font_kr.bin")
TTF = sys.argv[1] if len(sys.argv) > 1 else os.path.expanduser("~/Library/Fonts/PretendardVariable.ttf")
PX = int(sys.argv[2]) if len(sys.argv) > 2 else 18
WEIGHT = int(sys.argv[3]) if len(sys.argv) > 3 else 500

chars = {chr(c) for c in range(0x20, 0x7F)}
for hi in range(0xB0, 0xC9):  # KS X 1001 Hangul block
    for lo in range(0xA1, 0xFF):
        try:
            chars.add(bytes([hi, lo]).decode("euc-kr"))
        except UnicodeDecodeError:
            pass
chars |= {chr(c) for c in range(0x3131, 0x3164)}  # ㄱ..ㅣ (ㅋㅋ, ㅠㅠ)
chars |= set("·…~“”‘’–—•°♥★☆「」『』")

font = ImageFont.truetype(TTF, PX)
try:
    font.set_variation_by_axes([WEIGHT])  # (get_variation_names() crashes PIL 10.3 on this font)
except OSError:
    pass
ascent, descent = font.getmetrics()
height = ascent + descent

glyphs = []
for ch in sorted(chars, key=ord):
    adv = max(1, round(font.getlength(ch)))
    box = font.getbbox(ch)
    width = min(255, max(adv, box[2]))
    img = Image.new("L", (width, height), 0)
    ImageDraw.Draw(img).text((0, 0), ch, font=font, fill=255)  # anchor: left / ascender
    px = img.load()
    rowbytes = (width + 1) // 2
    data = bytearray()
    for y in range(height):
        for xb in range(rowbytes):
            a = px[2 * xb, y] >> 4
            b = (px[2 * xb + 1, y] >> 4) if 2 * xb + 1 < width else 0
            data.append((a << 4) | b)
    glyphs.append((ord(ch), width, min(255, adv), bytes(data)))

header = b"KF01" + struct.pack("<HBB", len(glyphs), height, ascent)
index = bytearray()
bitmaps = bytearray()
for cp, w, adv, data in glyphs:
    index += struct.pack("<IIBBH", cp, len(bitmaps), w, adv, 0)
    bitmaps += data
with open(OUT, "wb") as f:
    f.write(header + index + bitmaps)
print(f"{len(glyphs)} glyphs, {PX}px (line height {height}), {os.path.getsize(OUT) / 1024:.0f} KB -> {os.path.relpath(OUT)}")
