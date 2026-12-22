# SPDX-License-Identifier: GPL-3.0-or-later
"""usbipd on stock FreeBSD against QEMU's emulated USB devices (plan phase P2).

Runs on the QEMU host against the guest tests/vm_guest.sh starts, with usbipd built in the guest at BINARY
(make freebsd, optionally with sanitizer CFLAGS). usage:
vm.py --qmp DIR/qmp.sock --stick DIR/stick.img --ssh "ssh ... -p PORT root@127.0.0.1" [--binary PATH]
"""
import argparse
import hashlib
import json
import os
import shlex
import socket
import struct
import subprocess
import sys
import time

from usbip import (ECONNRESET, ENODEV, ETIMEDOUT, IN, OUT, RET_UNLINK, Controller, Import, devlist, rule)

KEYBOARD = (0x0627, 0x0001)


class Qmp:
    def __init__(self, path):
        self.sock = socket.socket(socket.AF_UNIX)
        self.sock.settimeout(20)
        self.sock.connect(path)
        self.file = self.sock.makefile("rb")
        self.file.readline()
        self.command("qmp_capabilities")

    def command(self, name, **arguments):
        self.sock.sendall((json.dumps({"execute": name, "arguments": arguments}) + "\n").encode())
        while True:
            reply = json.loads(self.file.readline())
            if "error" in reply:
                raise RuntimeError(reply["error"])
            if "return" in reply:
                return reply["return"]

    def plug(self, driver, id_, bus="xhci.0", **extra):
        self.command("device_add", driver=driver, id=id_, bus=bus, **extra)

    def unplug(self, id_):
        self.command("device_del", id=id_)

    def key(self, code, down):
        self.command("input-send-event", events=[{"type": "key", "data": {"down": down, "key": {"type": "qcode",
                                                                                               "data": code}}}])

    def move(self, x):
        self.command("input-send-event", events=[{"type": "rel", "data": {"axis": "x", "value": x}}])


class Vm:
    def __init__(self, args):
        self.ssh = shlex.split(args.ssh)
        self.binary = args.binary
        self.ports = args.control_port, args.port
        self.qmp = Qmp(args.qmp)
        self.stick = args.stick
        self.ctl = None

    def guest(self, command):
        # FreeBSD 11 gives root csh; run everything in sh whatever the login shell is.
        remote = "/bin/sh -c " + shlex.quote(command)
        return subprocess.run(self.ssh + [remote], capture_output=True, text=True, timeout=60, check=True).stdout

    def check_log(self):
        log = self.guest("cat /tmp/usbipd.log 2>/dev/null || true")
        assert "Sanitizer" not in log and "runtime error" not in log, log
        return log

    def start(self):
        if self.ctl:
            self.check_log()
        self.guest("pkill -x usbipd; sleep 0.3; nohup %s > /tmp/usbipd.log 2>&1 < /dev/null &" % self.binary)
        deadline = time.monotonic() + 10
        while True:
            try:
                self.ctl = Controller(self.ports[0])
                self.ctl.ok("hello", proto=1)
                return
            except (OSError, ValueError):
                if time.monotonic() > deadline:
                    raise
                time.sleep(0.1)

    def devices(self):
        return {(int(d["vid"], 16), int(d["pid"], 16)): d for d in self.ctl.status()["devices"]}

    def until(self, what, seconds=10):
        deadline = time.monotonic() + seconds
        while True:
            value = what()
            if value:
                return value
            if time.monotonic() > deadline:
                raise AssertionError("condition not reached; log:\n" + self.guest("tail -20 /tmp/usbipd.log"))
            time.sleep(0.1)

    def slot_of(self, ids):
        return self.until(lambda: self.devices().get(ids))["slot"]

    def exported(self):
        return [d["busid"] for d in devlist(self.ports[1])]

    def attach(self, slot):
        start = time.monotonic()
        self.until(lambda: slot in self.exported())
        dev = Import(self.ports[1], slot)
        assert dev.status == 0, dev.status
        dev.waited = time.monotonic() - start
        return dev

    def host_drivers(self, slot):
        """Drivers newbus has attached on the device's root-hub port."""
        port = slot.split("-")[1]
        out = self.guest("sysctl -a 2>/dev/null | grep '%%location: .* port=%s ' || true" % port)
        return sorted({line.split(".")[1] for line in out.splitlines()})

    def drivers(self, slot):
        """Driver units the guest reports for the device in this slot."""
        for d in self.ctl.status()["devices"]:
            if d["slot"] == slot:
                return [i["driver"] for i in d["interfaces"]]
        return None


