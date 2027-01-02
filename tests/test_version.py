#!/usr/bin/env python3
"""Console, Windows host and Linux host must all say the same version."""
import os
import re
import subprocess

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

numbers = re.findall(r"#define PM_APP_(?:MAJOR|MINOR|PATCH) (\d+)", open(f"{ROOT}/client/src/version.h").read())
version = ".".join(numbers)
assert len(numbers) == 3
linux = subprocess.check_output([f"{ROOT}/host/emotionstream-host", "--version"], text=True).split()[-1]
assert linux == version, f"Linux host {linux}, version.h {version}"
# programs that were built, if any
for name, encoding in (("client/emotionstream.elf", "ascii"), ("host-windows/PS2-EmotionStream-Host.exe", "utf-16-le")):
    path = f"{ROOT}/{name}"
    if os.path.exists(path):
        assert f"PS2-EmotionStream {version}".encode(encoding) in open(path, "rb").read(), f"{name} is not {version}"
        print(name, version)
print("OK", version)
