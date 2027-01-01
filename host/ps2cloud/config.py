"""Settings and paired consoles, kept in ~/.config/ps2moon/config.json."""

import json
import os
import socket

DEFAULTS = {
    "name": socket.gethostname(),
    "apps": [],  # [{"name": "Steam", "cmd": "steam steam://open/bigpicture"}]
    "paired": {},  # client id (hex) -> {"name": ..., "key": hex}
    "portal_token": "",
}


def default_path():
    base = os.environ.get("XDG_CONFIG_HOME") or os.path.expanduser("~/.config")
    # The project's first name; changing it would lose pairings.
    return os.path.join(base, "ps2moon", "config.json")


class Config:
    def __init__(self, path=None):
        self.path = path or default_path()
        self.data = dict(DEFAULTS, apps=[], paired={})
        if os.path.exists(self.path):
            with open(self.path) as f:
                self.data.update(json.load(f))

    def __getitem__(self, key):
        return self.data[key]

    def __setitem__(self, key, value):
        self.data[key] = value
        self.save()

    def save(self):
        os.makedirs(os.path.dirname(self.path) or ".", exist_ok=True)
        tmp = self.path + ".tmp"
        # Holds pairing keys, so nobody else gets to read it.
        with open(os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600), "w") as f:
            json.dump(self.data, f, indent=2)
        os.replace(tmp, self.path)
