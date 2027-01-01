#!/usr/bin/env python3
"""Plays the phone in a sync with bolide-syncd, through this computer's BlueZ.

Start "Sync now" on the watch, then run this. It pairs with the watch (confirm
on the watch), sends made-up notifications, events and contacts as SilentPulse
would, and asks for the health data as Microcore would. It acknowledges the
health data only with --ack, so the real phone still gets it. Only sizes and
counts are printed.

    phone_sim.py                     find the watch and do everything
    phone_sim.py --address AA:BB:... a known watch
    phone_sim.py --only link         SilentPulse's half alone
    phone_sim.py --set empty         remove the made-up items again

Needs python-gobject.
"""

import argparse
import hashlib
import json
import os
import sys
import time

from gi.repository import Gio, GLib

BLUEZ = "org.bluez"
DEVICE = "org.bluez.Device1"
ADAPTER = "org.bluez.Adapter1"
CHARACTERISTIC = "org.bluez.GattCharacteristic1"
PROPERTIES = "org.freedesktop.DBus.Properties"
MAX_MESSAGE = 65536
PAGE_BYTES = 30000


def uuid(number):
    return f"0000{number}-0000-0000-0000-00a57e401d05"


SERVICES = {uuid("a001"), uuid("b001")}
CATEGORIES = ["hr", "steps", "measurements", "sleep", "workout_sessions"]


def encode(message, frame_bytes):
    payload = json.dumps(message, ensure_ascii=False).encode()
    assert len(payload) <= MAX_MESSAGE
    room = frame_bytes - 1
    if len(payload) <= room:
        return [b"\0" + payload]
    parts = [payload[i:i + room] for i in range(0, len(payload), room)]
    return ([b"\1" + parts[0]] + [b"\2" + p for p in parts[1:-1]] +
            [b"\3" + parts[-1]])


class Assembler:
    def __init__(self):
        self.buffer = None

    def add(self, frame):
        kind, rest = frame[0], frame[1:]
        if kind == 0:
            self.buffer = None
            return json.loads(rest)
        if kind == 1:
            self.buffer = bytearray(rest)
        elif self.buffer is not None:
            self.buffer += rest
            if kind == 3:
                whole, self.buffer = self.buffer, None
                return json.loads(whole)
        return None


