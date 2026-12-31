#!/usr/bin/python3
"""A small window to add Bluetooth controllers to this computer and give them their own names."""

import glob
import sys
import threading
import time

import gi

gi.require_version("Gtk", "4.0")
gi.require_version("Adw", "1")
from gi.repository import Adw, Gio, GLib, Gtk  # noqa: E402

APP_ID = "home.family.ControllerNames"
BLUEZ = "org.bluez"
DEVICE = "org.bluez.Device1"
ADAPTER = "org.bluez.Adapter1"
AGENT = "/home/family/ControllerNames/agent"
OBJECTS = "org.freedesktop.DBus.ObjectManager"
PROPERTIES = "org.freedesktop.DBus.Properties"
MAX_NAME = 40
SEARCH_SECONDS = 40

AGENT_XML = """<node><interface name="org.bluez.Agent1">
<method name="Release"/><method name="Cancel"/>
<method name="RequestAuthorization"><arg type="o" direction="in"/></method>
<method name="AuthorizeService"><arg type="o" direction="in"/><arg type="s" direction="in"/></method>
<method name="RequestConfirmation"><arg type="o" direction="in"/><arg type="u" direction="in"/></method>
</interface></node>"""


def is_controller(device):
    """Devices say what they are while searching, before they are paired."""
    return device.get("Icon") == "input-gaming"


def battery(address):
    """The charge in percent that a connected PlayStation controller reports, or None."""
    for folder in glob.glob(f"/sys/class/power_supply/*{address.lower()}"):
        try:
            with open(folder + "/capacity", encoding="ascii") as file:
                return int(file.read())
        except (OSError, ValueError):
            pass
    return None


def status(device):
    if not device.get("Connected"):
        return "Off"
    charge = battery(device.get("Address", ""))
    return "On" if charge is None else f"On, battery {charge}%"


def has_input(address):
    """Whether the computer can really read the controller, not just reach it."""
    for path in glob.glob("/sys/class/input/event*/device/uniq"):
        try:
            with open(path, encoding="ascii") as file:
                if file.read().strip().lower() == address.lower():
                    return True
        except OSError:
            pass
    return False


