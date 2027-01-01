"""Asks the desktop for permission to record the screen (Wayland, and X11
desktops that have xdg-desktop-portal). Returns a PipeWire stream."""

import itertools

from gi.repository import Gio, GLib

NAME = "org.freedesktop.portal.Desktop"
PATH = "/org/freedesktop/portal/desktop"
SCREENCAST = "org.freedesktop.portal.ScreenCast"

_tokens = itertools.count(1)


class PortalError(Exception):
    pass


class ScreenCast:
    """Holds the portal session open; recording stops when it is closed."""

    def __init__(self, restore_token=""):
        # A private main context, so this can be used from any thread.
        self.context = GLib.MainContext()
        self.context.push_thread_default()
        try:
            address = Gio.dbus_address_get_for_bus_sync(Gio.BusType.SESSION)
            flags = Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT | Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION
            self.bus = Gio.DBusConnection.new_for_address_sync(address, flags, None, None)
            self._open(restore_token)
        except GLib.Error as e:
            raise PortalError(e.message) from e
        finally:
            self.context.pop_thread_default()

    def _open(self, restore_token):
        version = self.bus.call_sync(
            NAME, PATH, "org.freedesktop.DBus.Properties", "Get",
            GLib.Variant("(ss)", (SCREENCAST, "version")), None, 0, -1, None,
        ).unpack()[0]  # fmt: skip
        result = self._request("CreateSession", "(a{sv})", (), {"session_handle_token": GLib.Variant("s", self._token())})
        self.session = result["session_handle"]
        options = {
            "types": GLib.Variant("u", 1),  # whole monitors
            "cursor_mode": GLib.Variant("u", 2),  # drawn into the picture
        }
        if version >= 4:
            options["persist_mode"] = GLib.Variant("u", 2)  # until revoked
            if restore_token:
                options["restore_token"] = GLib.Variant("s", restore_token)
        self._request("SelectSources", "(oa{sv})", (self.session,), options)
        result = self._request("Start", "(osa{sv})", (self.session, ""), {})
        self.node = result["streams"][0][0]
        self.restore_token = result.get("restore_token", "")

    def open_remote(self):
        """A new PipeWire connection. Each one can only be used once."""
        try:
            reply, fds = self.bus.call_with_unix_fd_list_sync(
                NAME, PATH, SCREENCAST, "OpenPipeWireRemote",
                GLib.Variant("(oa{sv})", (self.session, {})), None, 0, -1, None, None,
            )  # fmt: skip
        except GLib.Error as e:
            raise PortalError(e.message) from e
        return fds.get(reply.unpack()[0])

    def _token(self):
        return f"emotionstream{next(_tokens)}"

    def _request(self, method, signature, args, options):
        """Portal calls answer through a signal on a request object."""
        token = self._token()
        sender = self.bus.get_unique_name()[1:].replace(".", "_")
        request = f"{PATH}/request/{sender}/{token}"
        answer = []
        subscription = self.bus.signal_subscribe(
            NAME, "org.freedesktop.portal.Request", "Response", request, None, 0,
            lambda *a: answer.append(a[5].unpack()),
        )  # fmt: skip
        options = dict(options, handle_token=GLib.Variant("s", token))
        self.bus.call_sync(
            NAME, PATH, SCREENCAST, method, GLib.Variant(signature, (*args, options)), None, 0, -1, None
        )
        while not answer:
            self.context.iteration(True)
        self.bus.signal_unsubscribe(subscription)
        code, results = answer[0]
        if code:
            raise PortalError("screen sharing was not allowed" if code == 1 else f"{method} failed")
        return results

    def close(self):
        try:
            self.bus.close_sync(None)
        except GLib.Error:
            pass