def configuration(dev, index=0):
    head = dev.control(0x80, 6, 0x0200 | index, 0, 9)["data"]
    raw = dev.control(0x80, 6, 0x0200 | index, 0, struct.unpack("<H", head[2:4])[0])["data"]
    value, off, ifaces, alt = raw[5], 0, {}, None
    while off < len(raw):
        length, kind = raw[off], raw[off + 1]
        if kind == 4:
            number, setting, _n, cls, sub = raw[off + 2:off + 7]
            alt = ifaces.setdefault((number, setting), {"class": cls, "subclass": sub, "eps": []})
        elif kind == 5 and alt is not None:
            alt["eps"].append((raw[off + 2], raw[off + 3] & 3, struct.unpack("<H", raw[off + 4:off + 6])[0]))
        off += length
    return value, ifaces


def endpoint(alt, kind, direction):
    for address, attr, mps in alt["eps"]:
        if attr == kind and (address >> 7) == direction:
            return address & 15, mps
    raise KeyError((kind, direction))


def step(text):
    print("ok:", text, flush=True)


def keyboard(vm, slot):
    dev = vm.attach(slot)
    d = dev.control(0x80, 6, 0x0100, 0, 18)
    if d["status"] == -ETIMEDOUT:
        # Seen on stock FreeBSD now and then: the first request on endpoint 0 after ukbd is detached is lost.
        # usbcore retries descriptor reads, so an importer recovers the same way.
        print("note: the first control request after the claim timed out; retrying", flush=True)
        d = dev.control(0x80, 6, 0x0100, 0, 18)
    assert (d["status"], struct.unpack("<HH", d["data"][8:12])) == (0, KEYBOARD), d
    value, ifaces = configuration(dev)
    assert dev.set_configuration(value)["status"] == 0
    assert vm.drivers(slot) == [""], vm.drivers(slot)
    assert "ukbd" not in vm.host_drivers(slot), vm.host_drivers(slot)
    ep, mps = endpoint(ifaces[(0, 0)], 3, 1)
    dev.control(0x21, 10, 0, 0)  # SET_IDLE
    pending = dev.submit(ep, IN, length=8)
    dev.quiet(0.5)
    vm.qmp.key("a", True)
    r = dev.wait(pending)
    assert r["status"] == 0 and r["data"][2] == 0x04, r
    vm.qmp.key("a", False)
    assert dev.wait(dev.submit(ep, IN, length=8))["data"][2] == 0
    step("keyboard: claimed from ukbd in %.1f s, SET_CONFIGURATION, interrupt reports for a key press" % dev.waited)
    victim = dev.submit(ep, IN, length=8)
    time.sleep(0.2)
    r = dev.wait(dev.unlink(victim))
    assert (r["command"], r["status"]) == (RET_UNLINK, -ECONNRESET), r
    queued = [dev.submit(ep, IN, length=8) for _ in range(4)]
    assert dev.wait(dev.unlink(queued[3]))["status"] == -ECONNRESET
    assert dev.wait(dev.unlink(queued[0]))["status"] == -ECONNRESET
    vm.qmp.key("b", True)
    r = dev.wait(queued[1])
    assert r["data"][2] == 0x05, r
    vm.qmp.key("b", False)
    assert dev.wait(queued[2])["status"] == 0
    assert victim not in dev.replies and queued[0] not in dev.replies
    step("keyboard: unlink in flight and queued, later transfers keep their order")
    stall = dev.control(0x21, 0x7f, 0, 0)  # no such class request
    assert stall["status"] == -32, stall
    # QEMU's HID device stalls CLEAR_FEATURE(ENDPOINT_HALT); the answer must be the device's own.
    assert dev.control(0x02, 1, 0, 0x80 | ep)["status"] in (0, -32)
    vm.qmp.key("e", True)
    assert dev.wait(dev.submit(ep, IN, length=8))["data"][2] == 0x08
    vm.qmp.key("e", False)
    step("keyboard: a stalled request answers -EPIPE and reports continue")
    return dev


