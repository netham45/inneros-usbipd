# inneros-usbipd

A USB/IP server that runs as a payload on a jailbroken PS5 and hands chosen USB devices to a Linux guest, whose own
drivers then drive them. It is part of InnerOS; the InnerOS manager starts and controls it.

## What it does

* Takes a device away from the console's driver only when a rule matches it and a session is running, and gives it
  back when the rule or the session ends, when the control connection closes, or when the process exits.
* Rules name a model (`vid`/`pid`), one device (`vid`/`pid`/`serial`) or a port (`slot`).
* Speaks USB/IP 1.1.1 on `127.0.0.1:3240`, and a line-based JSON control protocol on `127.0.0.1:9643`
  (`src/proto/control.h`).
* Never offers hubs, the console's own Bluetooth radio, Sony controllers and accessories, or the adapter carrying the
  console's network. It offers nothing at all until it has identified the console's radio (10.60: `0e8d:3603` on port
  `0-1`).

## State

Tested against emulated devices on stock FreeBSD 11.4 and 14.4 (keyboard, mouse, mass storage, audio output, Ethernet,
serial) and against the fake backend on Linux. On a PS5 (firmware 10.60) only the read-only device listing and one
bounded keyboard claim have been run. Not tested: webcams, Bluetooth dongles, isochronous input, UAS (not
implemented), firmware 13.60.

## Building

    make test                 # host tests with invented devices, under ASan and UBSan (Linux, python3)
    make ps5                  # build/ps5/usbipd.elf and usbipd-list.elf; needs the SDK named in sdk.lock.json,
                              # unpacked as ./.sdk or given as PS5_PAYLOAD_SDK
    make freebsd              # the daemon for stock FreeBSD, run on FreeBSD
    make release              # build/release/: the payload, its manifest, checksums and the source

`usbipd-list.elf` only reads: it prints what the console's USB stack shows and claims nothing.
`make ps5-claim CLAIM_SLOT=1-1 CLAIM_ID=vid:pid` builds a payload that claims that one device for 20 seconds, counts
its reports and gives it back.

`tests/vm.py` runs the daemon against QEMU's USB devices in a FreeBSD guest started by `tests/vm_guest.sh`.

## Licence

GPL-3.0-or-later, see `COPYING`.
