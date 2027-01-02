"""Virtual Xbox 360 pads and mouse through /dev/uinput. Linux only, no
dependencies. The Xbox layout is what games recognise without configuration."""

import fcntl
import os
import select
import struct
import threading
import time

from .protocol import STATUS_BROKEN, STATUS_MOUSE, STATUS_PAD

EV_SYN, EV_KEY, EV_REL, EV_ABS, EV_FF, EV_UINPUT = 0, 1, 2, 3, 0x15, 0x0101
ABS_X, ABS_Y, ABS_Z, ABS_RX, ABS_RY, ABS_RZ, ABS_HAT0X, ABS_HAT0Y = 0, 1, 2, 3, 4, 5, 0x10, 0x11
REL_X, REL_Y, REL_WHEEL = 0, 1, 8
BTN_LEFT, BTN_RIGHT, BTN_MIDDLE = 0x110, 0x111, 0x112
FF_RUMBLE = 0x50


def _ioc(direction, number, size):
    return direction << 30 | size << 16 | ord("U") << 8 | number


UI_DEV_CREATE = _ioc(0, 1, 0)
UI_DEV_DESTROY = _ioc(0, 2, 0)
UI_DEV_SETUP = _ioc(1, 3, 92)
UI_ABS_SETUP = _ioc(1, 4, 28)
UI_SET_EVBIT = _ioc(1, 100, 4)
UI_SET_KEYBIT = _ioc(1, 101, 4)
UI_SET_RELBIT = _ioc(1, 102, 4)
UI_SET_FFBIT = _ioc(1, 107, 4)
UI_BEGIN_FF_UPLOAD = _ioc(3, 200, 104)
UI_END_FF_UPLOAD = _ioc(1, 201, 104)
UI_BEGIN_FF_ERASE = _ioc(3, 202, 12)
UI_END_FF_ERASE = _ioc(1, 203, 12)

EVENT = struct.Struct("llHHi")

# libpad button bits
SELECT, L3, R3, START, UP, RIGHT, DOWN, LEFT = (1 << i for i in range(8))
L2, R2, L1, R1, TRIANGLE, CIRCLE, CROSS, SQUARE = (1 << i for i in range(8, 16))

XBOX_BUTTONS = {
    CROSS: 0x130, CIRCLE: 0x131, SQUARE: 0x133, TRIANGLE: 0x134,
    L1: 0x136, R1: 0x137, SELECT: 0x13A, START: 0x13B, L3: 0x13D, R3: 0x13E,
}  # fmt: skip
BTN_MODE = 0x13C
ARROW_KEYS = {UP: 103, LEFT: 105, RIGHT: 106, DOWN: 108}

NAMES = ("Select L3 R3 Start Up Right Down Left L2 R2 L1 R1 Triangle Circle Cross Square").split()

CONNECTED, ANALOG, ARROWS = 1, 2, 4
DEADZONE = 14  # worn DualShock 2 sticks rarely rest at exactly 128


class Device:
    def __init__(self, name, vendor, product, keys, rels=(), axes=(), rumble=False):
        self.fd = os.open("/dev/uinput", os.O_RDWR | os.O_NONBLOCK)
        try:
            for ev, bits, request in ((EV_KEY, keys, UI_SET_KEYBIT), (EV_REL, rels, UI_SET_RELBIT)):
                if bits:
                    fcntl.ioctl(self.fd, UI_SET_EVBIT, ev)
                    for bit in bits:
                        fcntl.ioctl(self.fd, request, bit)
            if rumble:
                fcntl.ioctl(self.fd, UI_SET_EVBIT, EV_FF)
                fcntl.ioctl(self.fd, UI_SET_FFBIT, FF_RUMBLE)
            if axes:
                fcntl.ioctl(self.fd, UI_SET_EVBIT, EV_ABS)
            for code, low, high, fuzz, flat in axes:
                fcntl.ioctl(self.fd, UI_ABS_SETUP, struct.pack("<Hxx6i", code, 0, low, high, fuzz, flat, 0))
            setup = struct.pack("<4H80sI", 3, vendor, product, 0x110, name.encode(), 16 if rumble else 0)
            fcntl.ioctl(self.fd, UI_DEV_SETUP, setup)
            fcntl.ioctl(self.fd, UI_DEV_CREATE)
        except OSError:
            os.close(self.fd)
            raise
        self.state = {}

    def set(self, kind, code, value):
        """Queue a change; repeated values are dropped."""
        changed = self.state_only(kind, code, value)
        if changed:
            os.write(self.fd, EVENT.pack(0, 0, kind, code, value))
        return changed

    def state_only(self, kind, code, value):
        changed = self.state.get((kind, code), 0) != value
        self.state[kind, code] = value
        return changed

    def move(self, code, value):
        if value:
            os.write(self.fd, EVENT.pack(0, 0, EV_REL, code, value))

    def sync(self):
        os.write(self.fd, EVENT.pack(0, 0, EV_SYN, 0, 0))

    def close(self):
        fcntl.ioctl(self.fd, UI_DEV_DESTROY)
        os.close(self.fd)