def mouse(vm):
    vm.qmp.plug("usb-mouse", "mouse")
    start = time.monotonic()
    slot = vm.until(lambda: next((d["slot"] for d in vm.devices().values() if d["product"] == "QEMU USB Mouse"), None))
    vm.ctl.rules(rule({"vid": "0627", "pid": "0001"}), rule({"slot": slot}))
    dev = vm.attach(slot)
    waited = time.monotonic() - start
    value, ifaces = configuration(dev)
    dev.set_configuration(value)
    ep, _ = endpoint(ifaces[(0, 0)], 3, 1)
    pending = dev.submit(ep, IN, length=4)
    for _ in range(10):
        vm.qmp.move(5)
        time.sleep(0.05)
    r = dev.wait(pending)
    assert r["status"] == 0 and r["actual"] >= 3, r
    step("mouse: hot-plugged, attached by slot rule %.1f s after device_add, motion report %s" % (waited,
                                                                                               r["data"].hex()))
    return slot, dev


def plug_cycles(vm, cycles=20):
    """Plugging and pulling the same kind of device again and again leaves no claim or slot behind."""
    vm.ctl.rules(rule({"vid": "0627", "pid": "0001"}))
    vm.until(lambda: vm.ctl.status()["slots"]["used"] == 1)
    for i in range(cycles):
        vm.qmp.plug("usb-mouse", "mouse")
        slot = vm.until(lambda: next((d["slot"] for d in vm.devices().values() if d["product"] == "QEMU USB Mouse"),
                                     None))
        dev = vm.attach(slot)
        pending = dev.submit(1, IN, length=4)
        vm.qmp.unplug("mouse")
        r = dev.wait(pending)
        assert r["status"] in (0, -ENODEV), (i, r)
        dev.eof()
        vm.until(lambda: slot not in vm.exported())
        vm.until(lambda: vm.ctl.status()["slots"]["used"] == 1)
    step("%d plug cycles: each claimed, served and freed" % cycles)


class Bot:
    def __init__(self, dev, ifaces):
        self.dev, self.tag = dev, 0
        alt = ifaces[(0, 0)]
        self.ep_in, self.ep_out = endpoint(alt, 2, 1)[0], endpoint(alt, 2, 0)[0]

    def command(self, cdb, length=0, direction=IN, data=b""):
        self.tag += 1
        n = length if direction == IN else len(data)
        cbw = struct.pack("<4sIIBBB16s", b"USBC", self.tag, n, 0x80 if direction == IN else 0, 0, len(cdb), cdb)
        assert self.dev.wait(self.dev.submit(self.ep_out, OUT, data=cbw))["actual"] == 31
        out = b""
        if n:
            if direction == IN:
                r = self.dev.wait(self.dev.submit(self.ep_in, IN, length=n))
                assert r["status"] == 0, r
                out = r["data"]
            else:
                r = self.dev.wait(self.dev.submit(self.ep_out, OUT, data=data))
                assert (r["status"], r["actual"]) == (0, n), r
        csw = self.dev.wait(self.dev.submit(self.ep_in, IN, length=13))["data"]
        assert struct.unpack("<4sI", csw[:8]) == (b"USBS", self.tag), csw
        return csw[12], out

    def read(self, lba, count):
        status, data = self.command(struct.pack(">BBIBHB", 0x28, 0, lba, 0, count, 0), count * 512)
        assert status == 0 and len(data) == count * 512, (status, len(data))
        return data


