#!/usr/bin/env python3
"""Makes the menu's texture (src/dc/ui.raw: 512x256, 4 bits of alpha a pixel, low half first) and its map
(src/dc/ui_atlas.h). Only needed to change the font or the shapes. Font: Lato Bold, SIL Open Font License."""
import os, sys
from PIL import Image, ImageDraw, ImageFilter, ImageFont
os.chdir(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
FONT = sys.argv[1] if len(sys.argv) > 1 else '/usr/share/fonts/truetype/lato/Lato-Bold.ttf'
W, H = 512, 256
atlas = Image.new('L', (W, H))

def shape(at, size, draw, blur=0):
    big = Image.new('L', (size * 8, size * 8))
    draw(ImageDraw.Draw(big), size * 8)
    if blur: big = big.filter(ImageFilter.GaussianBlur(blur * 8))
    atlas.paste(big.resize((size, size), Image.LANCZOS), at)
shape((448, 0), 64, lambda d, s: d.ellipse((0, 0, s - 1, s - 1), 255))                      # disc
shape((448, 64), 64, lambda d, s: d.ellipse((0, 0, s - 1, s - 1), outline=255, width=48))   # ring
shape((448, 128), 64, lambda d, s: d.ellipse((s // 5, s // 5, s * 4 // 5, s * 4 // 5), 255), 6)  # soft
atlas.paste(255, (448, 192, 464, 208))                                                      # solid

x = y = row = 0
out = []
for size in (15, 18, 32):
    font = ImageFont.truetype(FONT, size)
    up, down = font.getmetrics()
    for c in range(32, 127):
        l, t, r, b = font.getbbox(chr(c))
        w, h = r - l, b - t
        if c == 32: w = h = 0
        if x + w + 1 > 446: x, y, row = 0, y + row + 1, 0
        assert y + h <= H, 'the atlas is full'
        if w: ImageDraw.Draw(atlas).text((x - l, y - t), chr(c), 255, font)
        out.append('{%d,%d,%d,%d,%d,%d,%d},' % (x, y, w, h, l, t - up, round(font.getlength(chr(c)))))
        x += w + 1 if w else 0
        row = max(row, h)
raw = [v * 15 // 255 for v in atlas.tobytes()]
open('src/dc/ui.raw', 'wb').write(bytes(raw[i] | raw[i + 1] << 4 for i in range(0, len(raw), 2)))
with open('src/dc/ui_atlas.h', 'w') as f:
    f.write('/* Made by tools/mkui.py. Font: Lato Bold, SIL Open Font License.\n'
            ' * x, y, width, height in the texture; from the pen and the baseline; how far the pen moves */\n'
            'static const struct glyph { u16 x, y; u8 w, h; s8 dx, dy; u8 step; } glyphs[3][95] = {\n')
    for n in range(3):
        f.write('{\n')
        for i in range(0, 95, 6): f.write('\t' + ' '.join(out[n * 95 + i:min(n * 95 + i + 6, n * 95 + 95)]) + '\n')
        f.write('},\n')
    f.write('};\n')
atlas.save('build/ui_atlas.png')
print('used down to', y + row)
