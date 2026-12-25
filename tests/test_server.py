# SPDX-License-Identifier: GPL-3.0-or-later
"""usbipd with the fake backend, driven over both of its ports. usage: test_server.py <usbipd> [unittest args]"""
import hashlib
import json
import os
import socket
import struct
import subprocess
import sys
import tempfile
import time
import unittest

from usbip import (ECONNRESET, EINVAL, EMSGSIZE, ENODEV, ENOENT, ENOMEM, EPIPE, EREMOTEIO, IN, OUT, RET_SUBMIT,
                   RET_UNLINK, SHORT_NOT_OK, ZERO_PACKET, Controller, Import, devlist, parse_device, recv_exact,
                   rule)

BINARY = None

KEYBOARD = {"slot": "1-1", "vid": "1209", "pid": "0001", "serial": "KBD0001", "kind": "keyboard"}
DISK = {"slot": "1-2", "vid": "1209", "pid": "0002", "serial": "MSD0001", "kind": "storage"}
TEST = {"slot": "2-3.1", "vid": "1209", "pid": "0003", "serial": "TEST0001", "kind": "test"}
# The PS5's own Bluetooth radio, without which a described bus offers nothing.
RADIO = {"slot": "0-1", "vid": "0e8d", "pid": "3603", "serial": "000000000", "class": 0xef, "subclass": 2,
         "protocol": 1, "interfaces": [{"class": 0xe0, "subclass": 1, "protocol": 1}] * 5}
LISTING = os.path.join(os.path.dirname(os.path.abspath(__file__)), "fixtures", "ps5-list-1060.json")


def console_devices():
    """The devices usbipd-list read on a console (firmware 10.60), as fake devices; the two that are not part of
    the console have invented identities."""
    with open(LISTING) as f:
        listing = json.load(f)
    return [{"slot": d["slot"], "vid": d["vid"], "pid": d["pid"], "serial": d["serial"], "vendor": d["vendor"],
             "product": d["product"], "class": d["class"], "subclass": d["subclass"], "protocol": d["protocol"],
             "interfaces": [dict(i, driver=i["driver"].split(":")[0]) for i in d["interfaces"]]}
            for d in listing["devices"] if not d["result"]]


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class Case(unittest.TestCase):
    devices = None  # None: the built-in set
    export_all = False

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.control_port, self.port = free_port(), free_port()
        config = os.path.join(self.tmp.name, "usbipd.json")
        with open(config, "w") as f:
            json.dump({"schema": 1, "control_port": self.control_port, "usbip_port": self.port}, f)
        args = [BINARY, "--config", config]
        self.fake = os.path.join(self.tmp.name, "bus.json")
        if self.devices is not None:
            self.plug(*self.devices)
            args += ["--fake-devices", self.fake]
        if self.export_all:
            args.append("--export-all")
        self.log = open(os.path.join(self.tmp.name, "log"), "w+b")
        self.addCleanup(self.log.close)
        self.proc = subprocess.Popen(args, stderr=self.log, stdout=self.log)
        self.addCleanup(self.stop)
        self.wait_port(self.port)
        self.ctl = None
        if not self.export_all:
            self.ctl = Controller(self.control_port)
            self.addCleanup(self.ctl.close)

    def wait_port(self, port):
        deadline = time.monotonic() + 5
        while True:
            try:
                socket.create_connection(("127.0.0.1", port), timeout=1).close()
                return
            except OSError:
                if time.monotonic() > deadline:
                    raise
                time.sleep(0.02)

    def stop(self):
        if self.proc.poll() is None:
            self.proc.terminate()
        try:
            code = self.proc.wait(10)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            code = self.proc.wait()
        self.log.seek(0)
        output = self.log.read().decode(errors="replace")
        if code or "Sanitizer" in output or "runtime error" in output:
            self.fail("usbipd exited %s:\n%s" % (code, output))

    def plug(self, *devices, radio=True):
        with open(self.fake + ".new", "w") as f:
            json.dump({"devices": list(devices) + ([RADIO] if radio else [])}, f)
        os.rename(self.fake + ".new", self.fake)

    def status_of(self, slot):
        return next((d for d in self.ctl.status()["devices"] if d["slot"] == slot), None)

    def until(self, what, seconds=10):  # mass storage settles for 5 s before it is claimed
        deadline = time.monotonic() + seconds
        while True:
            value = what()
            if value:
                return value
            self.assertLess(time.monotonic(), deadline, "condition not reached")
            time.sleep(0.05)

    def exported(self):
        return sorted(d["busid"] for d in devlist(self.port))

    def attach(self, slot, *rules):
        if self.ctl:
            self.ctl.rules(*(rules or [rule({"slot": slot})]))
        self.until(lambda: slot in self.exported())
        dev = Import(self.port, slot)
        self.assertEqual(dev.status, 0)
        self.addCleanup(dev.close)
        return dev


