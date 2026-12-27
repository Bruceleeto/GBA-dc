#!/usr/bin/env python3
"""The "sum" our loader should print for a ROM. Usage: romsum.py game.gba"""
import array, sys
d = open(sys.argv[1], 'rb').read()
d += b'\xff' * (-len(d) % 0x100000)
print('%08x' % (sum(array.array('I', d)) & 0xffffffff))
