# InnerOS USBIPD

![InnerOS Banner](https://i.imgur.com/dEPe7Hf.png)

---

## About InnerOS

[InnerOS](https://netham45.org/inneros.html) runs unmodified x86-64 Linux distributions and applications on PlayStation 5 without replacing GameOS. A modified Linux Kernel Library (LKL) provides Linux syscalls, process semantics, and memory management while GameOS handles scheduling and hardware access. Linux code executes directly on the console's x86-64 processor.

The PS5 configuration runs as a foreground game session, with a Linux desktop, graphics, audio, input, storage, and networking provided through the InnerOS components. FreeBSD is also supported as a development host. InnerOS releases are free; [Patreon](https://www.patreon.com/InnerOS) is an optional way to support development.


---

## About This Repo

**InnerOS-USBIPD** is the USB/IP server that lends USB devices plugged into the PS5 to the Linux guest, whose own drivers then drive them. It runs as a PS5 payload that the [InnerOS-Launcher](https://github.com/netham45/InnerOS-Launcher) manager starts and controls; the [InnerOS-Kernel](https://github.com/netham45/InnerOS-Kernel) core imports the devices over loopback.

A device is taken from the console's driver only while a session is running and a rule matches it, by model (`vid`/`pid`), by one unit (`vid`/`pid`/`serial`) or by port (`slot`). It is given back when the rule or the session ends, when the manager's control connection closes, or when the process exits. Hubs, the console's own Bluetooth radio, Sony controllers and accessories, and the adapter carrying the console's network are never offered, and nothing is offered until the console's radio has been identified.

The daemon has been tested against emulated keyboard, mouse, mass-storage, audio and Ethernet devices on stock FreeBSD 11.4 and 14.4, and against invented devices on Linux. With the InnerOS kernel core's Linux guest on those two systems, keyboard, mouse, mass storage, audio playback, Ethernet and a serial adapter work at once, through unplugging, replugging and a restart of the daemon. On a PS5 (firmware 10.60) only the device listing and one time-limited keyboard claim have been run. Webcams, Bluetooth dongles and isochronous input are untested, UAS is not implemented, and firmware 13.60 has not been tried.

---

## Technical Usage

### Build and test on Linux

A C toolchain and Python 3 are enough. The tests run the daemon with invented devices under AddressSanitizer and UndefinedBehaviorSanitizer.

```sh
make test
make host    # build/host/usbipd; --export-all serves a keyboard, a disk and a test device
```

### Build the PS5 payloads

Unpack the PS5 Payload SDK named in [`sdk.lock.json`](sdk.lock.json) as `./.sdk`, or point `PS5_PAYLOAD_SDK` at it.

```sh
make ps5        # build/ps5/usbipd.elf and usbipd-list.elf
make release    # build/release/: usbipd.elf, its manifest, the source and SHA256SUMS
```

`usbipd-list.elf` only reads: it prints what the console's USB stack shows and claims nothing. `make ps5-claim CLAIM_SLOT=1-1 CLAIM_ID=vid:pid` builds a payload that claims that one device for 20 seconds, counts its reports and gives it back.

### Protocols

The daemon speaks USB/IP 1.1.1 on `127.0.0.1:3240` and a line-based JSON control protocol on `127.0.0.1:9643`, described in [`src/proto/control.h`](src/proto/control.h). It exits, releasing every device, when the control connection closes.

### Test on FreeBSD

`make freebsd` builds the daemon for stock FreeBSD. [`tests/vm_guest.sh`](tests/vm_guest.sh) starts a QEMU guest and [`tests/vm.py`](tests/vm.py) runs the daemon against QEMU's USB devices in it, including unplugging and killing the daemon.

---

## Credits

Uses the FreeBSD `usb(4)` user interface, the Linux [USB/IP protocol](https://docs.kernel.org/usb/usbip_protocol.html), and the [PS5 Payload SDK](https://github.com/ps5-payload-dev/sdk).

License: **GPL-3.0-or-later**. See [COPYING](COPYING) and the source headers.
