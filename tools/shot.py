#!/usr/bin/env python3
"""Screenshots taken on the console with X, beside the same frames drawn on the PC.
Usage: shot.py [build/pc/shot01.ppm ...]   (all of them if none given)   Needs: make pvrcheck
Writes build/shots/NAME.png: console, our PVR renderer on libpvr, software renderer, and where the console
differs from the software renderer (red: how much)."""
import glob, os, subprocess, sys
from PIL import Image, ImageChops
os.chdir(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
os.makedirs('build/shots', exist_ok=True)
for pic in sys.argv[1:] or sorted(glob.glob('build/pc/shot*.ppm')):
    name = os.path.splitext(os.path.basename(pic))[0]
    out = 'build/shots/' + name
    r = subprocess.run(['build/gba-pvr', '--shot', pic[:-4] + '.gfx', out], capture_output=True, text=True)
    if r.returncode:
        print(name, r.stderr.strip()); continue
    tv = Image.open(pic).convert('RGB')
    full = tv.size
    tv = tv.crop((80, 80, 560, 400))
    pvr = Image.open(out + '-pvr.ppm').convert('RGB')
    soft = Image.open(out + '-soft.ppm').convert('RGB').resize((480, 320), Image.NEAREST)
    def off(a, b):
        d = ImageChops.difference(a, b).convert('RGB').split()
        return ImageChops.lighter(ImageChops.lighter(d[0], d[1]), d[2])
    d = off(tv, soft)
    sheet = Image.new('RGB', (970, 650), (60, 60, 60))
    red = Image.merge('RGB', (d.point(lambda v: min(255, v * 3)), Image.new('L', d.size), Image.new('L', d.size)))
    for im, at in ((tv, (0, 0)), (pvr, (490, 0)), (soft, (0, 330)), (red, (490, 330))):
        sheet.paste(im, at)
    sheet.save(out + '.png')
    n = lambda a, b: 100 * sum(off(a, b).histogram()[25:]) / (480 * 320)
    print('%s %s: console against software %.1f%% of pixels off, against the PVR on the PC %.1f%%  -> %s.png' %
          (name, full, n(tv, soft), n(tv, pvr), out))