def storage(vm):
    # On EHCI: FreeBSD's own umass cannot read more than 64 KiB at a time from QEMU's disk on xhci.
    vm.qmp.plug("usb-storage", "msd", bus="ehci.0", drive="stick")
    slot = vm.until(lambda: next((d["slot"] for d in vm.devices().values() if "Mass" in d["product"] or
                                  "HARDDRIVE" in d["product"]), None))
    vm.until(lambda: any(x.startswith("umass") for x in vm.drivers(slot) or []))
    disk = vm.until(lambda: vm.guest("ls /dev/da0 2>/dev/null || true").strip())
    vm.guest("newfs_msdos -F 16 %s >/dev/null && mount_msdosfs %s /mnt" % (disk, disk))
    vm.ctl.rules(rule({"slot": slot}))
    time.sleep(7)
    held = next(d for d in vm.devices().values() if d["slot"] == slot)
    assert (held["state"], held["blocked"]["id"]) == ("blocked", "storage-mounted") and slot not in vm.exported(), held
    vm.guest("umount /mnt")
    step("storage: a mounted disk is held, and taken once it is unmounted")
    dev = vm.attach(slot)
    value, ifaces = configuration(dev)
    dev.set_configuration(value)
    assert dev.control(0xa1, 0xfe, 0, 0, 1)["data"] == b"\0"
    bot = Bot(dev, ifaces)
    bot.command(b"\0" * 6)  # test unit ready (clears the power-on attention)
    bot.command(b"\x03\0\0\0\x12\0", 18)
    status, inquiry = bot.command(b"\x12\0\0\0\x24\0", 36)
    assert status == 0 and inquiry[8:12] == b"QEMU", inquiry
    status, cap = bot.command(b"\x25" + bytes(9), 8)
    last, size = struct.unpack(">II", cap)
    with open(vm.stick, "rb") as f:
        image = f.read()
    assert (last + 1) * size == len(image)
    start = time.monotonic()
    got = hashlib.sha256()
    for lba in range(0, last + 1, 2048):
        got.update(bot.read(lba, min(2048, last + 1 - lba)))
    rate = len(image) / (time.monotonic() - start) / 1e6
    assert got.hexdigest() == hashlib.sha256(image).hexdigest()
    step("storage: claimed from umass, READ(10) of %d MiB matches the image's sha256 (%.0f MB/s)" % (len(image) >> 20,
                                                                                                    rate))
    data = os.urandom(65536)
    status, _ = bot.command(struct.pack(">BBIBHB", 0x2a, 0, 1000, 0, 128, 0), direction=OUT, data=data)
    assert status == 0 and bot.read(1000, 128) == data
    for ep in (0x80 | bot.ep_in, bot.ep_out):
        assert dev.control(0x02, 1, 0, ep)["status"] == 0  # CLEAR_FEATURE(ENDPOINT_HALT)
    assert bot.read(1000, 128) == data
    step("storage: clear-halt on both bulk endpoints, transfers continue")
    bot.command(b"\x35" + bytes(9))
    with open(vm.stick, "rb") as f:
        f.seek(1000 * 512)
        assert f.read(65536) == data
    step("storage: WRITE(10) reaches the image and reads back")

    # Unplug with a large read in progress.
    cbw = struct.pack("<4sIIBBB16s", b"USBC", 999, 4096 * 512, 0x80, 0, 10,
                      struct.pack(">BBIBHB", 0x28, 0, 0, 0, 4096, 0))
    dev.wait(dev.submit(bot.ep_out, OUT, data=cbw))
    pending = [dev.submit(bot.ep_in, IN, length=1 << 19) for _ in range(4)]
    vm.qmp.unplug("msd")
    statuses = [dev.wait(s)["status"] for s in pending]
    assert -ENODEV in statuses, statuses
    dev.eof()
    vm.until(lambda: slot not in vm.exported())
    assert vm.ctl.status()["slots"]["used"] <= 1
    step("storage: device_del during a read answers %s, closes the import and frees the claim" % statuses)