class Watch:
    """The connection: characteristics by number, messages as dicts."""

    def __init__(self, bus, adapter):
        self.bus = bus
        self.adapter = adapter
        self.device = None
        self.paths = {}
        self.assemblers = {}
        self.inbox = []
        bus.signal_subscribe(
            BLUEZ, PROPERTIES, "PropertiesChanged", None, None,
            Gio.DBusSignalFlags.NONE, self.on_changed)

    def call(self, path, interface, method, arguments=None, seconds=30):
        return self.bus.call_sync(
            BLUEZ, path, interface, method, arguments, None,
            Gio.DBusCallFlags.NONE, seconds * 1000, None).unpack()

    def objects(self):
        return self.call("/", "org.freedesktop.DBus.ObjectManager",
                         "GetManagedObjects")[0]

    def get(self, path, interface, name):
        return self.call(path, PROPERTIES, "Get",
                         GLib.Variant("(ss)", (interface, name)))[0]

    def wait(self, ready, seconds, what):
        context = GLib.MainContext.default()
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            while context.iteration(False):
                pass
            result = ready()
            if result:
                return result
            time.sleep(0.02)
        sys.exit(f"Timed out: {what}")

    def find(self, address):
        def seen():
            for path, interfaces in self.objects().items():
                device = interfaces.get(DEVICE)
                if not device:
                    continue
                if address:
                    if device["Address"].upper() == address.upper():
                        return path
                elif (SERVICES & set(device.get("UUIDs", [])) and
                      ("RSSI" in device or device.get("Connected"))):
                    return path
            return None

        self.device = seen()
        if self.device:
            return
        self.call(self.adapter, ADAPTER, "SetDiscoveryFilter", GLib.Variant(
            "(a{sv})", ({"Transport": GLib.Variant("s", "le")},)))
        self.call(self.adapter, ADAPTER, "StartDiscovery")
        try:
            self.device = self.wait(seen, 60, "no watch is advertising")
        finally:
            self.call(self.adapter, ADAPTER, "StopDiscovery")

    def connect(self):
        self.call(self.device, DEVICE, "Connect", seconds=40)
        self.wait(lambda: self.get(self.device, DEVICE, "ServicesResolved"),
                  30, "services")
        if not self.get(self.device, DEVICE, "Paired"):
            print("Pairing: confirm on the watch", flush=True)
            self.call(self.device, DEVICE, "Pair", seconds=90)
        for path, interfaces in self.objects().items():
            characteristic = interfaces.get(CHARACTERISTIC)
            if characteristic and path.startswith(self.device + "/"):
                self.paths[characteristic["UUID"][4:8]] = path
        print("Connected, characteristics:", *sorted(self.paths))

    def disconnect(self):
        self.call(self.device, DEVICE, "Disconnect")

    def subscribe(self, number):
        self.assemblers[self.paths[number]] = (number, Assembler())
        self.call(self.paths[number], CHARACTERISTIC, "StartNotify")

    def on_changed(self, _bus, _sender, path, _interface, _signal, values):
        _name, changed, _invalid = values.unpack()
        if path in self.assemblers and "Value" in changed:
            number, assembler = self.assemblers[path]
            message = assembler.add(bytes(changed["Value"]))
            if message is not None:
                self.inbox.append((number, message))

    def send(self, number, message):
        path = self.paths[number]
        try:
            mtu = self.get(path, CHARACTERISTIC, "MTU")
        except GLib.Error:
            mtu = 23
        for frame in encode(message, max(20, min(mtu - 3, 512))):
            self.call(path, CHARACTERISTIC, "WriteValue", GLib.Variant(
                "(aya{sv})", (frame, {"type": GLib.Variant("s", "request")})))

    def answer(self, number, seconds=60):
        def first():
            for entry in self.inbox:
                if entry[0] == number:
                    self.inbox.remove(entry)
                    return entry[1]
            return None
        return self.wait(first, seconds, f"no answer on {number}")

    def read(self, number):
        value = self.call(self.paths[number], CHARACTERISTIC, "ReadValue",
                          GLib.Variant("(a{sv})", ({},)))[0]
        return json.loads(bytes(value))


def sample_sets(kind, now_ms):
    """Name -> (items, extra fields)."""
    day = 24 * 3600 * 1000
    midnight = now_ms // day * day
    notifications, events, contacts = [], [], []
    if kind != "empty":
        many = kind == "full"
        notifications = [
            {"id": f"test-{i}", "app": "Test",
             "title": f"Test {i} 👋 שלום", "text": "<b>Not bold</b> " +
             ("long text " * 48 if many else "short"),
             "time_ms": now_ms - i * 60000, "silent": i % 2 == 1}
            for i in range(50 if many else 3)]
        events = [
            {"id": f"test-{i}/{now_ms}", "title": f"Test event {i} 📅",
             "start_ms": now_ms + i * 3600000,
             "end_ms": now_ms + (i + 1) * 3600000, "all_day": False,
             "location": "Test place", "description": "From phone_sim"}
            for i in range(200 if many else 2)]
        events.append(
            {"id": "test-day", "title": "Test all day", "all_day": True,
             "start_ms": midnight + day, "end_ms": midnight + 2 * day,
             "location": "", "description": ""})
        contacts = [{"name": f"Test Person {i}", "numbers": [f"+100000{i:04}"]}
                    for i in range(2000 if many else 2)]
    return {
        "notifications": (notifications, {}),
        "calendar": (events, {"from_ms": now_ms - day,
                              "to_ms": now_ms + 30 * day}),
        "contacts": (contacts, {})}


def digest_of(items):
    text = json.dumps(items, sort_keys=True).encode()
    return hashlib.sha256(text).hexdigest()[:16]