class ControlProtocol(Case):
    def test_hello_and_errors(self):
        self.assertEqual(self.ctl.ok("hello", proto=1)["proto"], 1)
        self.assertEqual(self.ctl.request("hello", proto=2)["error"]["code"], "bad_proto")
        self.assertEqual(self.ctl.request("nonsense")["error"]["code"], "unknown_op")
        for bad in [{"vid": "12", "pid": "0001"}, {"slot": "1"}, {"slot": "1-1", "vid": "1209", "pid": "0001"},
                    {"vid": "1209", "pid": "0001", "serial": ""}]:
            reply = self.ctl.request("rules", session_active=True, rules=[rule(bad)])
            self.assertEqual(reply["error"]["code"], "bad_rules", bad)
        reply = self.ctl.request("rules", session_active=True, rules=[dict(rule({"slot": "1-1"}), extra=1)])
        self.assertEqual(reply["error"]["code"], "bad_rules")
        reply = self.ctl.request("rules", session_active=True, rules=[rule({"slot": "1-1"})] * 33)
        self.assertEqual(reply["error"]["code"], "bad_rules")
        # A refused rule set changes nothing.
        self.assertEqual(self.ctl.status()["mode"], "list")

    def test_list_mode_status_and_exclusions(self):
        status = self.ctl.status()
        self.assertEqual(status["mode"], "list")
        self.assertEqual(status["slots"], {"used": 0, "total": 8})
        by_slot = {d["slot"]: d for d in status["devices"]}
        self.assertEqual(by_slot["1-4"]["excluded"]["id"], "sony-hid")
        self.assertEqual(by_slot["2-3"]["excluded"]["id"], "hub")
        self.assertEqual(by_slot["0-1"]["excluded"]["id"], "internal-radio")
        kbd = by_slot["1-1"]
        self.assertEqual((kbd["state"], kbd["excluded"], kbd["blocked"], kbd["speed"]), ("visible", None, None, "low"))
        self.assertEqual(kbd["interfaces"], [{"n": 0, "class": 3, "driver": "usb_hid0"}])
        self.assertEqual(kbd["offer"], {"model": {"vid": "1209", "pid": "0001"},
                                        "exact": {"vid": "1209", "pid": "0001", "serial": "KBD0001"},
                                        "slot": {"slot": "1-1"}})
        self.assertIsNone(by_slot["1-4"]["offer"]["exact"])
        self.assertEqual(self.exported(), [])
        self.assertEqual(Import(self.port, "1-1").status, 1)

    def test_no_claim_without_a_session(self):
        self.ctl.rules(rule({"slot": "1-1"}), session=False)
        time.sleep(1.2)
        self.assertEqual(self.exported(), [])
        self.assertEqual(self.status_of("1-1")["state"], "matched")
        self.assertEqual(self.status_of("1-1")["matched_rules"], [0])

    def test_each_rule_form_and_exclusions_win(self):
        self.ctl.rules(rule({"vid": "1209", "pid": "0001"}), rule({"vid": "1209", "pid": "0002", "serial": "MSD0001"}),
                       rule({"slot": "2-3.1"}), rule({"slot": "1-4"}), rule({"vid": "054c", "pid": "0ce6"}),
                       rule({"slot": "0-1"}), rule({"vid": "1209", "pid": "0003", "serial": "OTHER"}))
        self.until(lambda: len(self.exported()) == 3)
        self.assertEqual(self.exported(), ["1-1", "1-2", "2-3.1"])
        status = self.ctl.status()
        self.assertEqual(status["mode"], "serve")
        self.assertEqual(status["slots"]["used"], 4)
        by_slot = {d["slot"]: d for d in status["devices"]}
        self.assertEqual(by_slot["1-1"]["state"], "attached")
        self.assertEqual(by_slot["2-3.1"]["matched_rules"], [2])
        self.assertEqual(by_slot["1-4"]["state"], "excluded")
        self.assertEqual(by_slot["1-4"]["matched_rules"], [3, 4])

    def test_disabling_a_rule_releases(self):
        dev = self.attach("2-3.1")
        pending = dev.submit(3, IN, length=16)
        dev.quiet(0.2)
        self.ctl.rules(rule({"slot": "2-3.1"}, enabled=False))
        r = dev.recv()
        self.assertEqual((r["seqnum"], r["status"]), (pending, -ENODEV))
        dev.eof()
        self.until(lambda: self.exported() == [])
        self.until(lambda: self.status_of("2-3.1")["state"] == "visible")
        self.assertEqual(self.ctl.status()["slots"]["used"], 0)

    def test_session_end_releases(self):
        dev = self.attach("1-1")
        self.ctl.rules(rule({"slot": "1-1"}), session=False)
        dev.eof()
        self.until(lambda: self.exported() == [])

    def test_quit(self):
        dev = self.attach("1-1")
        self.ctl.ok("quit")
        dev.eof()
        self.assertEqual(self.proc.wait(10), 0)

    def test_controller_loss_releases_and_exits(self):
        dev = self.attach("1-1")
        self.ctl.close()
        dev.eof()
        self.assertEqual(self.proc.wait(10), 0)

    def test_second_controller_is_refused(self):
        self.ctl.status()
        with socket.create_connection(("127.0.0.1", self.control_port), timeout=5) as other:
            self.assertEqual(other.recv(1), b"")
        self.ctl.status()


