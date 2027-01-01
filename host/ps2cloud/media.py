"""Capture and encoding, on GStreamer."""

import os
import threading
import time

import gi

gi.require_version("Gst", "1.0")
from gi.repository import Gst  # noqa: E402

from . import portal  # noqa: E402

AUDIO_CHUNK = 960  # 5 ms of 48 kHz stereo 16-bit

REQUIRED = {
    "avenc_mpeg2video": "gstreamer1.0-libav",
    "videoconvertscale": "gstreamer1.0-plugins-base",
}
SOURCES = {
    "portal": ("pipewiresrc", "gstreamer1.0-pipewire"),
    "x11": ("ximagesrc", "gstreamer1.0-plugins-good"),
    "test": ("videotestsrc", "gstreamer1.0-plugins-base"),
}


class MediaError(Exception):
    pass


def init():
    Gst.init(None)


def pick_source(source):
    if source != "auto":
        return source
    return "portal" if os.environ.get("WAYLAND_DISPLAY") else "x11"


def missing_packages(source, audio):
    needed = dict(REQUIRED)
    element, package = SOURCES[source]
    needed[element] = package
    if audio:
        needed["pulsesrc"] = "gstreamer1.0-pulseaudio"
    return sorted({package for element, package in needed.items() if not Gst.ElementFactory.find(element)})


def _start(pipeline, what):
    pipeline.set_state(Gst.State.PLAYING)
    bus = pipeline.get_bus()
    message = bus.timed_pop_filtered(5 * Gst.SECOND, Gst.MessageType.ERROR | Gst.MessageType.STREAM_START)
    if message and message.type == Gst.MessageType.ERROR:
        error = message.parse_error()[0].message
        pipeline.set_state(Gst.State.NULL)
        raise MediaError(f"{what}: {error}")