def storage_xhci(vm):
    """The disk behind xhci, as the console's ports are: growing transfers, ones over 64 KiB and short ones."""
    # QEMU keeps the node of a disk pulled during a read, so this plug gets its own.
    node = "stick%d" % time.monotonic_ns()
    vm.qmp.command("blockdev-add", driver="file", filename=vm.stick, locking="off", **{"node-name": node})
    vm.qmp.plug("usb-storage", "msd", bus="xhci.0", drive=node)
    slot = vm.until(lambda: next((d["slot"] for d in vm.devices().values() if "HARDDRIVE" in d["product"]), None), 20)
    vm.until(lambda: vm.guest("ls /dev/da0 2>/dev/null || true").strip(), 20)
    vm.ctl.rules(rule({"slot": slot}))
    dev = vm.attach(slot)
    value, ifaces = configuration(dev)
    dev.set_configuration(value)
    dev.control(0x21, 0xff)  # Bulk-Only reset
    bot = Bot(dev, ifaces)
    bot.command(b"\0" * 6)
    bot.command(b"\x03\0\0\0\x12\0", 18)
    with open(vm.stick, "rb") as f:
        image = f.read()
    # Small before large, so that the transfer on the endpoint has to grow.
    for count in (1, 8, 16, 32, 64, 128, 240, 2048, 9, 1):
        assert bot.read(40, count) == image[40 * 512:(40 + count) * 512], count
    # A buffer much larger than what the device has to send.
    status, short = bot.command(b"\x12\0\0\0\x24\0", 36)
    assert status == 0 and len(short) == 36
    cbw = struct.pack("<4sIIBBB16s", b"USBC", 500, 4096, 0x80, 0, 10, struct.pack(">BBIBHB", 0x28, 0, 40, 0, 8, 0))
    dev.wait(dev.submit(bot.ep_out, OUT, data=cbw))
    r = dev.wait(dev.submit(bot.ep_in, IN, length=200000))
    assert (r["status"], r["data"]) == (0, image[40 * 512:48 * 512]), (r["status"], r["actual"])
    assert dev.wait(dev.submit(bot.ep_in, IN, length=13))["data"][:4] == b"USBS"
    # Several long transfers queued on one endpoint at once keep their order.
    cbw = struct.pack("<4sIIBBB16s", b"USBC", 501, 1 << 20, 0x80, 0, 10,
                      struct.pack(">BBIBHB", 0x28, 0, 40, 0, 2048, 0))
    dev.wait(dev.submit(bot.ep_out, OUT, data=cbw))
    queued = [dev.submit(bot.ep_in, IN, length=1 << 18) for _ in range(4)]
    assert b"".join(dev.wait(s)["data"] for s in queued) == image[40 * 512:(40 + 2048) * 512]
    assert dev.wait(dev.submit(bot.ep_in, IN, length=13))["data"][:4] == b"USBS"
    for count in (1, 8, 17, 64, 129, 2048):
        data = os.urandom(count * 512)
        status, _ = bot.command(struct.pack(">BBIBHB", 0x2a, 0, 3000, 0, count, 0), direction=OUT, data=data)
        assert status == 0 and bot.read(3000, count) == data, count
    step("storage on xhci: reads and writes of 512 bytes to 1 MiB and short reads match byte for byte")
    dev.close()
    vm.ctl.rules()
    vm.qmp.unplug("msd")
    vm.until(lambda: not vm.guest("ls /dev/da0 2>/dev/null || true").strip(), 20)


def loaded_driver(vm, slot, dev):
    """A driver module loaded during a claim makes usb(4) probe every interface again."""
    vm.guest("kldunload if_axge 2>/dev/null; kldload if_axge")
    p = dev.submit(1, IN, length=8)
    time.sleep(2)
    assert "ukbd" not in vm.host_drivers(slot), vm.host_drivers(slot)
    assert slot in [d["slot"] for d in vm.devices().values() if d["state"] == "attached"], vm.ctl.status()
    # The transfer pending while the driver held the endpoint may have completed or failed; an importer asks again.
    if dev.arrived(p):
        dev.wait(p)
        p = dev.submit(1, IN, length=8)
    vm.qmp.key("f", True)
    r = dev.wait(p)
    assert r["status"] == 0 and r["data"][2] == 0x09, r
    vm.qmp.key("f", False)
    assert dev.wait(dev.submit(1, IN, length=8))["data"][2] == 0
    vm.guest("kldunload if_axge")
    step("keyboard: stays claimed when a driver module is loaded")


