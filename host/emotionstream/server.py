"""The host: one UDP socket, one stream at a time."""

import hmac
import secrets
import socket
import subprocess
import threading
import time
from collections import OrderedDict, deque

from . import media, portal
from . import protocol as p
from .gamepad import Controllers

CLIENT_TIMEOUT = 5.0
PAIR_TIMEOUT = 60.0
PACE_MBPS = 45  # the PS2's network chip only buffers 16 KB, so no bursts
PACE_BURST = 6
HISTORY = 24  # frames kept for retransmission
STATUS_EVERY = 6  # input messages


def size_ok(width, height):
    return 320 <= width <= 1280 and 224 <= height <= 720 and width % 16 == height % 16 == 0


def log(message):
    print(time.strftime("%H:%M:%S"), message, flush=True)


class Stream:
    """A running session."""

    def __init__(self, server, addr, key, nonce, request):
        self.server = server
        self.addr = addr
        self.key = key
        self.nonce = nonce
        self.id = secrets.randbits(32) or 1
        self.width, self.height, self.kbps, self.fps, self.app, self.want_audio, self.wide, self.flags = request
        self.last_heard = time.monotonic()
        self.seqs = {}
        self.frame = 0
        self.audio_seq = 0
        self.history = OrderedDict()  # frame -> [packets, number sent so far]
        self.queue = deque()
        self.wake = threading.Condition()
        self.running = True
        self.last_key = 0.0
        self.sent = self.resent = self.keys_asked = 0
        self.decode_us = self.lost = 0
        self.controllers = Controllers(log, server.show_input)
        self.video = self.audio = self.sender = None

    def start(self, source, cast, audio):
        if self.flags & p.START_TEST:
            source = "speed"
        self.sender = threading.Thread(target=self._send_loop, daemon=True)
        self.sender.start()
        self.video = media.Video(
            source, cast, self.width, self.height, self.fps, self.kbps, self.wide,
            self.flags & p.START_FIT, self._on_frame,
        )
        if audio and self.want_audio:
            try:
                self.audio = media.Audio(source, self._on_audio)
            except media.MediaError as e:
                log(f"Streaming without sound. {e}")

    def _on_frame(self, data, key):
        packets = p.video_packets(self.id, self.frame, data, key, self.controllers.rumble(), self.video.aspect if self.video else 0)
        self.frame += 1
        if packets is None:
            log(f"Dropped a {len(data)} byte frame, too large to send")
            self.video.force_key()
            return
        with self.wake:
            self.history[self.frame - 1] = [packets, 0]
            while len(self.history) > HISTORY:
                self.history.popitem(last=False)
            self.queue.append(self.frame - 1)
            self.wake.notify()

    def _on_audio(self, pcm):
        self.server.send(p.audio_packet(self.id, self.audio_seq, pcm), self.addr)
        self.audio_seq = (self.audio_seq + 1) & 0xFFFFFFFF

    def _send_loop(self):
        gap = PACE_BURST * (p.VIDEO_PAYLOAD + 60) * 8 / (PACE_MBPS * 1e6)
        while True:
            with self.wake:
                while self.running and not self.queue:
                    self.wake.wait()
                if not self.running:
                    return
                entry = self.history.get(self.queue.popleft())
            if entry is None:
                continue  # hopelessly late
            packets = entry[0]
            due = time.monotonic()
            for i in range(0, len(packets), PACE_BURST):
                if i:
                    due += gap
                    delay = due - time.monotonic()
                    if delay > 0:
                        time.sleep(delay)
                for packet in packets[i : i + PACE_BURST]:
                    self.server.send(packet, self.addr)
                entry[1] = min(i + PACE_BURST, len(packets))
                self.sent += len(packets[i : i + PACE_BURST])

    def fresh(self, kind, seq):
        """False for replayed or reordered messages."""
        if seq <= self.seqs.get(kind, 0):
            return False
        self.seqs[kind] = seq
        return True

    def on_nack(self, frame, flags, missing):
        if flags & p.NACK_IDR:
            # One is already on its way if it was asked for very recently.
            if time.monotonic() - self.last_key > 0.1:
                self.last_key = time.monotonic()
                self.keys_asked += 1
                self.video.force_key()
            return
        with self.wake:
            entry = self.history.get(frame)
            if entry is None:
                return
            packets, sent = entry
        for i, packet in enumerate(packets[:sent]):
            if flags & p.NACK_WHOLE or missing[i // 32] >> (i % 32) & 1:
                self.server.send(packet, self.addr)
                self.resent += 1

    def close(self):
        if self.video:
            self.video.close()
        if self.audio:
            self.audio.close()
        with self.wake:
            self.running = False
            self.wake.notify()
        if self.sender:
            self.sender.join()
        self.controllers.close()


class Server:
    def __init__(self, config, source="auto", audio=True, port_address="", show_input=False):
        self.show_input = show_input
        self.config = config
        self.source = media.pick_source(source)
        self.audio = audio
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 1 << 20)
        self.sock.bind((port_address, p.PORT))
        self.sock.settimeout(0.25)
        self.pairing = None  # {"key", "name", "addr", "until", "status"}
        self.nonces = OrderedDict()  # (client id, client nonce) -> host nonce
        self.stream = None
        self.starting = None  # client nonce of a start in progress
        self.failed = {}  # client nonce -> status
        self.cast = None
        self.lock = threading.RLock()
        self.running = True

    def send(self, data, addr):
        try:
            self.sock.sendto(data, addr)
        except OSError:
            pass  # the housekeeping timeout deals with a client that is gone

    # -- main loop ---------------------------------------------------------

    def serve(self):
        handlers = {
            p.DISCOVER: lambda data, addr: self.send(p.announce(self.config["name"]), addr),
            p.PAIR: self.on_pair, p.HELLO: self.on_hello, p.START: self.on_start,
            p.INPUT: self.on_input, p.NACK: self.on_nack, p.STOP: self.on_stop,
            p.REPORT: self.on_report,
        }  # fmt: skip
        checked = 0.0
        while self.running:
            try:
                data, addr = self.sock.recvfrom(2048)
            except TimeoutError:
                data = b""
            except OSError:
                if not self.running:
                    return
                continue  # e.g. an ICMP "port unreachable" from a client that quit
            handler = handlers.get(p.parse_type(data))
            if handler:
                try:
                    handler(data, addr)
                except p.struct.error:
                    pass  # wrong length
            if time.monotonic() - checked > 0.5:
                checked = time.monotonic()
                self.housekeeping()

    def housekeeping(self):
        stream = self.stream
        if stream:
            error = stream.video.error()
            if error:
                self.end(f"Capture failed: {error}")
                self.drop_cast()
            elif time.monotonic() - stream.last_heard > CLIENT_TIMEOUT:
                self.end("The PS2 stopped responding")
        if self.pairing and time.monotonic() > self.pairing["until"]:
            if self.pairing["status"] == p.PAIR_PENDING:
                log("Pairing timed out")
            self.pairing = None

    def close(self):
        self.running = False
        self.end("Host shutting down")
        self.drop_cast()
        self.sock.close()

    def drop_cast(self):
        """Screen sharing may have been revoked, so ask again next time."""
        cast, self.cast = self.cast, None
        if cast:
            cast.close()

    # -- pairing -----------------------------------------------------------

    def on_pair(self, data, addr):
        key, name = p.PAIR_MSG.unpack(data)
        name = "".join(c for c in name.split(b"\0")[0].decode("ascii", "replace") if c.isprintable()) or "PS2"
        with self.lock:
            if self.pairing is None:
                self.pairing = {"key": key, "name": name, "addr": addr, "status": p.PAIR_PENDING}
                self.pairing["until"] = time.monotonic() + PAIR_TIMEOUT
                log(f"{name} at {addr[0]} wants to pair. Type the PIN shown on the TV and press Enter:")
            # One at a time, so that nobody can race the real console.
            if self.pairing["key"] == key:
                self.send(p.pair_result(self.pairing["status"]), addr)

    def enter_pin(self, text):
        """Returns True if it was right."""
        with self.lock:
            pairing = self.pairing
            if not pairing or pairing["status"] != p.PAIR_PENDING:
                log("Nothing is waiting to pair")
                return False
            right = text.strip().replace(" ", "") == f"{p.pin(pairing['key']):06d}"
            pairing["status"] = p.PAIR_OK if right else p.PAIR_DENIED
            pairing["until"] = time.monotonic() + 3  # long enough to tell the client
            if right:
                paired = dict(self.config["paired"])
                paired[p.client_id(pairing["key"]).hex()] = {"name": pairing["name"], "key": pairing["key"].hex()}
                self.config["paired"] = paired
            log(f"Paired with {pairing['name']}" if right else "Wrong PIN, pairing refused")
            return right

    def key_of(self, client):
        entry = self.config["paired"].get(client.hex())
        return bytes.fromhex(entry["key"]) if entry else None

    # -- starting ----------------------------------------------------------

    def apps(self):
        return [{"name": "Desktop", "cmd": ""}, *self.config["apps"]]

    def on_hello(self, data, addr):
        client, nonce = p.HELLO_MSG.unpack(data)
        if self.key_of(client) is None:
            self.send(p.challenge(p.NOT_PAIRED, nonce), addr)
            return
        host_nonce = self.nonces.setdefault((client, nonce), secrets.token_bytes(16))
        while len(self.nonces) > 32:
            self.nonces.popitem(last=False)
        self.send(p.challenge(p.OK, nonce, host_nonce, [a["name"] for a in self.apps()]), addr)

    def on_start(self, data, addr):
        client, nonce, width, height, kbps, fps, app, audio, wide, flags, mac = p.START_MSG.unpack(data)
        key, host_nonce = self.key_of(client), self.nonces.get((client, nonce))
        if key is None or host_nonce is None:
            return
        if not hmac.compare_digest(mac, p.mac(key, host_nonce, data[:-16])[:16]):
            return
        with self.lock:
            if self.stream and self.stream.nonce == nonce:
                self.send(p.started(p.OK, nonce, self.stream.id), addr)  # our reply got lost
                return
            if nonce in self.failed:
                self.send(p.started(self.failed[nonce], nonce), addr)
                return
            if self.starting == nonce:
                return
            if self.starting:
                self.send(p.started(p.BUSY, nonce), addr)
                return
            if not size_ok(width, height) or fps not in (25, 30, 50, 60) or not 500 <= kbps <= 20000:
                self.send(p.started(p.FAILED, nonce), addr)
                return
            if self.stream:
                if self.stream.addr[0] != addr[0]:
                    self.send(p.started(p.BUSY, nonce), addr)
                    return
                self.end("The PS2 reconnected")
            self.starting = nonce
        session_key = p.mac(key, host_nonce, nonce)
        stream = Stream(self, addr, session_key, nonce, (width, height, kbps, fps, app, audio, wide, flags))
        # Asking to share the screen can take as long as the user likes.
        threading.Thread(target=self._start, args=(stream,), daemon=True).start()

    def _start(self, stream):
        try:
            if self.source == "portal" and self.cast is None and not stream.flags & p.START_TEST:
                log("Asking the desktop for permission to share the screen")
                self.cast = portal.ScreenCast(self.config["portal_token"])
                self.config["portal_token"] = self.cast.restore_token
            stream.start(self.source, self.cast, self.audio)
        except Exception as e:  # whatever it is, the PS2 must not be left waiting
            log(f"Could not start: {e}")
            stream.close()
            self.drop_cast()
            self.failed = {stream.nonce: p.FAILED}
            self.starting = None
            self.send(p.started(p.FAILED, stream.nonce), stream.addr)
            return
        with self.lock:
            stream.last_heard = time.monotonic()
            self.stream, self.starting = stream, None
        self.send(p.started(p.OK, stream.nonce, stream.id), stream.addr)
        log(f"Streaming {stream.width}x{stream.height} at {stream.fps} fps, {stream.kbps} kbps to {stream.addr[0]}")
        if stream.flags & p.START_TEST:
            return
        apps = self.apps()
        if stream.app < len(apps) and apps[stream.app]["cmd"]:
            log(f"Starting {apps[stream.app]['name']}")
            subprocess.Popen(
                apps[stream.app]["cmd"], shell=True, start_new_session=True,
                stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            )  # fmt: skip

    def end(self, reason):
        with self.lock:
            stream, self.stream = self.stream, None
        if stream:
            self.send(p.end(stream.id), stream.addr)
            stream.close()
            log(
                f"{reason}. {stream.frame} frames, {stream.sent} packets, {stream.resent} sent again, "
                f"{stream.keys_asked} extra keyframes, {stream.lost} frames lost, "
                f"PS2 decode time {stream.decode_us / 1000:.1f} ms"
            )

    # -- while streaming ---------------------------------------------------

    def _verified(self, data, addr, session):
        stream = self.stream
        if not stream or session != stream.id or addr[0] != stream.addr[0]:
            return None
        if not hmac.compare_digest(data[-8:], p.mac(stream.key, data[:-8])[:8]):
            return None
        return stream

    def on_input(self, data, addr):
        session, seq, pad1, pad2, decode_us, lost, _ = p.INPUT_MSG.unpack(data)
        stream = self._verified(data, addr, session)
        if stream and stream.fresh("input", seq):
            stream.last_heard = time.monotonic()
            stream.decode_us, stream.lost = decode_us, lost
            for port, pad in enumerate((pad1, pad2)):
                stream.controllers.update(port, *p.PAD.unpack(pad))
            if seq % STATUS_EVERY == 0:
                self.send(p.status(stream.id, seq, stream.controllers.flags(), stream.controllers.buttons), addr)

    def on_nack(self, data, addr):
        fields = p.NACK_MSG.unpack(data)
        session, seq, frame, flags, missing = *fields[:4], fields[4:12]
        stream = self._verified(data, addr, session)
        if stream and stream.fresh("nack", seq):
            stream.on_nack(frame, flags, missing)

    def on_report(self, data, addr):
        session, seq, text, _ = p.REPORT_MSG.unpack(data)
        stream = self._verified(data, addr, session)
        if stream and stream.fresh("report", seq):
            text = text.split(b"\0")[0].decode("ascii", "replace")
            log("PS2: " + "".join(c for c in text if c.isprintable()))

    def on_stop(self, data, addr):
        session, seq, _ = p.STOP_MSG.unpack(data)
        stream = self._verified(data, addr, session)
        if stream and stream.fresh("input", seq):
            self.end("Stream ended by the PS2")
