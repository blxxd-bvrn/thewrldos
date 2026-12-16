#!/usr/bin/env python3
"""Pack the Security Center's user-supplied banner as native 32-bit pixels.

The kernel has no PNG decoder on this path; assets.asm links the resulting BGRA,
premultiplied-alpha-free pixels directly. Dimensions stay in security.c.
"""
from pathlib import Path
from PIL import Image
import struct

ROOT = Path(__file__).resolve().parent.parent
src = ROOT / 'assets' / 'aero-icons' / 'security-banner-source.png'
out = ROOT / 'assets' / 'security-banner.bin'
im = Image.open(src).convert('RGBA')
data = bytearray()
for r, g, b, a in im.getdata():
    data += struct.pack('<I', (a << 24) | (r << 16) | (g << 8) | b)
out.write_bytes(data)
print(f'{out}: {im.width}x{im.height}, {len(data)} bytes')