class Connections(Case):
    export_all = True

    def test_one_connection_lists_again_and_again(self):
        self.until(lambda: self.exported())
        first = self.exported()
        with socket.create_connection(("127.0.0.1", self.port), timeout=5) as s:
            for _ in range(3):
                s.sendall(struct.pack(">HHI", 0x0111, 0x8005, 0))
                self.assertEqual(struct.unpack(">HHI", recv_exact(s, 8)), (0x0111, 0x0005, 0))
                busids = []
                for _ in range(struct.unpack(">I", recv_exact(s, 4))[0]):
                    dev = parse_device(recv_exact(s, 312))
                    recv_exact(s, 4 * dev["nifaces"])
                    busids.append(dev["busid"])
                self.assertEqual(sorted(busids), first)

    def test_a_list_is_answered_with_every_import_open(self):
        self.until(lambda: self.exported())
        held = []
        self.addCleanup(lambda: [s.close() for s in held])
        for _ in range(23):  # the core's 16 imports and then some
            held.append(socket.create_connection(("127.0.0.1", self.port), timeout=5))
        self.assertTrue(self.exported())


class Keyboard(Case):
    def test_descriptors_reports_and_unlink(self):
        dev = self.attach("1-1")
        self.assertEqual((dev.dev["vid"], dev.dev["pid"], dev.dev["speed"], dev.dev["config"]), (0x1209, 1, 1, 1))
        desc = dev.control(0x80, 6, 0x0100, 0, 64)
        self.assertEqual((desc["status"], desc["actual"], desc["data"][:2]), (0, 18, b"\x12\x01"))
        self.assertEqual(dev.control(0x80, 6, 0x0200, 0, 9)["actual"], 9)
        self.assertEqual(dev.set_configuration()["status"], 0)
        report = dev.wait(dev.submit(1, IN, length=8))
        self.assertEqual((report["status"], report["actual"], report["data"][0]), (0, 8, 2))
        # In flight: answered by RET_UNLINK alone.
        victim = dev.submit(1, IN, length=8)
        unlink = dev.unlink(victim)
        r = dev.recv()
        self.assertEqual((r["command"], r["seqnum"], r["status"]), (RET_UNLINK, unlink, -ECONNRESET))
        dev.quiet(0.8)
        # Already answered: RET_UNLINK with status 0 after the RET_SUBMIT.
        done = dev.submit(1, IN, length=8)
        self.assertEqual(dev.recv()["command"], RET_SUBMIT)
        r = dev.wait(dev.unlink(done))
        self.assertEqual((r["command"], r["status"]), (RET_UNLINK, 0))

    def test_queued_urbs_unlink_and_order(self):
        dev = self.attach("1-1")
        seqs = [dev.submit(1, IN, length=8) for _ in range(5)]
        r = dev.wait(dev.unlink(seqs[4]))  # queued, not yet on a transfer slot
        self.assertEqual(r["status"], -ECONNRESET)
        order = [dev.recv()["seqnum"] for _ in range(4)]
        self.assertEqual(order, seqs[:4])


class Unplug(Case):
    devices = [TEST, DISK]

    def test_unplug_during_a_transfer(self):
        dev = self.attach("2-3.1")
        pending = dev.submit(3, IN, length=16)
        waiting = dev.submit(1, IN, length=512)
        dev.quiet(0.3)
        self.plug(DISK)
        got = {}
        for _ in range(2):
            r = dev.recv()
            got[r["seqnum"]] = r["status"]
        self.assertEqual(got, {pending: -ENODEV, waiting: -ENODEV})
        dev.eof()
        self.assertNotIn("2-3.1", self.exported())
        self.assertIsNone(self.status_of("2-3.1"))
        self.assertEqual(self.ctl.status()["slots"]["used"], 0)
        # Plugged back in, the rule takes it again.
        self.plug(TEST, DISK)
        self.until(lambda: "2-3.1" in self.exported())

    def test_reattached_driver_drops_the_claim(self):
        dev = self.attach("2-3.1")
        self.plug(dict(TEST, reattach=True), DISK)
        dev.eof()
        status = self.until(lambda: (self.status_of("2-3.1") or {}).get("state") == "error" and
                            self.status_of("2-3.1"))
        self.assertEqual(status["blocked"]["id"], "claim-failed")


