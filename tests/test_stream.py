#!/usr/bin/env python3
"""End-to-end test: the real host against the PS2's network code built for the
PC, over loopback, with a test picture. Needs gcc and the host's dependencies."""

import hashlib
import json
import os
import re
import subprocess
import sys
import tempfile
import threading
import time
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
KEY = "00112233445566778899aabbccddeeff"
FLAGS = ["-std=gnu11", "-O2", "-g", "-Wall", "-Wextra", "-fsanitize=address,undefined",
         "-U_FORTIFY_SOURCE"]  # fortify would bypass the recvfrom wrapper


def build(tmp):
    src = f"{ROOT}/client/src"
    files = [f"{src}/{n}.c" for n in ("session", "rx", "sha256")]
    subprocess.check_call(["gcc", *FLAGS, f"-I{src}", f"{ROOT}/tests/testclient.c", *files,
                           "-Wl,--wrap=recvfrom", "-o", f"{tmp}/client"])  # fmt: skip


class Host:
    """Each one gets its own loopback address, so tests can run side by side."""

    def __init__(self, tmp, number, paired=True):
        self.lines = []
        self.address = f"127.0.0.{number}"
        config = f"{tmp}/config{number}.json"
        if paired:
            entry = {"name": "test", "key": KEY}
            client = hashlib.sha256(bytes.fromhex(KEY)).digest()[:8].hex()
            with open(config, "w") as f:
                json.dump({"paired": {client: entry}}, f)
        self.proc = subprocess.Popen(
            [f"{ROOT}/host/emotionstream-host", "--source", "test", "--bind", self.address, "--config", config],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, bufsize=1,
        )  # fmt: skip
        threading.Thread(target=self._read, daemon=True).start()
        self.expect("ready")

    def _read(self):
        for line in self.proc.stdout:
            self.lines.append(line.rstrip())

    def expect(self, text, timeout=8, after=0):
        until = time.time() + timeout
        while time.time() < until:
            for line in self.lines[after:]:
                if text in line:
                    return line
            if self.proc.poll() is not None:
                break
            time.sleep(0.05)
        raise AssertionError(f"host never said {text!r}:\n" + "\n".join(self.lines))


def run(tmp, host, seconds, loss, name, *extra, pin=None, key=KEY, **env):
    out = f"{tmp}/{name}.m2v"
    seen = len(host.lines)
    proc = subprocess.Popen([f"{tmp}/client", host.address, key, str(seconds), str(loss), out, *extra],
                            stdout=subprocess.PIPE, text=True, env={**os.environ, **env})  # fmt: skip
    text = ""
    for line in proc.stdout:
        text += line
        shown = re.match(r"pin=(\d+)", line)
        if shown:
            host.expect("wants to pair", after=seen)
            host.proc.stdin.write((pin or shown.group(1)) + "\n")
            host.proc.stdin.flush()
    code = proc.wait(10)
    print(f"{name}: {text.strip()}")
    return code, dict(re.findall(r"(\w+)=(\w+)", text)), out


def decoded_frames(path):
    import gi

    gi.require_version("Gst", "1.0")
    from gi.repository import Gst

    Gst.init(None)
    pipe = Gst.parse_launch(f"filesrc location={path} ! mpegvideoparse ! avdec_mpeg2video ! appsink name=s sync=false")
    pipe.set_state(Gst.State.PLAYING)
    sink, n = pipe.get_by_name("s"), 0
    while sink.emit("pull-sample"):
        n += 1
    error = pipe.get_bus().pop_filtered(Gst.MessageType.ERROR)
    pipe.set_state(Gst.State.NULL)
    assert not error, error.parse_error()
    return n


def check_video(r, out, least):
    assert int(r["frames"]) >= least, r
    assert abs(decoded_frames(out) - int(r["frames"])) <= 1, "the received stream is damaged"


def test_pairing(tmp, host):
    code, r, _ = run(tmp, host, 1, 0, "wrong-pin", pin="000000", key="ff" * 16)
    assert code == 1 and "pair_failed" in r, "a wrong PIN must not pair"
    time.sleep(3.6)  # until the host forgets the refused request
    code, r, _ = run(tmp, host, 1, 0, "right-pin")
    assert code == 0 and "pin" in r, r
    code, r, _ = run(tmp, host, 1, 0, "paired")
    assert code == 0 and "pin" not in r, "must stay paired"


def test_clean(tmp, host):
    code, r, out = run(tmp, host, 6, 0, "clean")
    assert code == 0 and r["gaps"] == "0" and r["lost"] == "0", r
    assert 58 <= int(r["fps"]) <= 61, r
    assert int(r["packets"]) > 3 * int(r["frames"]), "frames should span several packets"
    assert int(r["audio"]) > 6 * 192000 * 0.9, "audio is missing"
    assert r["aspect"] == "1777", r
    host.expect("PS2: test report")
    assert sum("test report" in line for line in host.lines) == 1, "repeats must be dropped"
    check_video(r, out, 330)


def test_loss_1(tmp, host):
    code, r, out = run(tmp, host, 6, 1, "loss-1%")
    assert code == 0 and int(r["dropped"]) > 0 and r["gaps"] == "0", "retransmission should hide this"
    check_video(r, out, 330)


def test_loss_5(tmp, host):
    code, r, out = run(tmp, host, 6, 5, "loss-5%")
    assert code == 0 and int(r["dropped"]) > 0, r
    check_video(r, out, 320)


def test_loss_40(tmp, host):
    code, r, out = run(tmp, host, 6, 40, "loss-40%")
    assert code == 0 and int(r["frames"]) > 30, "must keep recovering"
    check_video(r, out, 30)


def test_30fps(tmp, host):
    code, r, out = run(tmp, host, 4, 0, "30fps", "4000", "30")
    assert code == 0 and 29 <= int(r["fps"]) <= 31 and int(r["kbps"]) < 6500, r
    check_video(r, out, 100)


def test_old_client(tmp, host):
    code, r, out = run(tmp, host, 2, 0, "old-client", FLAGS="0")
    assert code == 0 and r["aspect"] == "0", "the host should add the black bars itself"
    check_video(r, out, 80)


def test_speed(tmp, host):
    """The pictures of the speed test, which have to use up their bit rate."""
    for size, fps, kbps in (("704x480", "60", "12000"), ("1280x720", "30", "12000")):
        code, r, out = run(tmp, host, 3, 0, f"speed-{size}", kbps, fps, FLAGS="3", SIZE=size)
        assert code == 0 and r["gaps"] == "0", r
        assert int(r["kbps"]) > 10000 and int(r["fps"]) >= int(fps) - 2, r
        check_video(r, out, int(fps) * 2)


def main():
    together = [test_pairing, test_loss_1, test_loss_5, test_loss_40, test_30fps, test_old_client]
    alone = [test_clean, test_speed]  # they measure the frame rate, and every stream needs an encoder
    failed = 0
    with tempfile.TemporaryDirectory() as tmp:
        build(tmp)

        def one(number, test):
            host = Host(tmp, number, paired=test is not test_pairing)
            try:
                test(tmp, host)
                return None
            except Exception as e:
                return f"FAIL {test.__name__}: {e}\n" + "\n".join("  host: " + line for line in host.lines)
            finally:
                host.proc.terminate()

        with ThreadPoolExecutor(len(together)) as pool:
            errors = list(pool.map(one, range(2, 2 + len(together)), together))
        errors += [one(2 + len(together) + i, test) for i, test in enumerate(alone)]
        for error in filter(None, errors):
            failed += 1
            print(error)
    print("FAILED" if failed else "OK")
    return failed


if __name__ == "__main__":
    sys.exit(main())
