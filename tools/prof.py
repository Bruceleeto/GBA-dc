#!/usr/bin/env python3
"""Names for the profiler's "prof:" lines, from a console log. Usage: prof.py build/gba.elf log.txt"""
import bisect, collections, re, subprocess, sys
M = 0x1fffffff
text = open(sys.argv[2], errors='replace').read()
text = text[text.rfind('prof: total'):]
syms = []
for l in subprocess.check_output(['/opt/toolchains/dc/sh-elf/bin/sh-elf-nm', '-n', sys.argv[1]], text=True).splitlines():
    f = l.split(None, 2)
    if len(f) == 3 and f[1] in 'tTbB':
        syms.append((int(f[0], 16) & M, f[2]))
syms += [(int(a, 16) & M, n) for n, a in re.findall(r'prof: entry (\S+) ([0-9a-f]+)', text)]
syms.sort()
addrs = [a for a, _ in syms]
hits = collections.Counter()
for line in re.findall(r'^prof: ((?:[8a]c[0-9a-f]{6} \d+ ?)+)', text, re.M):
    f = line.split()
    for a, n in zip(f[::2], f[1::2]):
        # A 32-byte line can span symbols: name the last one starting in it
        i = bisect.bisect_right(addrs, (int(a, 16) & M) + 31) - 1
        hits[syms[i][1] if i >= 0 else a] += int(n)
rare = re.search(r'prof: rare (\d+)', text)
if rare:
    hits['(rarely seen lines)'] = int(rare[1])
total = sum(hits.values()) or 1
print('\n'.join(re.findall(r'prof: (.* a frame, of .*)', text)))
for n, c in hits.most_common(40):
    print('%5.1f%%  %6d  %s' % (100 * c / total, c, n))