class Storage(Case):
    def scsi(self, dev, cdb, length=0, direction=IN, data=b""):
        self.tag = getattr(self, "tag", 0) + 1
        n = length if direction == IN else len(data)
        cbw = struct.pack("<4sIIBBB16s", b"USBC", self.tag, n, 0x80 if direction == IN else 0, 0, len(cdb), cdb)
        self.assertEqual(dev.wait(dev.submit(2, OUT, data=cbw))["actual"], 31)
        out = b""
        if n:
            if direction == IN:
                r = dev.wait(dev.submit(1, IN, length=n))
                self.assertEqual(r["status"], 0)
                out = r["data"]
            else:
                self.assertEqual(dev.wait(dev.submit(2, OUT, data=data))["actual"], n)
        csw = dev.wait(dev.submit(1, IN, length=13))["data"]
        self.assertEqual(struct.unpack("<4sI", csw[:8]), (b"USBS", self.tag))
        return csw[12], out

    def test_read_write(self):
        dev = self.attach("1-2")
        status, inquiry = self.scsi(dev, b"\x12\0\0\0\x24\0", 36)
        self.assertEqual((status, inquiry[8:16]), (0, b"InnerOS "))
        status, cap = self.scsi(dev, b"\x25" + bytes(9), 8)
        last, size = struct.unpack(">II", cap)
        self.assertEqual((last, size), (8191, 512))

        def read(lba, count):
            status, data = self.scsi(dev, struct.pack(">BBIBHB", 0x28, 0, lba, 0, count, 0), count * 512)
            self.assertEqual(status, 0)
            return data

        expected = bytes((b * 31 + i) & 0xff for b in range(100, 2148) for i in range(512))
        self.assertEqual(hashlib.sha256(read(100, 2048)).digest(), hashlib.sha256(expected).digest())
        data = os.urandom(65536)
        status, _ = self.scsi(dev, struct.pack(">BBIBHB", 0x2a, 0, 5000, 0, 128, 0), direction=OUT, data=data)
        self.assertEqual(status, 0)
        self.assertEqual(read(5000, 128), data)


class Replacement(Storage):
    """One core is replaced by the next: every connection of the old one drops at once, in the middle of whatever
    it was doing, and the new one finds the same devices and uses them."""
    devices = [KEYBOARD, DISK, TEST]
    test_read_write = None

    def test_new_core_takes_over(self):
        slots = ["1-1", "1-2", "2-3.1"]
        self.ctl.rules(*[rule({"slot": s}) for s in slots])
        for command in (0x2a, 0x28, 0x2a):  # the old core dies owing a WRITE(10)'s data, or before a READ(10)'s
            self.until(lambda: self.exported() == slots)
            kbd, disk, test = [self.attach_again(s) for s in slots]
            self.assertEqual(self.scsi(disk, b"\0" * 6)[0], 0)
            status, data = self.scsi(disk, struct.pack(">BBIBHB", 0x28, 0, 100, 0, 8, 0), 4096)
            self.assertEqual((status, data[:2]), (0, bytes((100 * 31 + i) & 0xff for i in range(2))))
            test.set_interface(1, 1)
            test.dev_pending = test.submit(3, IN, length=16)
            kbd.submit(1, IN, length=8)
            direction = OUT if command == 0x2a else IN
            cbw = struct.pack("<4sIIBBB16s", b"USBC", 900, 4096, 0x80 if direction == IN else 0, 0, 10,
                              struct.pack(">BBIBHB", command, 0, 200, 0, 8, 0))
            self.assertEqual(disk.wait(disk.submit(2, OUT, data=cbw))["actual"], 31)
            for dev in (kbd, disk, test):
                dev.close()
        self.until(lambda: self.exported() == slots)
        kbd, disk, test = [self.attach_again(s) for s in slots]
        self.assertEqual(self.scsi(disk, b"\0" * 6)[0], 0)
        self.assertEqual(kbd.wait(kbd.submit(1, IN, length=8))["status"], 0)
        test.wait(test.submit(2, OUT, data=b"new core"))
        self.assertEqual(test.wait(test.submit(1, IN, length=64))["data"], b"new core")
        self.assertEqual(self.ctl.status()["slots"]["used"], 4)

    def test_a_core_left_running_loses_its_devices(self):
        slots = ["1-1", "1-2", "2-3.1"]
        self.ctl.rules(*[rule({"slot": s}) for s in slots])
        self.until(lambda: self.exported() == slots)
        old = 0  # the term of a core from before terms; then each core is left behind by the next
        held = [self.attach_again(s) for s in slots]
        for term in (100, 250):
            held[2].submit(3, IN, length=16)
            self.assertEqual([d["busid"] for d in devlist(self.port, term=term)], slots)
            for dev in held:
                dev.sock.settimeout(5)
                with self.assertRaises((EOFError, ConnectionError)):
                    while True:
                        dev.recv(5)
            for _ in range(3):  # it connects again at once, and the devices are free
                self.assertEqual([d["busid"] for d in devlist(self.port, term=old)], slots)
                self.assertEqual([Import(self.port, s, term=old).status for s in slots], [1, 1, 1])
            held = [self.attach_again(s, term) for s in slots]
            self.assertEqual([Import(self.port, s, term=old).status for s in slots], [1, 1, 1])
            self.assertEqual(self.scsi(held[1], b"\0" * 6)[0], 0)
            self.assertEqual(held[0].wait(held[0].submit(1, IN, length=8))["status"], 0)
            old = term

    def attach_again(self, slot, term=0):
        """Import without touching the rules; the old connection may not have been noticed yet."""
        def imported():
            dev = Import(self.port, slot, term=term)
            if dev.status == 0:
                return dev
            dev.close()
        dev = self.until(imported)
        self.addCleanup(dev.close)
        return dev


