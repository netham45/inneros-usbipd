# SPDX-License-Identifier: GPL-3.0-or-later
"""A USB/IP client and a controller for usbipd, for the tests and for runs against a VM."""
import json
import socket
import struct

CMD_SUBMIT, CMD_UNLINK, RET_SUBMIT, RET_UNLINK = 1, 2, 3, 4
OUT, IN = 0, 1
NO_ISO = 0xffffffff
SHORT_NOT_OK = 0x0001
ZERO_PACKET = 0x0040
EPIPE, ENOENT, ENOMEM, ENODEV, EINVAL, EMSGSIZE, ECONNRESET, ETIMEDOUT, EREMOTEIO = 32, 2, 12, 19, 22, 90, 104, 110, 121


def recv_exact(sock, n):
    data = bytearray()
    while len(data) < n:
        chunk = sock.recv(n - len(data))
        if not chunk:
            raise EOFError("connection closed")
        data += chunk
    return bytes(data)


def parse_device(raw):
    path, busid, busnum, devnum, speed, vid, pid, bcd, cls, sub, proto, cfg, ncfg, nif = struct.unpack(
        ">256s32sIIIHHHBBBBBB", raw)
    return {"path": path.split(b"\0")[0].decode(), "busid": busid.split(b"\0")[0].decode(), "busnum": busnum,
            "devnum": devnum, "speed": speed, "vid": vid, "pid": pid, "bcd": bcd, "class": cls, "subclass": sub,
            "protocol": proto, "config": cfg, "nconfigs": ncfg, "nifaces": nif}


def devlist(port, host="127.0.0.1", timeout=10):
    with socket.create_connection((host, port), timeout=timeout) as s:
        s.sendall(struct.pack(">HHI", 0x0111, 0x8005, 0))
        version, code, status = struct.unpack(">HHI", recv_exact(s, 8))
        assert (version, code, status) == (0x0111, 0x0005, 0)
        devices = []
        for _ in range(struct.unpack(">I", recv_exact(s, 4))[0]):
            dev = parse_device(recv_exact(s, 312))
            dev["interfaces"] = [tuple(recv_exact(s, 4)[:3]) for _ in range(dev["nifaces"])]
            devices.append(dev)
        assert s.recv(1) == b""
        return devices


class Import:
    """An imported device and its URB stream."""

    def __init__(self, port, busid, host="127.0.0.1", timeout=10):
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.sock.sendall(struct.pack(">HHI32s", 0x0111, 0x8003, 0, busid.encode()))
        version, code, self.status = struct.unpack(">HHI", recv_exact(self.sock, 8))
        assert (version, code) == (0x0111, 0x0003)
        if self.status:
            self.sock.close()
            return
        self.dev = parse_device(recv_exact(self.sock, 312))
        self.devid = self.dev["busnum"] << 16 | self.dev["devnum"]
        self.seq = 0
        self.kind = {}     # seqnum -> (is_in, npackets)
        self.replies = {}  # replies read while waiting for another one

    def close(self):
        self.sock.close()

    def submit(self, ep, direction, length=None, data=b"", setup=bytes(8), flags=0, iso=None, interval=0):
        """iso: list of (offset, length). Returns the seqnum."""
        self.seq += 1
        if length is None:
            length = len(data)
        np = NO_ISO if iso is None else len(iso)
        msg = struct.pack(">IIIIIIIIII8s", CMD_SUBMIT, self.seq, self.devid, direction, ep, flags, length, 0, np,
                          interval, setup)
        if direction == OUT:
            msg += data
        for offset, n in iso or []:
            msg += struct.pack(">IIIi", offset, n, 0, 0)
        self.kind[self.seq] = (direction == IN, 0 if iso is None else len(iso))
        self.sock.sendall(msg)
        return self.seq

    def unlink(self, victim):
        self.seq += 1
        self.sock.sendall(struct.pack(">IIIIII24x", CMD_UNLINK, self.seq, self.devid, 0, 0, victim))
        return self.seq

    def recv(self, timeout=10):
        self.sock.settimeout(timeout)
        hdr = recv_exact(self.sock, 48)
        command, seqnum, devid, direction, ep = struct.unpack(">IIIII", hdr[:20])
        assert devid == 0 and direction == 0 and ep == 0
        status = struct.unpack(">i", hdr[20:24])[0]
        r = {"command": command, "seqnum": seqnum, "status": status}
        if command == RET_UNLINK:
            return r
        assert command == RET_SUBMIT, command
        actual, _start, np, errors = struct.unpack(">IIII", hdr[24:40])
        is_in, packets = self.kind.pop(seqnum)
        r.update(actual=actual, errors=errors, np=np, data=b"", iso=[])
        if is_in:
            r["data"] = recv_exact(self.sock, actual)
        assert np == packets, (np, packets)
        r["iso"] = [struct.unpack(">IIIi", recv_exact(self.sock, 16)) for _ in range(packets)]
        return r

    def arrived(self, seqnum, timeout=0.2):
        """Whether the reply to seqnum is already there or comes within timeout."""
        try:
            while seqnum not in self.replies:
                r = self.recv(timeout)
                self.replies[r["seqnum"]] = r
        except TimeoutError:
            return False
        return True

    def wait(self, seqnum, timeout=10):
        if seqnum in self.replies:
            return self.replies.pop(seqnum)
        while True:
            r = self.recv(timeout)
            if r["seqnum"] == seqnum:
                return r
            self.replies[r["seqnum"]] = r

    def quiet(self, seconds):
        """Assert that nothing arrives for a while."""
        self.sock.settimeout(seconds)
        try:
            data = self.sock.recv(1)
        except socket.timeout:
            return
        raise AssertionError("unexpected data" if data else "connection closed")

    def eof(self, timeout=10):
        self.sock.settimeout(timeout)
        while self.sock.recv(65536):
            pass

    def control(self, type_, req, value=0, index=0, length=0, data=b"", timeout=10):
        direction = IN if type_ & 0x80 else OUT
        if direction == OUT:
            length = len(data)
        setup = struct.pack("<BBHHH", type_, req, value, index, length)
        return self.wait(self.submit(0, direction, length=length, data=data, setup=setup), timeout)

    def set_configuration(self, value=1):
        return self.control(0x00, 9, value)

    def set_interface(self, iface, alt):
        return self.control(0x01, 11, alt, iface)


class Controller:
    def __init__(self, port, host="127.0.0.1", timeout=20):
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.file = self.sock.makefile("rb")
        self.id = 0

    def close(self):
        self.file.close()
        self.sock.close()

    def request(self, op, **members):
        self.id += 1
        self.sock.sendall((json.dumps(dict(members, id=self.id, op=op)) + "\n").encode())
        reply = json.loads(self.file.readline())
        assert reply["id"] == self.id, reply
        return reply

    def ok(self, op, **members):
        reply = self.request(op, **members)
        assert reply["ok"], reply
        return reply

    def rules(self, *rules, session=True):
        return self.ok("rules", session_active=session, rules=list(rules))

    def status(self):
        return self.ok("status")


def rule(match, name="r", enabled=True, **extra):
    return dict(name=name, enabled=enabled, match=match, **extra)