class Video:
    """Calls on_frame(data, is_key) from its own thread for every encoded frame."""

    # The desktop only sends frames when something changes. Repeating the last
    # one keeps the picture sharpening and rumble flowing.
    IDLE_INTERVAL = 0.05

    def __init__(self, source, cast, width, height, fps, kbps, wide, fit, on_frame):
        self.fps = fps
        self.on_frame = on_frame
        self.latest = None
        self.fresh = False
        self.running = True
        self.wake = threading.Condition()
        self.remote = None
        self.aspect = 0  # of the screen times 1000, for a client that fits the picture itself
        self.fit = fit and source != "speed"

        if source == "portal":
            self.remote = cast.open_remote()
            src = f"pipewiresrc fd={self.remote} path={cast.node} do-timestamp=true"
        elif source == "x11":
            src = f"ximagesrc use-damage=false show-pointer=true ! video/x-raw,framerate={fps}/1"
        elif source == "speed":  # fine detail everywhere and fast motion, the hard case
            half = 2 if width > 704 else 1  # drawing the picture must not be what limits the test
            src = (
                "videotestsrc is-live=true pattern=zone-plate kx2=60 ky2=40 kxt=3 kt=9 "
                f"! video/x-raw,width={width // half},height={height // half},framerate={fps}/1"
            )
        else:
            src = (
                "videotestsrc is-live=true pattern=zone-plate kx2=12 ky2=12 kt=2 "
                f"! video/x-raw,width=640,height=360,framerate={fps}/1"
            )

        # The TV stretches the frame to 4:3 or 16:9, so pixels are not square.
        # Saying so makes the scaler add the right black bars. Newer clients
        # ask for the whole frame instead and add the bars themselves.
        num, den = (16 * height, 9 * width) if wide else (4 * height, 3 * width)
        size = f"video/x-raw,format=I420,width={width},height={height}"
        borders, shape = ("false", "") if fit else ("true", f",pixel-aspect-ratio={num}/{den}")
        self.capture = Gst.parse_launch(
            f"{src} ! queue leaky=downstream max-size-buffers=1 max-size-bytes=0 max-size-time=0 "
            f"! videoconvertscale name=scale add-borders={borders} n-threads=2 "
            f"! {size}{shape},colorimetry=bt601 "
            f"! appsink name=out emit-signals=true sync=false max-buffers=1 drop=true"
        )
        self.screen_pad = self.capture.get_by_name("scale").get_static_pad("sink")
        self.capture.get_by_name("out").connect("new-sample", self._captured)

        # low_delay removes the encoder's one-frame delay. The small rate
        # control buffer (two frames' worth) keeps frame sizes, and so
        # transmission times, even.
        self.encoder = Gst.parse_launch(
            f"appsrc name=in is-live=true format=time max-buffers=2 leaky-type=downstream "
            f"caps={size},framerate={fps}/1,pixel-aspect-ratio=1/1,interlace-mode=progressive "
            f"! avenc_mpeg2video name=enc flags=low_delay max-bframes=0 gop-size={fps * 2} "
            f"bitrate={kbps * 1000} maxrate={kbps * 1000} bufsize={max(kbps * 1000 * 2 // fps, 300000)} "
            f"! appsink name=out emit-signals=true sync=false"
        )
        self.appsrc = self.encoder.get_by_name("in")
        self.encoder.get_by_name("out").connect("new-sample", self._encoded)
        self.key_pad = self.encoder.get_by_name("enc").get_static_pad("src")
        self.encoder.set_state(Gst.State.PLAYING)
        self.thread = threading.Thread(target=self._pace, daemon=True)
        self.thread.start()
        try:
            _start(self.capture, "Screen capture")
        except MediaError:
            self.close()
            raise

    def _captured(self, sink):
        sample = sink.emit("pull-sample")
        if self.fit:
            screen = self.screen_pad.get_current_caps()
            if screen:
                screen = screen.get_structure(0)
                self.aspect = min(screen.get_value("width") * 1000 // screen.get_value("height"), 65535)
        with self.wake:
            self.latest = sample.get_buffer()
            self.fresh = True
            self.wake.notify()
        return Gst.FlowReturn.OK

    def _pace(self):
        """Feed the encoder: new frames at once, but never above the frame rate."""
        interval = 1 / self.fps
        start = due = time.monotonic()
        while self.running:
            with self.wake:
                if not self.fresh:
                    self.wake.wait(self.IDLE_INTERVAL)
                if not self.running or self.latest is None:
                    continue
            # Half a frame early is fine, or capture jitter would cost whole frames.
            early = due - time.monotonic() - interval / 2
            if early > 0:
                time.sleep(early)
            with self.wake:
                frame, self.fresh = self.latest, False
            now = time.monotonic()
            due = max(due + interval, now + interval / 2)
            data = frame.extract_dup(0, frame.get_size())
            buffer = Gst.Buffer.new_wrapped(data)
            buffer.pts = int((now - start) * Gst.SECOND)
            self.appsrc.emit("push-buffer", buffer)

    def _encoded(self, sink):
        buffer = sink.emit("pull-sample").get_buffer()
        key = not buffer.has_flags(Gst.BufferFlags.DELTA_UNIT)
        self.on_frame(buffer.extract_dup(0, buffer.get_size()), key)
        return Gst.FlowReturn.OK

    def force_key(self):
        structure = Gst.Structure.from_string(
            "GstForceKeyUnit, running-time=(guint64)18446744073709551615, all-headers=(boolean)true, count=(uint)0"
        )[0]
        self.key_pad.send_event(Gst.Event.new_custom(Gst.EventType.CUSTOM_UPSTREAM, structure))

    def error(self):
        """Message of a failure since the last call, if any."""
        for pipeline in (self.capture, self.encoder):
            message = pipeline.get_bus().pop_filtered(Gst.MessageType.ERROR | Gst.MessageType.EOS)
            if message:
                return message.parse_error()[0].message if message.type == Gst.MessageType.ERROR else "capture ended"
        return None

    def close(self):
        with self.wake:
            self.running = False
            self.wake.notify()
        self.thread.join()
        self.capture.set_state(Gst.State.NULL)
        self.encoder.set_state(Gst.State.NULL)
        if self.remote is not None:
            os.close(self.remote)


class Audio:
    """Calls on_audio(pcm) with 5 ms chunks of whatever the PC is playing."""

    def __init__(self, source, on_audio):
        self.on_audio = on_audio
        self.pending = b""
        src = (
            "audiotestsrc is-live=true samplesperbuffer=240 volume=0.2"
            if source in ("test", "speed")
            else "pulsesrc device=@DEFAULT_MONITOR@ buffer-time=40000 latency-time=5000"
        )
        self.pipeline = Gst.parse_launch(
            f"{src} ! audioconvert ! audioresample ! audio/x-raw,format=S16LE,rate=48000,channels=2,layout=interleaved "
            "! appsink name=out emit-signals=true sync=false max-buffers=20 drop=true"
        )
        self.pipeline.get_by_name("out").connect("new-sample", self._sample)
        _start(self.pipeline, "Audio capture")

    def _sample(self, sink):
        buffer = sink.emit("pull-sample").get_buffer()
        data = self.pending + buffer.extract_dup(0, buffer.get_size())
        whole = len(data) - len(data) % AUDIO_CHUNK
        for i in range(0, whole, AUDIO_CHUNK):
            chunk = data[i : i + AUDIO_CHUNK]
            if any(chunk):  # silence is not worth the bandwidth
                self.on_audio(chunk)
        self.pending = data[whole:]
        return Gst.FlowReturn.OK

    def close(self):
        self.pipeline.set_state(Gst.State.NULL)