def audio(vm):
    vm.qmp.plug("usb-audio", "audio", audiodev="snd")
    slot = vm.until(lambda: next((d["slot"] for d in vm.devices().values() if "Audio" in d["product"]), None))
    vm.until(lambda: any(x.startswith("uaudio") for x in vm.drivers(slot) or []))
    vm.ctl.rules(rule({"slot": slot}))
    dev = vm.attach(slot)
    value, ifaces = configuration(dev)
    dev.set_configuration(value)
    assert vm.drivers(slot) == [""] * len({n for n, _ in ifaces}), vm.drivers(slot)
    streaming = next((n, a) for (n, a), alt in sorted(ifaces.items()) if alt["class"] == 1 and alt["subclass"] == 2
                     and alt["eps"])
    assert dev.set_interface(*streaming)["status"] == 0
    ep, mps = endpoint(ifaces[streaming], 1, 0)
    dev.control(0x22, 1, 0x0100, ep, data=struct.pack("<I", 48000)[:3])  # sampling frequency
    packets = [(i * 192, 192) for i in range(10)]
    urbs = [dev.submit(ep, OUT, data=bytes(1920), iso=packets) for _ in range(20)]
    results = [dev.wait(u) for u in urbs]
    assert all(r["status"] == 0 and r["errors"] == 0 and [d[2] for d in r["iso"]] == [192] * 10 for r in results), \
        results[0]
    assert dev.set_interface(streaming[0], 0)["status"] == 0
    assert dev.set_interface(*streaming)["status"] == 0
    assert dev.wait(dev.submit(ep, OUT, data=bytes(1920), iso=packets))["actual"] == 1920
    step("audio: composite claim, SET_INTERFACE twice, 210 isochronous OUT URBs complete")
    victims = [dev.submit(ep, OUT, data=bytes(1920), iso=packets) for _ in range(30)]
    unlinks = {dev.unlink(v): v for v in victims[10:]}
    for u in unlinks:
        assert dev.wait(u)["status"] in (0, -ECONNRESET)
    for v in victims[:10]:
        assert dev.wait(v)["status"] == 0
    step("audio: isochronous transfers unlinked mid-stream")
    dev.close()
    vm.ctl.rules()
    vm.until(lambda: any(x.startswith("uaudio") for x in vm.drivers(slot) or []))
    step("audio: rule removed, uaudio attached again")
    vm.qmp.unplug("audio")


