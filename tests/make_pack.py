#!/usr/bin/env python3
"""Make the clips for replay.elf: the picture of the Windows host's speed test at
every size and rate the client may ask for. Needs ffmpeg: make_pack.py pack.bin"""
import math
import os
import struct
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

SIZES = [(512, 288), (640, 368), (704, 400), (768, 432), (848, 480), (960, 544)]
FRAMES = 10
SINE = bytes(int(125.5 + 109 * math.sin(i * math.pi / 128)) for i in range(256))
here = os.path.dirname(os.path.abspath(__file__))


def clip(job):
    (w, h), fps = job
    kbps = min(max(w * h // 256 * fps // 5, 3000), 14000)
    column = [60 * (x - w // 2) ** 2 // (2 * w) for x in range(w)]
    raw = b"".join(
        b"".join(
            bytes(SINE[(c + 40 * (y - h // 2) ** 2 // (2 * h) + 9 * t) & 255] for c in column) for y in range(h)
        ) + b"\x80" * (w * h // 2)
        for t in range(FRAMES)
    )
    with tempfile.TemporaryDirectory() as tmp:
        video, out = os.path.join(tmp, "v.m2v"), os.path.join(tmp, "v.bin")
        subprocess.run(
            [os.environ.get("FFMPEG", "ffmpeg"), "-v", "error", "-f", "rawvideo", "-pix_fmt", "yuv420p", "-s", f"{w}x{h}",
             "-r", str(fps), "-i", "-", "-c:v", "mpeg2video", "-flags", "low_delay", "-bf", "0", "-g", "999",
             "-b:v", f"{kbps}k", "-maxrate", f"{kbps}k", "-bufsize", str(max(kbps * 2000 // fps, 300000)), "-threads", "1", video],
            input=raw, check=True,
        )
        subprocess.run([sys.executable, os.path.join(here, "make_clip.py"), video, out], check=True, stdout=subprocess.DEVNULL)
        data = open(out, "rb").read()
    print(f"{w}x{h}@{fps}: {len(data) // FRAMES} bytes a frame")
    return struct.pack("<4I", w, h, fps, len(data)) + data


with ThreadPoolExecutor(6) as pool, open(sys.argv[1], "wb") as f:
    for data in pool.map(clip, [(size, fps) for size in SIZES for fps in (60, 30)]):
        f.write(data)