class Transfers(Case):
    devices = [TEST]

    def test_bulk_order_short_and_zlp(self):
        dev = self.attach("2-3.1")
        reads = [dev.submit(1, IN, length=1024) for _ in range(6)]
        blocks = [bytes([i]) * 1024 for i in range(6)]
        writes = [dev.submit(2, OUT, data=b, flags=ZERO_PACKET) for b in blocks]
        got = [dev.wait(s) for s in reads]
        self.assertEqual([g["data"] for g in got], blocks)
        for s in writes:
            self.assertEqual(dev.wait(s)["actual"], 1024)
        dev.wait(dev.submit(2, OUT, data=b"abc"))
        r = dev.wait(dev.submit(1, IN, length=64, flags=SHORT_NOT_OK))
        self.assertEqual((r["status"], r["actual"], r["data"]), (-EREMOTEIO, 3, b"abc"))
        dev.wait(dev.submit(2, OUT, data=b"abc"))
        r = dev.wait(dev.submit(1, IN, length=64))
        self.assertEqual((r["status"], r["actual"]), (0, 3))

    def test_alternate_setting_and_isochronous(self):
        dev = self.attach("2-3.1")
        iso = [(i * 200, 200) for i in range(8)]
        self.assertEqual(dev.wait(dev.submit(4, IN, length=1600, iso=iso))["status"], -ENOENT)
        pending = dev.submit(3, IN, length=16)  # survives the reconfiguration of another interface
        self.assertEqual(dev.set_interface(1, 1)["status"], 0)
        r = dev.wait(dev.submit(4, IN, length=1600, iso=iso))
        sizes = [100 + 50 * (i % 3) for i in range(8)]
        self.assertEqual((r["status"], r["actual"], r["errors"]), (0, sum(sizes), 0))
        self.assertEqual([(d[0], d[1], d[2], d[3]) for d in r["iso"]],
                         [(i * 200, 200, sizes[i], 0) for i in range(8)])
        self.assertEqual(r["data"], b"".join(bytes((i + j) & 0xff for j in range(n)) for i, n in enumerate(sizes)))
        r = dev.wait(dev.submit(5, OUT, data=bytes(400), iso=[(0, 200), (200, 200)]))
        self.assertEqual((r["status"], r["actual"], [d[2] for d in r["iso"]]), (0, 400, [200, 200]))
        dev.quiet(0.2)
        r = dev.wait(dev.unlink(pending))
        self.assertEqual(r["status"], -ECONNRESET)
        self.assertEqual(dev.set_interface(1, 7)["status"], -EPIPE)
        self.assertEqual(dev.set_interface(1, 0)["status"], 0)
        self.assertEqual(dev.wait(dev.submit(4, IN, length=1600, iso=iso))["status"], -ENOENT)

    def test_a_slow_clear_halt_holds_only_its_endpoint(self):
        self.plug(dict(TEST, clear_halt_ms=1500))
        dev = self.attach("2-3.1")
        self.assertEqual(dev.wait(dev.submit(2, OUT, data=b"one"))["status"], 0)
        self.assertEqual(dev.wait(dev.submit(1, IN, length=3))["data"], b"one")
        # Changing the alternate setting closes every slot: the next use of endpoint 2 resynchronises it.
        self.assertEqual(dev.set_interface(1, 1)["status"], 0)
        began = time.monotonic()
        first = dev.submit(2, OUT, data=b"two")
        second = dev.submit(2, OUT, data=b"three")
        for _ in range(3):
            self.assertEqual(self.ctl.status()["mode"], "serve")
            self.assertEqual(self.exported(), ["2-3.1"])
        self.assertLess(time.monotonic() - began, 1)
        self.assertEqual(dev.wait(first)["status"], 0)
        self.assertEqual(dev.wait(second)["status"], 0)
        self.assertGreaterEqual(time.monotonic() - began, 1.4)
        got = b""
        while len(got) < 8:
            got += dev.wait(dev.submit(1, IN, length=64))["data"]
        self.assertEqual(got, b"twothree")

    def test_configuration_change_keeps_the_claim(self):
        dev = self.attach("2-3.1")
        pending = dev.submit(3, IN, length=16)
        self.assertEqual(dev.set_configuration(2)["status"], 0)
        self.assertEqual(dev.set_configuration(3)["status"], -EPIPE)
        time.sleep(1.2)  # a few polls
        self.assertEqual(self.status_of("2-3.1")["state"], "attached")
        self.assertEqual(devlist(self.port)[0]["config"], 2)
        dev.wait(dev.submit(2, OUT, data=b"still here"))
        self.assertEqual(dev.wait(dev.submit(1, IN, length=64))["data"], b"still here")
        self.assertEqual(dev.wait(dev.unlink(pending))["status"], -ECONNRESET)

    def test_control_stall_halt_and_unlink(self):
        dev = self.attach("2-3.1")
        self.assertEqual(dev.control(0x40, 1, data=b"hello")["actual"], 5)
        self.assertEqual(dev.control(0xc0, 1, length=64)["data"], b"hello")
        self.assertEqual(dev.control(0xc0, 2, length=4)["status"], -EPIPE)
        self.assertEqual(dev.control(0x00, 5, 9)["status"], -EPIPE)  # SET_ADDRESS
        dev.control(0x40, 5, value=0x02)
        self.assertEqual(dev.wait(dev.submit(2, OUT, data=b"x"))["status"], -EPIPE)
        self.assertEqual(dev.control(0x02, 1, 0, 0x02)["status"], 0)
        self.assertEqual(dev.wait(dev.submit(2, OUT, data=b"x"))["status"], 0)
        slow = dev.submit(0, OUT, setup=struct.pack("<BBHHH", 0x40, 4, 0, 0, 0))
        after = dev.submit(0, IN, length=8, setup=struct.pack("<BBHHH", 0xc0, 3, 1, 2, 8))
        time.sleep(0.05)
        r = dev.wait(dev.unlink(slow))
        self.assertEqual(r["status"], -ECONNRESET)
        self.assertEqual(dev.wait(after)["data"], struct.pack("<BBHHH", 0xc0, 3, 1, 2, 8))
        self.assertNotIn(slow, dev.replies)

    def test_limits(self):
        dev = self.attach("2-3.1")
        r = dev.wait(dev.submit(2, OUT, data=bytes((1 << 20) + 1)))
        self.assertEqual(r["status"], -EMSGSIZE)
        r = dev.wait(dev.submit(1, IN, length=(1 << 20) + 1))
        self.assertEqual(r["status"], -EMSGSIZE)
        r = dev.wait(dev.submit(4, IN, length=16, iso=[(8, 16)]))  # alternate 0: no such endpoint
        self.assertEqual((r["status"], len(r["iso"])), (-ENOENT, 1))
        dev.set_interface(1, 1)
        r = dev.wait(dev.submit(4, IN, length=16, iso=[(8, 16)]))  # packet past the buffer
        self.assertEqual((r["status"], r["iso"][0][3]), (-EINVAL, -EINVAL))
        self.assertEqual(dev.wait(dev.submit(4, IN, length=1000, iso=[(0, 1000)]))["status"], -EINVAL)
        self.assertEqual(dev.wait(dev.submit(3, IN, length=16, iso=[(0, 16)]))["status"], -EINVAL)
        self.assertEqual(dev.wait(dev.submit(9, IN, length=16))["status"], -ENOENT)
        # The pending byte limit: 8 MiB of 1 MiB reads, then refusals, and the stream stays usable.
        pending = [dev.submit(3, IN, length=1 << 20) for _ in range(8)]
        self.assertEqual(dev.wait(dev.submit(3, IN, length=1 << 20))["status"], -ENOMEM)
        for s in pending:
            self.assertEqual(dev.wait(dev.unlink(s))["status"], -ECONNRESET)
        # The record limit.
        pending = [dev.submit(3, IN, length=16) for _ in range(256)]
        self.assertEqual(dev.wait(dev.submit(3, IN, length=16))["status"], -ENOMEM)
        for s in pending:
            self.assertEqual(dev.wait(dev.unlink(s))["status"], -ECONNRESET)
        self.assertEqual(dev.control(0x80, 6, 0x0100, 0, 18)["actual"], 18)

    def test_broken_streams_are_closed(self):
        self.ctl.rules(rule({"slot": "2-3.1"}))
        self.until(lambda: self.exported())

        def broken(message):
            dev = Import(self.port, "2-3.1")
            self.assertEqual(dev.status, 0)
            dev.sock.sendall(message(dev.devid))
            dev.eof()
            dev.close()
            self.until(lambda: self.status_of("2-3.1")["state"] == "attached")

        def submit(devid, command=1, length=0, np=0xffffffff):
            return struct.pack(">IIIIIIIIII8s", command, 1, devid, 1, 1, 0, length, 0, np, 0, bytes(8))

        broken(lambda devid: submit(devid + 1))
        broken(lambda devid: submit(devid, command=9))
        broken(lambda devid: submit(devid, np=2000))
        broken(lambda devid: submit(devid, length=1 << 30))
        with socket.create_connection(("127.0.0.1", self.port), timeout=5) as s:
            s.sendall(struct.pack(">HHI", 0x0106, 0x8005, 0))
            self.assertEqual(s.recv(1), b"")
        self.assertEqual(self.exported(), ["2-3.1"])

    def test_client_loss_keeps_the_claim_and_restores_defaults(self):
        dev = self.attach("2-3.1")
        dev.set_interface(1, 1)
        dev.submit(3, IN, length=16)
        dev.submit(1, IN, length=512)
        self.assertEqual(Import(self.port, "2-3.1").status, 1)  # one importer
        dev.close()
        time.sleep(0.3)
        self.assertEqual(self.status_of("2-3.1")["state"], "attached")
        again = self.attach("2-3.1")
        iso = [(0, 200)]
        self.assertEqual(again.wait(again.submit(4, IN, length=200, iso=iso))["status"], -ENOENT)
        again.wait(again.submit(2, OUT, data=b"fresh"))
        self.assertEqual(again.wait(again.submit(1, IN, length=64))["data"], b"fresh")