class Adding(threading.Thread):
    """Finds one controller in pairing mode, pairs it and connects it, beside the window."""

    def __init__(self, bus, tell, done):
        super().__init__(daemon=True)
        self.bus = bus
        self.tell = tell
        self.done = done
        self.stopped = threading.Event()
        self.path = None
        self.agent = bus.register_object(
            AGENT, Gio.DBusNodeInfo.new_for_xml(AGENT_XML).interfaces[0], self.answer, None, None)

    def answer(self, _bus, _sender, _object, _interface, method, args, call):
        """Bluetooth asks whether pairing is all right: yes, for the controller being added."""
        if args.n_children() and args.unpack()[0] != self.path:
            call.return_dbus_error("org.bluez.Error.Rejected", "Not the controller being added")
        else:
            call.return_value(None)

    def call(self, path, interface, method, args=None, seconds=5):
        return self.bus.call_sync(
            BLUEZ, path, interface, method, args, None, Gio.DBusCallFlags.NONE, seconds * 1000, None).unpack()

    def attempt(self, *args, **more):
        try:
            self.call(*args, **more)
            return True
        except GLib.Error:
            return False

    def set(self, path, interface, name, kind, value):
        return self.attempt(path, PROPERTIES, "Set", GLib.Variant(
            "(ssv)", (interface, name, GLib.Variant(kind, value))))

    def objects(self):
        return self.call("/", OBJECTS, "GetManagedObjects")[0]

    def run(self):
        try:
            result = self.add()
        except GLib.Error:
            result = "That did not work. Is Bluetooth on?"
        GLib.idle_add(self.finish, result)

    def finish(self, result):
        self.bus.unregister_object(self.agent)
        self.done(result)

    def add(self):
        adapter, state = next(
            ((path, found[ADAPTER]) for path, found in self.objects().items() if ADAPTER in found), (None, {}))
        if not state.get("Powered"):
            return "Bluetooth is off. Turn it on and try again."
        self.path, address, name = self.search(adapter)
        if not self.path:
            return "" if self.stopped.is_set() else "No controller found. Was its light flashing quickly?"

        GLib.idle_add(self.tell, "Controller found", "Adding it. This takes a few seconds.")
        self.attempt("/org/bluez", "org.bluez.AgentManager1", "RegisterAgent",
                     GLib.Variant("(os)", (AGENT, "NoInputNoOutput")))
        # Ubuntu only saves a pairing made while this is on.
        self.set(adapter, ADAPTER, "Pairable", "b", True)
        try:
            return self.pair(address, name)
        finally:
            if not state.get("Pairable"):
                self.set(adapter, ADAPTER, "Pairable", "b", False)
            self.attempt("/org/bluez", "org.bluez.AgentManager1", "UnregisterAgent", GLib.Variant("(o)", (AGENT,)))

    def search(self, adapter):
        """The path, address and earlier name of a controller that is in pairing mode."""
        names = {}
        self.call(adapter, ADAPTER, "StartDiscovery")
        try:
            end = time.monotonic() + SEARCH_SECONDS
            while time.monotonic() < end and not self.stopped.wait(0.5):
                for path, found in self.objects().items():
                    device = found.get(DEVICE, {})
                    # Only what this search has heard has a signal strength.
                    if not is_controller(device) or "RSSI" not in device or device.get("Connected"):
                        continue
                    if not device.get("Paired"):
                        return path, device["Address"], names.get(path)
                    if "Class" in device:
                        # Paired here before, and with something else since: the old pairing is
                        # useless. It is heard again in a moment, as a new controller.
                        if device["Alias"] != device.get("Name"):
                            names[path] = device["Alias"]
                        self.attempt(adapter, ADAPTER, "RemoveDevice", GLib.Variant("(o)", (path,)))
                        end = time.monotonic() + SEARCH_SECONDS
            return None, None, None
        finally:
            # Searching takes radio time away from the controllers, so never longer than needed.
            self.attempt(adapter, ADAPTER, "StopDiscovery")

    def pair(self, address, name):
        if not self.attempt(self.path, DEVICE, "Pair", seconds=25):
            self.attempt(self.path, DEVICE, "CancelPairing")
            self.attempt(self.path, DEVICE, "Disconnect")
            return "It could not be added. Turn the controller off and try again."
        self.set(self.path, DEVICE, "Trusted", "b", True)
        if name:
            self.set(self.path, DEVICE, "Alias", "s", name)
        for _ in range(2):
            self.attempt(self.path, DEVICE, "Connect", seconds=10)
            for _ in range(10):
                if has_input(address):
                    return "Added. You can give it a name now."
                time.sleep(0.5)
        # Left half connected, it could keep other controllers out.
        self.attempt(self.path, DEVICE, "Disconnect")
        return "Added, but not connected yet. Press its PS button once."


