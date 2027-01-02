#!/usr/bin/env python3
"""The bus names bolide-syncd talks to, for a run without a watch: BlueZ with
one paired device on the other end, powerd, lipstick's notifications and
timed. SYNCD_TEST_REASON is the kind of sync powerd asks for: "scheduled",
"instant", or "pairing", in which the phone pairs as it connects.
What the program writes to one side of BlueZ comes out at the other, so
phone_sim.py works against it. Prints what was asked of each, as JSON, at the
end. See test_syncd.sh.
"""

import json
import os
import sys

from gi.repository import Gio, GLib

MTU = 247
REASON = os.environ.get("SYNCD_TEST_REASON", "scheduled")
LIVE = REASON == "instant"
ADAPTER = "/org/bluez/hci0"
DEVICE = ADAPTER + "/dev_02_00_00_00_00_01"
CHARACTERISTIC = "org.bluez.GattCharacteristic1"
PROPERTIES = "org.freedesktop.DBus.Properties"
MANAGER = "org.freedesktop.DBus.ObjectManager"

# Path -> interface -> methods as (name, types in, types out).
SERVED = {
    "/": {MANAGER: [("GetManagedObjects", [], ["a{oa{sa{sv}}}"])]},
    ADAPTER: {
        PROPERTIES: [("Set", ["s", "s", "v"], [])],
        "org.bluez.Adapter1": [
            ("SetDiscoveryFilter", ["a{sv}"], []),
            ("StartDiscovery", [], []), ("StopDiscovery", [], [])],
        "org.bluez.GattManager1": [
            ("RegisterApplication", ["o", "a{sv}"], [])],
        "org.bluez.LEAdvertisingManager1": [
            ("RegisterAdvertisement", ["o", "a{sv}"], [])]},
    DEVICE: {
        "org.bluez.Device1": [("Connect", [], []), ("Disconnect", [], [])],
        PROPERTIES: [("Get", ["s", "s"], ["v"])]},
    "/org/bolideos/powerd": {
        "org.bolideos.powerd.ProfileManager": [
            ("BeginPhoneSync", [], ["s"]),
            ("FinishPhoneSync", ["s", "as"], []),
            ("HoldPhoneSync", ["i"], ["i"]),
            ("SetPhoneSearch", ["b"], []),
            ("GetPhoneSyncState", [], ["s"]),
            ("RequestPhoneHealth", ["s", "x"], ["s"]),
            ("AcknowledgePhoneHealth", ["s"], ["b"])]},
    "/org/freedesktop/Notifications": {
        "org.freedesktop.Notifications": [
            ("GetNotifications", ["s"], ["a(susssasa{sv}i)"]),
            ("Notify", ["s", "u", "s", "s", "s", "as", "a{sv}", "i"], ["u"]),
            ("CloseNotification", ["u"], [])]},
    "/com/nokia/time": {
        "com.nokia.time": [("wall_clock_settings", ["(u(iu)is)"], ["b"])]},
}
REMOTE = {
    CHARACTERISTIC: [
        ("WriteValue", ["ay", "a{sv}"], []),
        ("ReadValue", ["a{sv}"], ["ay"]),
        ("StartNotify", [], [])],
    PROPERTIES: [("Get", ["s", "s"], ["v"])]}


def interface_info(name, methods):
    xml = [f'<node><interface name="{name}">']
    for member, inputs, outputs in methods:
        xml.append(f'<method name="{member}">')
        xml += [f'<arg type="{kind}" direction="in"/>' for kind in inputs]
        xml += [f'<arg type="{kind}" direction="out"/>' for kind in outputs]
        xml.append("</method>")
    xml.append("</interface></node>")
    return Gio.DBusNodeInfo.new_for_xml("".join(xml)).interfaces[0]


