"""Wire format. Mirrors client/src/proto.h; see docs/PROTOCOL.md."""

import hashlib
import hmac
import struct
import zlib

PORT = 48100
VERSION = 1

DISCOVER, PAIR, HELLO, START, INPUT, NACK, STOP, REPORT = range(0x01, 0x09)
ANNOUNCE, PAIR_RESULT, CHALLENGE, STARTED, VIDEO, AUDIO, END, STATUS = range(0x81, 0x89)

PAIR_PENDING, PAIR_OK, PAIR_DENIED = range(3)
OK, NOT_PAIRED, BUSY, FAILED = range(4)

NAME_LEN = 24
MAX_APPS = 32
VIDEO_PAYLOAD = 1408
MAX_FRAGS = 256
NACK_IDR, NACK_WHOLE = 1, 2
VIDEO_KEY = 1
START_FIT, START_TEST = 1, 2
STATUS_PAD, STATUS_MOUSE, STATUS_BROKEN = (1, 2), (4, 8), 16

_HEADER = struct.Struct("<2sBB")
PAIR_MSG = struct.Struct("<4x16s24s")
HELLO_MSG = struct.Struct("<4x8s16s")
START_MSG = struct.Struct("<4x8s16sHHHBBBBBx16s")
INPUT_MSG = struct.Struct("<4xII12s12sII8s")
PAD = struct.Struct("<BBBxHBBBB2x")
NACK_MSG = struct.Struct("<4xIIIB3x8I8s")
STOP_MSG = struct.Struct("<4xII8s")
REPORT_MSG = struct.Struct("<4xII108s8s")
_VIDEO = struct.Struct("<4sIIHHIBx4sH")
_AUDIO = struct.Struct("<4sII")


def header(kind):
    return _HEADER.pack(b"PM", VERSION, kind)


def parse_type(data):
    """Message type, or None if this is not one of our packets."""
    if len(data) < 4:
        return None
    magic, version, kind = _HEADER.unpack_from(data)
    return kind if magic == b"PM" and version == VERSION else None


def name_bytes(name):
    # The client only has an ASCII font. Always leave room for the terminator.
    return name.encode("ascii", "replace")[: NAME_LEN - 1].ljust(NAME_LEN, b"\0")


def client_id(key):
    return hashlib.sha256(key).digest()[:8]


def pin(key):
    return int.from_bytes(hashlib.sha256(b"pin" + key).digest()[:4], "little") % 1000000


def mac(key, *parts):
    return hmac.new(key, b"".join(parts), hashlib.sha256).digest()


def announce(name):
    return header(ANNOUNCE) + name_bytes(name)


def pair_result(status):
    return header(PAIR_RESULT) + struct.pack("<B3x", status)


def challenge(status, client_nonce, host_nonce=bytes(16), apps=()):
    apps = apps[:MAX_APPS]
    names = b"".join(name_bytes(a) for a in apps).ljust(MAX_APPS * NAME_LEN, b"\0")
    return header(CHALLENGE) + struct.pack("<BB2x", status, len(apps)) + client_nonce + host_nonce + names


def started(status, client_nonce, session=0):
    return header(STARTED) + struct.pack("<B3x", status) + client_nonce + struct.pack("<I", session)


def end(session):
    return header(END) + struct.pack("<I", session)


def status(session, seq, flags, buttons):
    return header(STATUS) + struct.pack("<IIB3x2H", session, seq, flags, *buttons)


def video_packets(session, frame, data, key, rumble, aspect):
    count = (len(data) + VIDEO_PAYLOAD - 1) // VIDEO_PAYLOAD
    if not 0 < count <= MAX_FRAGS:
        return None
    packets = []
    for i in range(count):
        head = _VIDEO.pack(header(VIDEO), session, frame, i, count, len(data), VIDEO_KEY if key else 0, rumble, aspect)
        payload = data[i * VIDEO_PAYLOAD : (i + 1) * VIDEO_PAYLOAD]
        packets.append(head + struct.pack("<I", zlib.adler32(payload, zlib.adler32(head))) + payload)
    return packets


def audio_packet(session, seq, pcm):
    head = _AUDIO.pack(header(AUDIO), session, seq)
    return head + struct.pack("<I", zlib.adler32(pcm, zlib.adler32(head))) + pcm
