import argparse
import sys
import threading

from . import __version__

if "--version" in sys.argv[1:]:  # also without the dependencies
    print(f"PS2-EmotionStream {__version__}")
    sys.exit()

try:
    from . import media
except (ImportError, ValueError) as e:
    sys.exit(f"Missing dependency: {e}\nOn Debian/Ubuntu: sudo apt install python3-gi gir1.2-gstreamer-1.0")

from . import protocol
from .config import Config, default_path
from .server import Server, log


def read_pins(server):
    for line in sys.stdin:
        if line.strip():
            server.enter_pin(line)


def main():
    parser = argparse.ArgumentParser(prog="emotionstream", description=f"PS2-EmotionStream {__version__}: stream this PC to a PlayStation 2.",
                                     epilog="Developed by @GabrielNeugebauer")
    parser.add_argument("--source", choices=["auto", "portal", "x11", "test"], default="auto",
                        help="where the picture comes from (default: portal on Wayland, else x11)")
    parser.add_argument("--no-audio", action="store_true", help="never send sound")
    parser.add_argument("--config", default=default_path(), help="settings file (default: %(default)s)")
    parser.add_argument("--bind", default="", metavar="ADDRESS", help="only listen on this address")
    parser.add_argument("--show-input", action="store_true", help="print every button the PS2 sends")
    parser.add_argument("--version", action="store_true", help="print the version and quit")
    args = parser.parse_args()

    media.init()
    source = media.pick_source(args.source)
    missing = media.missing_packages(source, not args.no_audio)
    if missing:
        sys.exit("Some GStreamer plugins are missing. On Debian/Ubuntu:\n  sudo apt install " + " ".join(missing))
    try:
        server = Server(Config(args.config), source, not args.no_audio, args.bind, args.show_input)
    except OSError as e:
        sys.exit(f"Cannot listen on UDP port {protocol.PORT}: {e}")
    log(f"PS2-EmotionStream {__version__}")
    log(f"{server.config['name']} is ready on UDP port {protocol.PORT}, picture source: {source}")
    threading.Thread(target=read_pins, args=(server,), daemon=True).start()
    try:
        server.serve()
    except KeyboardInterrupt:
        pass
    finally:
        server.close()


main()