class Fake:
    def __init__(self, bus, loop):
        self.bus = bus
        self.loop = loop
        self.client = None
        # The program's characteristic -> the phone's, and back.
        self.remote = {}
        self.local = {}
        self.characteristics = {}
        self.device = {
            "Address": GLib.Variant("s", "02:00:00:00:00:01"),
            "Paired": GLib.Variant("b", REASON != "pairing"),
            "UUIDs": GLib.Variant("as", [])}
        self.set_connected(False)
        self.shown = {}
        self.log = {"advertised": [], "flags": {}, "health": [], "acks": 0,
                    "finished": None, "vibrations": 0, "clock": [], "set": [],
                    "holds": [], "disconnects": 0, "searches": []}
        for path, interfaces in SERVED.items():
            self.serve(path, interfaces)
        bus.signal_subscribe(None, PROPERTIES, "PropertiesChanged", None, None,
                             Gio.DBusSignalFlags.NONE, self.on_value)

    def serve(self, path, interfaces):
        for name, methods in interfaces.items():
            self.bus.register_object(path, interface_info(name, methods),
                                     self.on_call, None, None)

    def on_call(self, _bus, sender, path, _interface, method, arguments,
                invocation):
        getattr(self, method)(sender, path, arguments, invocation)

    def ask(self, path, interface, method, arguments, invocation, done):
        def answered(bus, result):
            try:
                done(bus.call_finish(result))
            except GLib.Error as error:
                invocation.return_gerror(error)
        self.bus.call(self.client, path, interface, method, arguments, None,
                      Gio.DBusCallFlags.NONE, 5000, None, answered)

    def changed(self, path, interface, values):
        self.bus.emit_signal(None, path, PROPERTIES, "PropertiesChanged",
                             GLib.Variant("(sa{sv}as)",
                                          (interface, values, [])))

    def on_value(self, _bus, _sender, path, _interface, _signal, values):
        # On its way to the phone.
        if path in self.remote:
            value = values.get_child_value(1).lookup_value("Value", None)
            self.changed(self.remote[path], CHARACTERISTIC, {"Value": value})

    def set_connected(self, connected):
        values = {"Connected": GLib.Variant("b", connected),
                  "ServicesResolved": GLib.Variant("b", connected)}
        if connected and not self.device["Paired"]:
            values["Paired"] = GLib.Variant("b", True)
        self.device.update(values)
        self.changed(DEVICE, "org.bluez.Device1", values)

    # BlueZ, the watch's side

    def GetManagedObjects(self, _sender, _path, _arguments, invocation):
        on = GLib.Variant("b", True)
        objects = {
            ADAPTER: {"org.bluez.Adapter1": {"Powered": on, "Pairable": on},
                      "org.bluez.GattManager1": {},
                      "org.bluez.LEAdvertisingManager1": {}},
            DEVICE: {"org.bluez.Device1": self.device}}
        for path, properties in self.characteristics.items():
            objects[path] = {CHARACTERISTIC: properties}
        invocation.return_value(
            GLib.Variant("(a{oa{sa{sv}}})", (objects,)))

    def RegisterApplication(self, sender, _path, arguments, invocation):
        self.client = sender

        def read(reply):
            for path, interfaces in sorted(reply.unpack()[0].items()):
                properties = interfaces.get(CHARACTERISTIC)
                if not properties:
                    continue
                remote = f"{DEVICE}/char{len(self.remote):04}"
                self.remote[path] = remote
                self.local[remote] = path
                self.characteristics[remote] = {
                    "UUID": GLib.Variant("s", properties["UUID"]),
                    "MTU": GLib.Variant("q", MTU)}
                self.serve(remote, REMOTE)
                self.log["flags"][properties["UUID"][4:8]] = \
                    properties["Flags"]
            invocation.return_value(None)

        self.ask(arguments[0], MANAGER, "GetManagedObjects", None, invocation,
                 read)

    def RegisterAdvertisement(self, _sender, _path, arguments, invocation):
        def read(reply):
            uuids = reply.unpack()[0]["ServiceUUIDs"]
            self.log["advertised"] += [uuid[4:8] for uuid in uuids]
            self.device["UUIDs"] = GLib.Variant(
                "as", self.device["UUIDs"].unpack() + uuids)
            # In range only once all of it is up.
            if len(self.log["advertised"]) == (2 if REASON == "pairing" else 1):
                self.device["RSSI"] = GLib.Variant("n", -50)
            invocation.return_value(None)

        self.ask(arguments[0], PROPERTIES, "GetAll",
                 GLib.Variant("(s)", ("org.bluez.LEAdvertisement1",)),
                 invocation, read)

    def Set(self, _sender, _path, arguments, invocation):
        self.log["set"].append([arguments[1], arguments[2]])
        invocation.return_value(None)

    # BlueZ, the phone's side

    def SetDiscoveryFilter(self, _sender, _path, _arguments, invocation):
        invocation.return_value(None)

    StartDiscovery = StopDiscovery = SetDiscoveryFilter

    def Connect(self, _sender, _path, _arguments, invocation):
        self.set_connected(True)
        invocation.return_value(None)

    def Disconnect(self, sender, _path, _arguments, invocation):
        self.log["disconnects"] += sender == self.client
        self.set_connected(False)
        invocation.return_value(None)
        # An instant sync is stopped, and then reports nothing.
        if LIVE and sender == self.client:
            self.loop.quit()

    def Get(self, _sender, path, arguments, invocation):
        source = (self.device if path == DEVICE
                  else self.characteristics[path])
        invocation.return_value(
            GLib.Variant("(v)", (source[arguments[1]],)))

    def WriteValue(self, _sender, path, arguments, invocation):
        # As BlueZ 5.79 does: where writing without response is offered, it
        # asks for no answer to any write, and one with response times out.
        # It waits 5 s for an answer.
        options = {"device": GLib.Variant("o", DEVICE),
                   "mtu": GLib.Variant("q", MTU),
                   "offset": GLib.Variant("q", 0),
                   "link": GLib.Variant("s", "LE")}
        value = GLib.Variant("(aya{sv})", (bytes(arguments[0]), options))
        number = self.characteristics[path]["UUID"].unpack()[4:8]
        if ("write-without-response" in self.log["flags"][number] and
                arguments[1].get("type") == "request"):
            self.bus.call(self.client, self.local[path], CHARACTERISTIC,
                          "WriteValue", value, None, Gio.DBusCallFlags.NONE,
                          -1, None, None)
            GLib.timeout_add_seconds(5, lambda: invocation.return_dbus_error(
                "org.bluez.Error.Failed", "timeout"))
            return
        self.ask(self.local[path], CHARACTERISTIC, "WriteValue", value,
                 invocation, lambda _reply: invocation.return_value(None))

    def ReadValue(self, _sender, path, _arguments, invocation):
        options = {"device": GLib.Variant("o", DEVICE)}
        self.ask(self.local[path], CHARACTERISTIC, "ReadValue",
                 GLib.Variant("(a{sv})", (options,)),
                 invocation, invocation.return_value)

    def StartNotify(self, _sender, path, _arguments, invocation):
        self.ask(self.local[path], CHARACTERISTIC, "StartNotify", None,
                 invocation, lambda _reply: invocation.return_value(None))

    # powerd

    def BeginPhoneSync(self, _sender, _path, _arguments, invocation):
        invocation.return_value(GLib.Variant("(s)", (json.dumps(
            {"reason": REASON, "opened": not LIVE, "live": LIVE,
             "battery": 64}),)))

    def FinishPhoneSync(self, _sender, _path, arguments, invocation):
        self.log["finished"] = list(arguments.unpack())
        invocation.return_value(None)
        if not LIVE or arguments[0] != "synced":
            self.loop.quit()

    def HoldPhoneSync(self, _sender, _path, arguments, invocation):
        self.log["holds"].append(arguments[0])
        invocation.return_value(GLib.Variant("(i)", (63,)))

    def SetPhoneSearch(self, _sender, _path, arguments, invocation):
        self.log["searches"].append(arguments[0])
        invocation.return_value(None)

    def GetPhoneSyncState(self, _sender, _path, _arguments, invocation):
        # The user has just left Instant.
        invocation.return_value(GLib.Variant("(s)", ('{"live": false}',)))

    def RequestPhoneHealth(self, _sender, _path, arguments, invocation):
        category = arguments[0]
        self.log["health"].append(category)
        answer = {} if category == "nonsense" else {
            "type": "data_" + category, "category": category,
            "item_count": 1000, "range_id": "r", "to_ms": 1, "checksum": "c",
            "samples": [{"ts": i, "bpm": 60} for i in range(1000)]}
        invocation.return_value(GLib.Variant("(s)", (json.dumps(answer),)))

    def AcknowledgePhoneHealth(self, _sender, _path, _arguments, invocation):
        self.log["acks"] += 1
        invocation.return_value(GLib.Variant("(b)", (True,)))

    # lipstick

    def GetNotifications(self, _sender, _path, _arguments, invocation):
        array = GLib.VariantBuilder(GLib.VariantType("a(susssasa{sv}i)"))
        for notification in self.shown.values():
            array.add_value(notification)
        invocation.return_value(GLib.Variant.new_tuple(array.end()))

    def Notify(self, _sender, _path, arguments, invocation):
        fields = [arguments.get_child_value(i) for i in range(8)]
        number = fields[1].unpack() or max(self.shown, default=0) + 1
        fields[1] = GLib.Variant("u", number)
        self.shown[number] = GLib.Variant.new_tuple(*fields)
        self.log["vibrations"] += "x-nemo-feedback" in fields[6].unpack()
        invocation.return_value(GLib.Variant("(u)", (number,)))

    def CloseNotification(self, _sender, _path, arguments, invocation):
        self.shown.pop(arguments[0], None)
        invocation.return_value(None)

    # timed

    def wall_clock_settings(self, _sender, _path, arguments, invocation):
        _codes, _time, _offset, zone = arguments[0]
        self.log["clock"].append(zone or "time")
        invocation.return_value(GLib.Variant("(b)", (True,)))


def main():
    loop = GLib.MainLoop()
    bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)
    fake = Fake(bus, loop)
    for name in ("org.bluez", "org.bolideos.powerd",
                 "org.freedesktop.Notifications", "com.nokia.time"):
        bus.call_sync("org.freedesktop.DBus", "/org/freedesktop/DBus",
                      "org.freedesktop.DBus", "RequestName",
                      GLib.Variant("(su)", (name, 0)), None,
                      Gio.DBusCallFlags.NONE, -1, None)
    print("ready", file=sys.stderr, flush=True)
    GLib.timeout_add_seconds(180, loop.quit)
    loop.run()
    bus.flush_sync(None)
    fake.log["shown"] = len(fake.shown)
    print(json.dumps(fake.log))


if __name__ == "__main__":
    main()