def network(vm):
    vm.qmp.plug("usb-net", "net", netdev="n1")
    slot = vm.until(lambda: next((d["slot"] for d in vm.devices().values() if "Network" in d["product"]), None))
    vm.until(lambda: any(vm.drivers(slot) or []))
    before = vm.drivers(slot)
    # While the default route leaves through it, the adapter is the host's uplink.
    iface = vm.guest("ifconfig -l | tr ' ' '\\n' | grep '^ue' | tail -1").strip()
    dhclient = "pkill -f 'dhclient.*%s'" % iface  # devd starts one, which would fight over the route
    time.sleep(6)  # until it exists
    try:
        vm.guest("service devd stop >/dev/null; %s; ifconfig %s inet 10.9.9.2/24 up && "
                 "{ route -q delete default 2>/dev/null; route -q add default 10.9.9.1; }" % (dhclient, iface))
        vm.ctl.rules(rule({"slot": slot}))
        # Checked at once: FreeBSD 11's cdce resets QEMU's adapter a moment after it starts carrying traffic.
        held = next(d for d in vm.devices().values() if d["slot"] == slot)
        assert held["excluded"] and held["excluded"]["id"] == "ps5-uplink" and slot not in vm.exported(), held
    finally:
        vm.ctl.rules()
        vm.guest("%s; ifconfig %s inet delete 2>/dev/null; route -q delete default 2>/dev/null; "
                 "route -q add default 10.0.2.2; service devd start >/dev/null 2>&1; true" % (dhclient, iface))
    step("network: excluded while it carries the default route")
    slot = vm.until(lambda: next((d["slot"] for d in vm.devices().values() if "Network" in d["product"]), None))
    vm.until(lambda: any(vm.drivers(slot) or []))
    vm.ctl.rules(rule({"slot": slot}))
    dev = vm.attach(slot)
    ncfg = dev.dev["nconfigs"]
    configs = [configuration(dev, i) for i in range(ncfg)]
    value, ifaces = next(c for c in configs if any(a["class"] == 10 for a in c[1].values()) and
                         any(a["class"] == 2 and a["subclass"] == 6 for a in c[1].values()))
    assert dev.set_configuration(value)["status"] == 0
    data_iface, alt = next(k for k, a in sorted(ifaces.items()) if a["class"] == 10 and a["eps"])
    assert dev.set_interface(data_iface, alt)["status"] == 0
    ep_in = endpoint(ifaces[(data_iface, alt)], 2, 1)[0]
    ep_out = endpoint(ifaces[(data_iface, alt)], 2, 0)[0]
    control = next(n for (n, _), a in ifaces.items() if a["class"] == 2)
    dev.control(0x21, 0x43, 0x000f, control)  # SET_ETHERNET_PACKET_FILTER
    mac = bytes.fromhex("525400123456")
    arp = b"\xff" * 6 + mac + b"\x08\x06" + struct.pack(">HHBBH", 1, 0x0800, 6, 4, 1) + mac + bytes((10, 0, 2, 15)) + \
        bytes(6) + bytes((10, 0, 2, 2))
    reads = [dev.submit(ep_in, IN, length=2048) for _ in range(4)]
    assert dev.wait(dev.submit(ep_out, OUT, data=arp, flags=0x40))["actual"] == len(arp)
    reply = dev.wait(reads[0])
    assert reply["status"] == 0 and reply["data"][12:14] == b"\x08\x06" and reply["data"][28:32] == bytes((10, 0, 2, 2)),\
        reply
    step("network: %d configurations, SET_CONFIGURATION %d and SET_INTERFACE, ARP over bulk answered" % (ncfg, value))
    dev.close()
    vm.ctl.rules()
    vm.until(lambda: any(vm.drivers(slot) or []))
    step("network: released, host driver back (%s before, %s after)" % (before, vm.drivers(slot)))
    vm.qmp.unplug("net")


