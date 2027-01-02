#!/usr/bin/env python3
"""Feeds controller states through the host's virtual pad and reads them back
from the kernel, including rumble. Needs write access to /dev/uinput."""

import fcntl
import glob
import os
import struct
import sys
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "host"))
from emotionstream import gamepad as g  # noqa: E402


def nodes():
    return set(glob.glob("/sys/class/input/event*/device/name"))


before = nodes()  # a host that is in use may have pads of the same name


def find(name):
    for _ in range(40):
        for path in nodes() - before:
            with open(path) as f:
                if f.read().strip() == name:
                    node = "/dev/input/" + path.split("/")[4]
                    if os.access(node, os.R_OK | os.W_OK):  # udev grants this a moment later
                        return node
        time.sleep(0.05)
    sys.exit(f"SKIP: {name} did not appear, or this user may not open it")


def events(fd):
    time.sleep(0.05)
    try:
        data = os.read(fd, 24 * 256)
    except BlockingIOError:
        return {}
    return {(k, c): v for _, _, k, c, v in g.EVENT.iter_unpack(data) if k}


pads = g.Controllers(print)
idle = (g.CONNECTED | g.ANALOG, 0, 0, 0, 128, 128, 128, 128)
pads.update(0, *idle)
fd = os.open(find("PS2-EmotionStream pad 1"), os.O_RDWR | os.O_NONBLOCK)

pads.update(0, g.CONNECTED | g.ANALOG, 77, 0, g.CROSS | g.L2 | g.UP, 255, 0, 130, 128)
got = events(fd)
assert got == {(1, 0x130): 1, (3, g.ABS_HAT0Y): -1, (3, g.ABS_Z): 77, (3, g.ABS_X): 32767, (3, g.ABS_Y): -32767}, got
pads.update(0, *idle)
got = events(fd)
assert got and not any(got.values()), got
pads.update(0, g.CONNECTED, 0, 0, g.R2, 0, 0, 0, 0)  # digital pad: full trigger, sticks ignored
got = events(fd)
assert got == {(3, g.ABS_RZ): 255}, got
# The D-pad as arrow keys. Only recorded: real ones would go to whatever has the focus.
keyboard = g.Keys()
for _ in range(40):
    if any(open(path).read().strip() == "PS2-EmotionStream keys" for path in nodes() - before):
        break
    time.sleep(0.05)
else:
    sys.exit("FAIL: the virtual keyboard did not appear")
written = []
keyboard.set = lambda kind, code, value: g.Device.state_only(keyboard, kind, code, value) and not written.append((code, value))
keyboard.sync = lambda: None
pads.keys = keyboard
pads.update(0, g.CONNECTED | g.ARROWS, 0, 0, g.DOWN | g.CROSS, 0, 0, 0, 0)
got = events(fd)
assert written == [(108, 1)] and got == {(3, g.ABS_RZ): 0, (1, 0x130): 1}, (written, got)
pads.update(0, g.CONNECTED, 0, 0, g.DOWN, 0, 0, 0, 0)  # back to the controller: the key is let go
got = events(fd)
assert written == [(108, 1), (108, 0)] and got == {(3, g.ABS_HAT0Y): 1, (1, 0x130): 0}, (written, got)
pads.update(0, g.CONNECTED, 0, 0, g.R2, 0, 0, 0, 0)
events(fd)
pads.update(0, 0, 0, 0, 0, 0, 0, 0, 0)  # unplugged: everything is let go
got = events(fd)
assert got == {(3, g.ABS_RZ): 0}, got
assert pads.flags() == 1 and pads.buttons == [0, 0]

# Upload and play a rumble effect the way a game does.
effect = bytearray(struct.pack("<HhHHHHHxxHH", g.FF_RUMBLE, -1, 0, 0, 0, 300, 0, 0xC000, 0x8000).ljust(48, b"\0"))
fcntl.ioctl(fd, 0x40304580, effect)  # EVIOCSFF
number = struct.unpack_from("<h", effect, 2)[0]
os.write(fd, g.EVENT.pack(0, 0, g.EV_FF, number, 1))
time.sleep(0.05)
assert pads.rumble() == bytes([1, 0xC0, 0, 0]), pads.rumble()
time.sleep(0.4)
assert pads.rumble() == bytes(4), "the effect should have run out"
os.close(fd)
pads.close()
print("OK")
