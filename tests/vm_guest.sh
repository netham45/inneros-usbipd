#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The throwaway FreeBSD guest tests/vm.py runs against.
#   IMAGES=<dir> KEY=<ssh key> vm_guest.sh start|stop 14|11 DIR
# IMAGES holds freebsd-<14|11>-ssh2200.qcow2: a FreeBSD image with sshd on port 2200 that lets KEY in as root.
# start: boots an overlay in DIR with the USB controllers, a keyboard and the backends vm.py hot-plugs, and
# forwards ssh (port 2470 for 14, 2480 for 11) and usbipd's two ports (13240, 19643). One guest at a time.
set -e
action=$1 tier=$2 dir=$3
[ -n "$dir" ] || { echo "usage: $0 start|stop 14|11 DIR" >&2; exit 2; }
images=${IMAGES:?set IMAGES to the directory with the guest images}
ssh_port=2470
[ "$tier" = 11 ] && ssh_port=2480
ssh="ssh -i ${KEY:?set KEY to the ssh key the image accepts} -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR"
mkdir -p "$dir"
cd "$dir"

if [ "$action" = stop ]; then
    [ -f tunnel.pid ] && kill "$(cat tunnel.pid)" 2>/dev/null || true
    [ -f qemu.pid ] && kill "$(cat qemu.pid)" 2>/dev/null || true
    rm -f tunnel.pid qemu.pid qmp.sock disk.qcow2
    exit 0
fi

qemu-img create -q -f qcow2 -F qcow2 -b "$images/freebsd-$tier-ssh2200.qcow2" disk.qcow2
[ -f stick.img ] || head -c 67108864 /dev/urandom > stick.img
qemu-system-x86_64 -name "usbipd-$tier" -machine pc -accel kvm -cpu host -m 2048 -smp 2 \
    -drive file=disk.qcow2,format=qcow2,if=virtio \
    -netdev user,id=n0,ipv6=off,hostfwd=tcp:127.0.0.1:$ssh_port-:2200 -device virtio-net-pci,netdev=n0 \
    -device qemu-xhci,id=xhci -device usb-ehci,id=ehci -device usb-kbd,bus=xhci.0,id=kbd \
    -blockdev driver=file,filename=stick.img,node-name=stick -netdev user,id=n1 -audiodev none,id=snd \
    -display none -monitor none -qmp unix:qmp.sock,server=on,wait=off -serial file:serial.log \
    -daemonize -pidfile qemu.pid 2>/dev/null
for i in $(seq 1 60); do
    timeout 10 $ssh -o ConnectTimeout=3 -p $ssh_port root@127.0.0.1 true </dev/null >/dev/null 2>&1 && break
    sleep 2
done
$ssh -N -p $ssh_port -o ExitOnForwardFailure=yes -L 127.0.0.1:13240:127.0.0.1:3240 \
    -L 127.0.0.1:19643:127.0.0.1:9643 root@127.0.0.1 </dev/null >/dev/null 2>&1 &
echo $! > tunnel.pid
echo "up: $ssh -p $ssh_port root@127.0.0.1"