class Holds(Case):
    devices = [DISK]

    def test_mounted_storage_needs_confirmation(self):
        self.plug(dict(DISK, mounted=True))
        self.ctl.ok("rescan")
        self.ctl.rules(rule({"slot": "1-2"}))
        time.sleep(1.2)
        status = self.status_of("1-2")
        self.assertEqual((status["state"], status["blocked"]["id"]), ("blocked", "storage-mounted"))
        self.assertEqual(self.exported(), [])
        self.ctl.rules(rule({"slot": "1-2"}, allow_mounted=True))
        self.until(lambda: self.exported() == ["1-2"])

    def test_claim_slots(self):
        def four(slot):
            return {"slot": slot, "vid": "1209", "pid": "0100",
                    "interfaces": [{"class": 255}, {"class": 255}, {"class": 255}, {"class": 255}]}

        self.plug(four("1-1"), four("1-2"), four("1-3"))
        self.ctl.rules(rule({"vid": "1209", "pid": "0100"}))
        self.until(lambda: len(self.exported()) == 2)
        time.sleep(1)
        status = self.ctl.status()
        self.assertEqual(status["slots"], {"used": 8, "total": 8})
        states = sorted((d["state"], d["blocked"] and d["blocked"]["id"]) for d in status["devices"]
                        if d["slot"] != "0-1")
        self.assertEqual(states, [("attached", None), ("attached", None), ("blocked", "claim-slots")])

    def test_failed_claim_is_an_error_until_the_rules_change(self):
        self.plug(dict(DISK, claim_fail=True))
        self.ctl.rules(rule({"slot": "1-2"}))
        self.until(lambda: self.status_of("1-2")["state"] == "error")
        self.assertEqual(self.ctl.status()["slots"]["used"], 0)
        self.plug(DISK)
        time.sleep(1.2)
        self.assertEqual(self.status_of("1-2")["state"], "error")
        self.ctl.rules(rule({"slot": "1-2"}))
        self.until(lambda: self.exported() == ["1-2"])

    def test_uplink_and_noperm_are_excluded(self):
        self.plug(dict(DISK, uplink=True), dict(KEYBOARD, noperm=True))
        self.ctl.rules(rule({"slot": "1-2"}), rule({"slot": "1-1"}))
        time.sleep(1.2)
        self.assertEqual(self.status_of("1-2")["excluded"]["id"], "ps5-uplink")
        self.assertEqual(self.status_of("1-1")["excluded"]["id"], "no-perm-quirk")
        self.assertEqual(self.exported(), [])