class XboxPad(Device):
    def __init__(self, number):
        sticks = [(a, -32768, 32767, 16, 128) for a in (ABS_X, ABS_Y, ABS_RX, ABS_RY)]
        super().__init__(
            f"PS2-EmotionStream pad {number}", 0x045E, 0x028E,
            keys=[*XBOX_BUTTONS.values(), BTN_MODE],
            axes=[*sticks, (ABS_Z, 0, 255, 0, 0), (ABS_RZ, 0, 255, 0, 0),
                  (ABS_HAT0X, -1, 1, 0, 0), (ABS_HAT0Y, -1, 1, 0, 0)],
            rumble=True,
        )  # fmt: skip
        self.effects = {}  # id -> (strong, weak, length in seconds)
        self.playing = {}  # id -> end time
        self.closing = False
        # Games block in the kernel until effect uploads are answered.
        self.thread = threading.Thread(target=self._serve_rumble, daemon=True)
        self.thread.start()

    def _serve_rumble(self):
        while not self.closing:
            if not select.select([self.fd], [], [], 0.2)[0]:
                continue
            try:
                data = os.read(self.fd, EVENT.size * 16)
            except OSError:
                return
            for _, _, kind, code, value in EVENT.iter_unpack(data):
                if kind == EV_UINPUT and code == 1:
                    self._upload(value)
                elif kind == EV_UINPUT and code == 2:
                    buf = bytearray(struct.pack("<IiI", value, 0, 0))
                    fcntl.ioctl(self.fd, UI_BEGIN_FF_ERASE, buf)
                    effect = struct.unpack_from("<I", buf, 8)[0]
                    self.playing.pop(effect, None)
                    self.effects.pop(effect, None)
                    fcntl.ioctl(self.fd, UI_END_FF_ERASE, buf)
                elif kind == EV_FF and code < 0x60:
                    if value:
                        length = self.effects.get(code, (0, 0, 0))[2]
                        self.playing[code] = time.monotonic() + (length * value or 3600)
                    else:
                        self.playing.pop(code, None)

    def _upload(self, request):
        buf = bytearray(struct.pack("<Ii", request, 0).ljust(104, b"\0"))
        fcntl.ioctl(self.fd, UI_BEGIN_FF_UPLOAD, buf)
        # struct ff_effect: type, id, direction, trigger (2), replay (2), then a union at 16
        kind, effect = struct.unpack_from("<Hh", buf, 8)
        length = struct.unpack_from("<H", buf, 18)[0]
        if kind == FF_RUMBLE:
            strong, weak = struct.unpack_from("<HH", buf, 24)
            self.effects[effect] = (strong, weak, length / 1000)
        fcntl.ioctl(self.fd, UI_END_FF_UPLOAD, buf)

    def rumble(self):
        """(small motor on/off, large motor 0-255), as the DualShock 2 wants it."""
        now, strong, weak = time.monotonic(), 0, 0
        for effect, until in list(self.playing.items()):
            if now > until:
                self.playing.pop(effect, None)
                continue
            s, w, _ = self.effects.get(effect, (0, 0, 0))
            strong, weak = max(strong, s), max(weak, w)
        return int(weak > 0x2000), strong >> 8

    def update(self, buttons, sticks, triggers):
        changed = [self.set(EV_KEY, code, int(bool(buttons & bit))) for bit, code in XBOX_BUTTONS.items()]
        for code, value in zip((ABS_X, ABS_Y, ABS_RX, ABS_RY), sticks):
            changed.append(self.set(EV_ABS, code, int(value * 32767)))
        for code, value in zip((ABS_Z, ABS_RZ), triggers):
            changed.append(self.set(EV_ABS, code, value))
        changed.append(self.set(EV_ABS, ABS_HAT0X, bool(buttons & RIGHT) - bool(buttons & LEFT)))
        changed.append(self.set(EV_ABS, ABS_HAT0Y, bool(buttons & DOWN) - bool(buttons & UP)))
        if any(changed):
            self.sync()

    def close(self):
        self.closing = True
        self.thread.join()
        super().close()


class Mouse(Device):
    def __init__(self):
        super().__init__(
            "PS2-EmotionStream mouse", 0x1209, 0x5032,
            keys=[BTN_LEFT, BTN_RIGHT, BTN_MIDDLE], rels=[REL_X, REL_Y, REL_WHEEL],
        )  # fmt: skip
        self.rest = [0.0, 0.0, 0.0]

    def update(self, buttons, sticks):
        changed = [
            self.set(EV_KEY, BTN_LEFT, int(bool(buttons & CROSS))),
            self.set(EV_KEY, BTN_RIGHT, int(bool(buttons & CIRCLE))),
            self.set(EV_KEY, BTN_MIDDLE, int(bool(buttons & SQUARE))),
        ]
        # Called about 60 times a second. Cubic, for precision near the centre.
        speeds = (sticks[0] ** 3 * 18, sticks[1] ** 3 * 18, -(sticks[3] ** 3) * 0.4)
        for i, (code, speed) in enumerate(zip((REL_X, REL_Y, REL_WHEEL), speeds)):
            self.rest[i] += speed
            whole = int(self.rest[i])
            self.rest[i] -= whole
            if whole:
                self.move(code, whole)
                changed.append(True)
        if any(changed):
            self.sync()