def pages_of(items):
    pages, size = [[]], 0
    for item in items:
        length = len(json.dumps(item, ensure_ascii=False).encode()) + 1
        if pages[-1] and size + length > PAGE_BYTES:
            pages.append([])
            size = 0
        pages[-1].append(item)
        size += length
    return pages


def check(condition, message):
    if not condition:
        sys.exit(f"FAILED: {message}")


def sync_link(watch, kind, now_ms):
    watch.subscribe("b003")
    watch.send("b002", {"type": "hello", "v": 1, "app": "phone_sim",
                        "time_ms": int(time.time() * 1000),
                        "tz": time_zone()})
    hello = watch.answer("b003")
    check(hello["type"] == "hello_ack" and hello["v"] == 1, hello)
    print("Link: battery", hello["battery"], "digests", hello["digests"])
    for name, (items, extra) in sample_sets(kind, now_ms).items():
        digest = digest_of(items)
        if hello["digests"].get(name) == digest:
            print(f"Link: {name} unchanged")
            continue
        start = time.monotonic()
        pages = [items] if name == "notifications" else pages_of(items)
        for number, page in enumerate(pages):
            message = {"type": name, "digest": digest, "items": page, **extra}
            if name != "notifications":
                message.update(page=number, pages=len(pages))
            watch.send("b002", message)
        ack = watch.answer("b003", 120)
        check(ack["of"] == name and ack["ok"] and ack["digest"] == digest, ack)
        print(f"Link: {name}, {len(items)} items in {len(pages)} pages, "
              f"{time.monotonic() - start:.1f} s")
    watch.send("b002", {"type": "sync_complete"})
    ack = watch.answer("b003")
    check(ack["of"] == "sync_complete" and ack["ok"], ack)
    print("Link: complete")


def sync_microcore(watch, acknowledge):
    watch.subscribe("a002")
    watch.subscribe("a003")
    print("Microcore: watch state", watch.read("a004"))
    watch.send("a002", {"type": "sync_start"})
    check(watch.answer("a002")["type"] == "sync_ready", "sync_ready")
    for category in CATEGORIES:
        start = time.monotonic()
        watch.send("a002", {"type": "request_data", "category": category,
                            "since": "1970-01-01T00:00:00Z"})
        data = watch.answer("a003", 120)
        check(data["category"] == category, data.get("type"))
        print(f"Microcore: {category}, {data['item_count']} items, "
              f"{time.monotonic() - start:.1f} s")
        if acknowledge:
            watch.send("a002", {
                "type": "ack", **{key: data[key] for key in
                                  ("category", "range_id", "to_ms",
                                   "checksum")}})
    watch.send("a002", {"type": "request_data", "category": "nonsense"})
    check(watch.answer("a002")["type"] == "error", "unknown category")
    watch.send("a002", {"type": "sync_complete"})
    print("Microcore: complete")


def time_zone():
    try:
        with open("/etc/timezone", encoding="ascii") as file:
            return file.read().strip()
    except OSError:
        return os.path.realpath("/etc/localtime").split("zoneinfo/")[-1]


def main():
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--address")
    parser.add_argument("--adapter", default="/org/bluez/hci0")
    parser.add_argument("--only", choices=["link", "microcore"])
    parser.add_argument("--set", choices=["sample", "empty", "full"],
                        default="sample")
    parser.add_argument("--now-ms", type=int, default=None,
                        help="base time of the made-up items; the same value "
                             "gives the same digests")
    parser.add_argument("--ack", action="store_true",
                        help="acknowledge the health data, which then counts "
                             "as delivered")
    parser.add_argument("--stay", action="store_true",
                        help="leave it to the watch to end the connection")
    options = parser.parse_args()
    bus = Gio.bus_get_sync(Gio.BusType.SYSTEM, None)
    watch = Watch(bus, options.adapter)
    watch.find(options.address)
    watch.connect()
    if options.only != "microcore":
        sync_link(watch, options.set,
                  options.now_ms or int(time.time() * 1000))
    if options.only != "link":
        sync_microcore(watch, options.ack)
    time.sleep(1)
    if not options.stay:
        watch.disconnect()
    print("OK")


if __name__ == "__main__":
    main()