def claim_tool(vm, slot):
    """usbipd-claim (the bounded P7 run): hands the keyboard back when its time is up and on SIGTERM."""
    tool = vm.binary + "-claim"
    for stop in (False, True):
        vm.guest("rm -f /tmp/claim.log; nohup %s %s 0627:0001 %d > /tmp/claim.log 2>&1 < /dev/null &"
                 % (tool, slot, 20 if stop else 5))
        vm.until(lambda: "taken. Press keys now" in vm.guest("cat /tmp/claim.log"), 20)
        assert "ukbd" not in vm.host_drivers(slot), vm.host_drivers(slot)
        for down in (True, False, True, False):
            vm.qmp.key("a", down)
            time.sleep(0.2)
        if stop:
            vm.guest("pkill -TERM -x usbipd-claim")
        vm.until(lambda: "is handed back" in vm.guest("cat /tmp/claim.log"), 10)
        log = vm.guest("cat /tmp/claim.log")
        assert "with a key or button down" in log and " 0 with a key" not in log, log
        assert "Sanitizer" not in log and "runtime error" not in log, log
        assert "ukbd" in vm.host_drivers(slot), vm.host_drivers(slot)
        # It waits for a log client; a signal ends that too.
        vm.guest("pkill -x usbipd-claim; while pgrep -x usbipd-claim >/dev/null; do sleep 0.1; done")
    step("claim tool: keyboard handed back after its time limit and on SIGTERM")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--qmp", required=True)
    ap.add_argument("--ssh", required=True)
    ap.add_argument("--binary", default="/root/tree/build/freebsd/usbipd")
    ap.add_argument("--stick", required=True)
    ap.add_argument("--control-port", type=int, default=19643)
    ap.add_argument("--port", type=int, default=13240)
    ap.add_argument("--only", choices=("storage", "storage_xhci", "audio", "network"), help="run one hot-plugged class")
    args = ap.parse_args()
    vm = Vm(args)
    for stale in ("mouse", "msd", "audio", "net"):
        try:
            vm.qmp.unplug(stale)
        except RuntimeError:
            pass
    time.sleep(1)
    vm.start()
    if args.only:
        {"storage": storage, "storage_xhci": storage_xhci, "audio": audio, "network": network}[args.only](vm)
        return

    status = vm.ctl.status()
    hub = [d for d in status["devices"] if d["excluded"] and d["excluded"]["id"] == "hub"]
    assert hub and status["mode"] == "list", status
    kbd = vm.slot_of(KEYBOARD)
    assert any(x.startswith("ukbd") for x in vm.drivers(kbd)), vm.drivers(kbd)
    step("list: keyboard at %s owned by %s, root hub excluded" % (kbd, vm.drivers(kbd)))
    vm.ctl.rules(rule({"vid": "0627", "pid": "0001"}))
    dev = keyboard(vm, kbd)
    loaded_driver(vm, kbd, dev)

    mouse_slot, mdev = mouse(vm)
    # Read out the motion still queued in the device until a transfer stays pending.
    while True:
        pending = mdev.submit(1, IN, length=4)
        try:
            mdev.wait(pending, timeout=1)
        except socket.timeout:
            break
    start = time.monotonic()
    vm.qmp.unplug("mouse")
    r = mdev.wait(pending)
    assert r["status"] == -ENODEV, r
    mdev.eof()
    vm.until(lambda: mouse_slot not in vm.exported())
    step("mouse: device_del with a transfer pending answers -ENODEV and closes in %.1f s" % (time.monotonic() - start))

    storage(vm)
    storage_xhci(vm)
    audio(vm)
    network(vm)
    plug_cycles(vm)

    # Client loss keeps the claim; the next importer works.
    vm.ctl.rules(rule({"vid": "0627", "pid": "0001"}))
    dev = vm.attach(kbd)
    dev.submit(1, IN, length=8)
    dev.close()
    time.sleep(0.5)
    assert vm.drivers(kbd) == [""]
    dev = vm.attach(kbd)
    p = dev.submit(1, IN, length=8)
    vm.qmp.key("c", True)
    assert dev.wait(p)["data"][2] == 0x06
    vm.qmp.key("c", False)
    step("client loss: claim kept, reimport receives reports")

    # Give back.
    vm.ctl.rules()
    dev.eof()
    vm.until(lambda: any(x.startswith("ukbd") for x in vm.drivers(kbd)))
    step("give-back: rule removed, ukbd attached again")

    # Daemon killed while the keyboard is claimed and a transfer is pending.
    vm.ctl.rules(rule({"slot": kbd}))
    dev = vm.attach(kbd)
    dev.submit(1, IN, length=8)
    time.sleep(0.2)
    vm.guest("pkill -9 -x usbipd")
    dev.eof()
    dev.close()
    vm.start()
    left = vm.drivers(kbd)
    vm.ctl.rules(rule({"slot": kbd}))
    dev = vm.attach(kbd)
    p = dev.submit(1, IN, length=8)
    vm.qmp.key("d", True)
    assert dev.wait(p)["data"][2] == 0x07
    vm.qmp.key("d", False)
    step("kill -9 while claimed: guest alive, drivers then %s, a new daemon claims and serves it" % left)

    # Controller loss releases.
    vm.ctl.close()
    dev.eof()
    deadline = time.monotonic() + 10
    while "ukbd" not in vm.host_drivers(kbd) or vm.guest("pgrep -x usbipd || true").strip():
        assert time.monotonic() < deadline, "usbipd did not release and exit"
        time.sleep(0.2)
    step("controller loss: usbipd released its claims and exited, ukbd attached again")
    claim_tool(vm, kbd)
    print("daemon log:")
    print(vm.check_log())
    print(vm.guest("dmesg | grep -iE 'panic|witness|lock order' | head || true"))


if __name__ == "__main__":
    main()