class Keys(Device):
    def __init__(self):
        super().__init__("PS2-EmotionStream keys", 0x1209, 0x5033, keys=ARROW_KEYS.values())

    def update(self, buttons):
        if any([self.set(EV_KEY, code, int(bool(buttons & bit))) for bit, code in ARROW_KEYS.items()]):
            self.sync()


def axis(value):
    offset = value - 128
    if abs(offset) <= DEADZONE:
        return 0.0
    span = 127 - DEADZONE
    scaled = (abs(offset) - DEADZONE) / span
    return min(scaled, 1.0) * (1 if offset > 0 else -1)


class Controllers:
    """Both controller ports. Hold Start for a second to steer the mouse."""

    HOLD = 1.0

    def __init__(self, log, verbose=False):
        self.log = log
        self.verbose = verbose  # log every button
        self.buttons = [0, 0]  # as last received
        self.present = [False, False]
        self.pads = [None, None]
        self.mouse = None
        self.keys = None
        self.arrows = [0, 0]  # D-pads that work as arrow keys
        self.mouse_mode = [False, False]
        self.start_since = [None, None]
        self.broken = False

    def update(self, port, flags, l2, r2, buttons, lx, ly, rx, ry):
        self._describe(port, flags, buttons)
        if self.broken:
            return
        try:
            self._update(port, flags, l2, r2, buttons, lx, ly, rx, ry)
        except OSError as e:
            self.broken = True
            self.log(f"Controller input is off: {e}. See 'Input' in the README.")

    def _describe(self, port, flags, buttons):
        present = bool(flags & CONNECTED)
        if present != self.present[port]:
            self.present[port] = present
            kind = "analog" if flags & ANALOG else "digital"
            self.log(f"Controller {port + 1}: " + (f"receiving input ({kind})" if present else "unplugged from the PS2"))
        if self.verbose and buttons != self.buttons[port]:
            held = " ".join(name for i, name in enumerate(NAMES) if buttons >> i & 1)
            self.log(f"Controller {port + 1}: {held or '-'}")
        self.buttons[port] = buttons

    def flags(self):
        """For the PS2's statistics, see protocol.status()."""
        flags = STATUS_BROKEN if self.broken else 0
        for port in range(2):
            flags |= STATUS_PAD[port] if self.pads[port] else 0
            flags |= STATUS_MOUSE[port] if self.mouse_mode[port] else 0
        return flags

    def _arrow_keys(self, port, buttons):
        self.arrows[port] = buttons
        if self.keys is None and buttons:
            self.keys = Keys()
        if self.keys:
            self.keys.update(self.arrows[0] | self.arrows[1])

    def _update(self, port, flags, l2, r2, buttons, lx, ly, rx, ry):
        arrows = UP | DOWN | LEFT | RIGHT
        self._arrow_keys(port, buttons & arrows if flags & ARROWS else 0)
        if flags & ARROWS:
            buttons &= ~arrows
        if not flags & CONNECTED:
            if self.pads[port]:
                self.pads[port].update(0, (0, 0, 0, 0), (0, 0))
            return
        sticks = tuple(map(axis, (lx, ly, rx, ry))) if flags & ANALOG else (0, 0, 0, 0)
        # A digital pad reports no pressure.
        triggers = [p or 255 if buttons & bit else 0 for p, bit in ((l2, L2), (r2, R2))]

        if buttons == START:
            if self.start_since[port] is None:
                self.start_since[port] = time.monotonic()
            elif self.start_since[port] and time.monotonic() - self.start_since[port] > self.HOLD:
                self.start_since[port] = 0  # once per press
                self.mouse_mode[port] = not self.mouse_mode[port]
                self.log(f"Controller {port + 1}: mouse mode {'on' if self.mouse_mode[port] else 'off'}")
        else:
            self.start_since[port] = None

        if self.pads[port] is None:
            self.pads[port] = XboxPad(port + 1)
        if self.mouse_mode[port]:
            self.pads[port].update(0, (0, 0, 0, 0), (0, 0))
            if self.mouse is None:
                self.mouse = Mouse()
            self.mouse.update(buttons, sticks)
        else:
            self.pads[port].update(buttons, sticks, triggers)

    def rumble(self):
        return bytes(b for pad in self.pads for b in (pad.rumble() if pad else (0, 0)))

    def close(self):
        for device in (*self.pads, self.mouse, self.keys):
            if device:
                device.close()
        self.pads, self.mouse, self.keys = [None, None], None, None
