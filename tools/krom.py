#!/usr/bin/env python3
"""krom's demos against the pictures beside them. Usage: krom.py [outdir]"""
import concurrent.futures as cf, glob, os, subprocess, sys, tempfile
from PIL import Image, ImageChops
os.chdir(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
out = sys.argv[1] if len(sys.argv) > 1 else tempfile.mkdtemp()
os.makedirs(out, exist_ok=True)
FRAMES = [2, 5, 20, 60, 180]
def bits15(im): return im.convert('RGB').point(lambda v: v >> 3)
def run(png):
    name = os.path.basename(png)[:-4]
    try:
        subprocess.run(['build/gba-pc', png[:-4] + '.gba', '-n', str(FRAMES[-1]), '-s', ','.join(map(str, FRAMES)), '-o', f'{out}/{name}'],
                       capture_output=True, timeout=40)
    except subprocess.TimeoutExpired:
        return name, 38400
    try:
        want, best = bits15(Image.open(png)), 38400
    except OSError:
        return name + ' (bad reference picture)', 38400
    for f in FRAMES:
        p = f'{out}/{name}-{f}.png'
        if os.path.exists(p):
            d = ImageChops.difference(want, bits15(Image.open(p))).convert('L').point(lambda v: 255 if v else 0)
            best = min(best, d.histogram()[255])
    return name, best
pngs = [p for p in glob.glob('docs/GBA-master/**/*.png', recursive=True) if os.path.exists(p[:-4] + '.gba')]
with cf.ThreadPoolExecutor(os.cpu_count()) as ex:
    res = sorted(ex.map(run, pngs), key=lambda r: r[1])
print(f'{sum(b == 0 for _, b in res)}/{len(res)} identical')
for n, b in res:
    if b: print(f'{b:6d} pixels differ  {n}')