class Window(Adw.ApplicationWindow):
    def __init__(self, app):
        super().__init__(application=app, title="Controller Names", default_width=460, default_height=540)
        self.devices = {}
        self.rows = {}
        self.shown = []
        self.asking = False
        self.adding = None

        self.group = Adw.PreferencesGroup(
            description="Turn on one controller to see which one it is. "
            "Type a name for it, then press Enter or the tick.")
        page = Adw.PreferencesPage()
        page.add(self.group)
        self.stack = Gtk.Stack()
        self.stack.add_named(page, "list")
        self.stack.add_named(Adw.StatusPage(
            icon_name="input-gaming-symbolic",
            title="No controllers yet",
            description="Press Add Controller to add one."), "empty")
        cancel = Gtk.Button(label="Cancel", halign=Gtk.Align.CENTER, css_classes=["pill"])
        cancel.connect("clicked", lambda _: self.adding and self.adding.stopped.set())
        spinner = Gtk.Spinner(spinning=True, width_request=32, height_request=32)
        self.cancel = cancel
        box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=24)
        box.append(spinner)
        box.append(cancel)
        self.progress = Adw.StatusPage(icon_name="input-gaming-symbolic", child=box)
        self.stack.add_named(self.progress, "adding")
        self.toasts = Adw.ToastOverlay(child=self.stack)
        view = Adw.ToolbarView(content=self.toasts)
        self.add_button = Gtk.Button(label="Add Controller")
        self.add_button.connect("clicked", self.add_controller)
        header = Adw.HeaderBar()
        header.pack_start(self.add_button)
        view.add_top_bar(header)
        self.set_content(view)

        self.bus = Gio.bus_get_sync(Gio.BusType.SYSTEM)
        for interface, signal in (
            (PROPERTIES, "PropertiesChanged"),
            (OBJECTS, "InterfacesAdded"),
            (OBJECTS, "InterfacesRemoved"),
        ):
            self.bus.signal_subscribe(
                BLUEZ, interface, signal, None, None, Gio.DBusSignalFlags.NONE, lambda *_: self.refresh())
        # Without a name selected from the start, which would hold the order.
        self.connect("map", lambda *_: GLib.idle_add(self.set_focus, None))
        self.refresh()
        GLib.timeout_add_seconds(1, self.refresh)

    def refresh(self):
        # Not waited for: Bluetooth may be stuck, and the window should not be.
        if not self.asking:
            self.asking = True
            self.bus.call(
                BLUEZ, "/", OBJECTS, "GetManagedObjects",
                None, None, Gio.DBusCallFlags.NONE, 3000, None, self.show_devices)
        return GLib.SOURCE_CONTINUE

    def show_devices(self, bus, answer):
        self.asking = False
        try:
            objects = bus.call_finish(answer).unpack()[0]
        except GLib.Error:
            objects = {}
        self.devices = {
            path: found[DEVICE] for path, found in objects.items()
            if found.get(DEVICE, {}).get("Paired") and is_controller(found[DEVICE])
        }
        for path in [path for path in self.rows if path not in self.devices]:
            self.group.remove(self.rows.pop(path))
            self.shown.remove(path)
        for path, device in self.devices.items():
            row = self.rows.get(path) or self.add_row(path)
            row.set_title(status(device))
            if not self.editing(row):
                self.show_name(row, device["Alias"])
        self.sort()
        self.stack.set_visible_child_name("adding" if self.adding else "list" if self.devices else "empty")

    def add_controller(self, _button):
        self.show_progress(
            "Looking for a controller",
            "Hold Share and PS together until the light flashes quickly. "
            "Share is the small button to the left of the touchpad.")
        self.cancel.set_visible(True)
        self.add_button.set_sensitive(False)
        self.adding = Adding(self.bus, self.found_controller, self.added_controller)
        self.adding.start()
        self.stack.set_visible_child_name("adding")

    def show_progress(self, title, description):
        self.progress.set_title(title)
        self.progress.set_description(description)

    def found_controller(self, title, description):
        self.cancel.set_visible(False)
        self.show_progress(title, description)

    def added_controller(self, result):
        self.adding = None
        self.add_button.set_sensitive(True)
        self.refresh()
        if result:
            self.toast(result, 6)

    def add_row(self, path):
        row = Adw.EntryRow(show_apply_button=True, tooltip_text=self.devices[path].get("Address", ""))
        row.add_prefix(Gtk.Image(icon_name="input-gaming-symbolic"))
        row.saved = None
        row.connect("apply", self.rename, path)
        self.group.add(row)
        self.rows[path] = row
        self.shown.append(path)
        return row

    @staticmethod
    def editing(row):
        return row.saved is not None and row.get_text() != row.saved

    @staticmethod
    def show_name(row, name):
        if row.get_text() != name or row.saved != name:
            row.saved = name
            # With the button on, setting the text would count as typing.
            row.set_show_apply_button(False)
            row.set_text(name)
            row.set_show_apply_button(True)

    def sort(self):
        """The ones that are on first, but never while somebody is typing."""
        order = sorted(
            self.devices,
            key=lambda path: (not self.devices[path].get("Connected"), self.devices[path]["Alias"].lower(), path))
        focus = self.get_focus()
        if order == self.shown or any(
                self.editing(row) or (focus and focus.is_ancestor(row)) for row in self.rows.values()):
            return
        for path in order:
            self.group.remove(self.rows[path])
            self.group.add(self.rows[path])
        self.shown = order

    def rename(self, row, path):
        name = " ".join(row.get_text().split())[:MAX_NAME]
        try:
            # An empty name brings back the controller's own.
            self.bus.call_sync(
                BLUEZ, path, PROPERTIES, "Set",
                GLib.Variant("(ssv)", (DEVICE, "Alias", GLib.Variant("s", name))),
                None, Gio.DBusCallFlags.NONE, 3000)
        except GLib.Error:
            self.toast("That did not work. Is Bluetooth on?")
            return
        row.saved = row.get_text()
        self.set_focus(None)
        self.refresh()
        self.toast(f"Saved as “{name}”" if name else "It has its own name back")

    def toast(self, text, seconds=3):
        self.toasts.add_toast(Adw.Toast(title=text, use_markup=False, timeout=seconds))


class App(Adw.Application):
    def __init__(self):
        super().__init__(application_id=APP_ID)

    def do_activate(self):
        (self.get_active_window() or Window(self)).present()


if __name__ == "__main__":
    sys.exit(App().run(sys.argv))
