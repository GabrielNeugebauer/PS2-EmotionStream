#!/usr/bin/env python3
"""Turn an MPEG-2 elementary stream into the clip format used by selftest.elf:
repeated { u32 little-endian size, one frame }."""
import re
import struct
import sys

data = open(sys.argv[1], "rb").read()
# A frame starts at its sequence header, GOP header or picture header,
# whichever comes first after the previous picture's slices.
starts, open_header = [], False
for m in re.finditer(rb"\x00\x00\x01([\x00\xb3\xb8])", data):
    if not open_header:
        starts.append(m.start())
    open_header = m.group(1) != b"\x00"
with open(sys.argv[2], "wb") as out:
    for a, b in zip(starts, starts[1:] + [len(data)]):
        out.write(struct.pack("<I", b - a) + data[a:b])
print(len(starts), "frames")