RADIO_RULES = [rule({"vid": "0e8d", "pid": "3603"}), rule({"vid": "0e8d", "pid": "3603", "serial": "000000000"}),
               rule({"slot": "0-1"}), rule({"vid": "0e8d", "pid": "3603"}, allow_mounted=True)]
EVERY_DEVICE = [rule({"vid": "1209", "pid": "0012"}), rule({"vid": "1209", "pid": "0011"}),
                rule({"vid": "0a12", "pid": "0001"})]
DONGLE = {"slot": "1-3", "vid": "0a12", "pid": "0001", "class": 0xe0, "subclass": 1, "protocol": 1,
          "interfaces": [{"class": 0xe0, "subclass": 1, "protocol": 1}]}


class Console(Case):
    """The console's own listing, and what a rule or an importer can reach in it."""
    devices = []

    def plug(self, *devices, radio=False):
        """Only what is named: the radio comes from the listing."""
        super().plug(*devices, radio=radio)

    def setUp(self):
        super().setUp()
        self.listed = console_devices()
        self.own = [d for d in self.listed if d["slot"] == "0-1"]
        self.external = [d for d in self.listed if d["slot"] != "0-1"]
        self.assertEqual([(d["vid"], d["pid"]) for d in self.own], [("0e8d", "3603")])

    def show(self, *devices):
        self.plug(*devices)
        self.ctl.ok("rescan")

    def verdicts(self):
        return {d["slot"]: d["excluded"] and d["excluded"]["id"] for d in self.ctl.status()["devices"]}

    def refused(self, slot):
        dev = Import(self.port, slot)
        self.addCleanup(dev.close)
        self.assertEqual(dev.status, 1, slot)

    def test_listing_offers_the_external_devices_only(self):
        self.show(*self.listed)
        self.assertEqual(self.verdicts(), {"0-1": "internal-radio", "1-1": None, "2-2.4": None})
        self.ctl.rules(*(EVERY_DEVICE + RADIO_RULES))
        self.until(lambda: self.exported() == ["1-1", "2-2.4"])

    def test_no_rule_or_import_reaches_the_radio(self):
        self.show(*self.listed)
        for r in RADIO_RULES:
            self.ctl.rules(r)
            time.sleep(1.1)
            radio = self.status_of("0-1")
            self.assertEqual((radio["state"], radio["excluded"]["id"]), ("excluded", "internal-radio"), r)
            self.assertEqual(self.exported(), [])
            self.refused("0-1")
        self.assertEqual(self.ctl.status()["slots"]["used"], 0)

    def test_dongles(self):
        twin = dict(RADIO, slot="1-4")
        self.show(*self.listed, DONGLE, twin)
        self.assertEqual(self.verdicts()["1-3"], None)
        self.assertEqual(self.verdicts()["1-4"], "internal-radio")
        self.ctl.rules(rule({"slot": "1-3"}), rule({"slot": "1-4"}), *RADIO_RULES)
        self.until(lambda: self.exported() == ["1-3"])
        time.sleep(1.1)
        self.assertEqual(self.exported(), ["1-3"])
        self.refused("1-4")

    def test_whatever_takes_the_radios_port_is_refused(self):
        self.show(*self.listed)
        self.ctl.rules(rule({"slot": "0-1"}), rule({"vid": "0e8d", "pid": "0608"}))
        self.show(*self.external, dict(RADIO, pid="0608"))
        time.sleep(1.1)
        self.assertEqual(self.verdicts()["0-1"], "internal-radio")
        self.assertEqual(self.exported(), [])
        self.refused("0-1")

    def nothing_offered(self, *other):
        self.show(*self.external, *other)
        self.ctl.rules(*(EVERY_DEVICE + RADIO_RULES + [rule({"slot": "1-1"})]))
        time.sleep(1.2)
        verdicts = self.verdicts()
        self.assertEqual((verdicts["1-1"], verdicts["2-2.4"]), ("radio-not-identified",) * 2)
        self.assertEqual(self.exported(), [])
        for slot in verdicts:
            self.refused(slot)
        with open(self.log.name, "rb") as f:
            log = f.read().decode()
        self.assertIn("radio was not identified", log)
        self.assertIn("1209:0011", log)

    def test_nothing_is_offered_without_the_radio(self):
        self.nothing_offered()

    def test_the_radios_model_on_another_port_is_not_the_radio(self):
        self.nothing_offered(dict(RADIO, slot="1-4"))

    def test_another_device_on_the_radios_port_is_not_the_radio(self):
        self.nothing_offered(dict(RADIO, pid="7961"))


class ExportAllConsole(Case):
    """Even the mode that needs no controller and no rules leaves the radio alone."""
    export_all = True

    @property
    def devices(self):
        return console_devices()

    def plug(self, *devices, radio=False):
        super().plug(*devices, radio=radio)

    # The listing is in place before the daemon starts.
    def test_exports_all_but_the_radio(self):
        self.until(lambda: self.exported() == ["1-1", "2-2.4"])
        dev = Import(self.port, "0-1")
        self.addCleanup(dev.close)
        self.assertEqual(dev.status, 1)


class ExportAll(Case):
    export_all = True

    def test_exports_without_a_controller(self):
        self.until(lambda: self.exported() == ["1-1", "1-2", "2-3.1"])


if __name__ == "__main__":
    BINARY = os.path.abspath(sys.argv.pop(1))
    unittest.main()
