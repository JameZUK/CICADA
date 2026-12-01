#!/usr/bin/env python3
"""usb_portpower — cut and restore VBUS on one USB port, to POWER CYCLE a wedged radio.

WHY THIS EXISTS. A radio can wedge in a state that survives MCU resets (393 self-reboots without recovering) because an
MCU reset does NOT reset the SCT or the AT1846S. Only removing power clears that, and remotely there is no power button.

ROOT HUBS CAN SWITCH PORT POWER. What `uhubctl` does is send a USB HUB CLASS control request — CLEAR_FEATURE /
SET_FEATURE of PORT_POWER — to the hub's own devnode. That needs no package, no network and no new kernel interface:
usbfs USBDEVFS_CONTROL is enough, which is what this does in ~40 lines.

WHAT IT NEEDS: write access to the hub devnode (/dev/bus/usb/BBB/DDD). Where that is `root root crw-rw-r--` and
passwordless sudo is not configured, it cannot run as the bench user. Two ways to enable it, either of which makes
remote power-cycling permanent:
    * a udev rule granting the wheel group write on USB hub devices, or
    * one sudoers line for this script.

Note: AND IT MAY STILL NOT WORK EVEN THEN. Whether a given controller honours PORT_POWER varies —
many xHCI root hubs accept the request and do not drop VBUS. This reports what it observes rather
than claiming success: it re-reads the port status and says plainly whether power actually went away.
A radio with its own battery may also stay up regardless. Both are stated, not glossed.

    usb_portpower.py --list
    usb_portpower.py --bus 3 --port 1 --dry-run
    usb_portpower.py --bus 3 --port 1 --cycle --secs 5
"""
import argparse
import fcntl
import os
import struct
import sys
import time

USBDEVFS_CONTROL = 0xC0185500          # _IOWR('U', 0, struct usbdevfs_ctrltransfer)
RT_SET_PORT = 0x23                     # host->device | class | other (port)
RT_GET_PORT = 0xA3
REQ_CLEAR_FEATURE, REQ_SET_FEATURE, REQ_GET_STATUS = 0x01, 0x03, 0x00
FEAT_PORT_POWER = 8
PORT_STAT_POWER = 0x0100


def _ctrl(fd, rtype, req, value, index, data=b"", length=0, timeout=1000):
    buf = bytearray(data) if data else bytearray(length)
    addr = 0
    if buf:
        import ctypes
        arr = (ctypes.c_char * len(buf)).from_buffer(buf)
        addr = ctypes.addressof(arr)
        _ctrl._keep = arr                      # keep the buffer alive across the ioctl
    pkt = struct.pack("BBHHHIP", rtype, req, value, index, len(buf), timeout, addr)
    fcntl.ioctl(fd, USBDEVFS_CONTROL, pkt)
    return bytes(buf)


def hub_node(bus, dev=1):
    return "/dev/bus/usb/%03d/%03d" % (bus, dev)


def port_powered(fd, port):
    st = _ctrl(fd, RT_GET_PORT, REQ_GET_STATUS, 0, port, length=4)
    return bool(struct.unpack("<HH", st)[0] & PORT_STAT_POWER)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bus", type=int, default=3)
    ap.add_argument("--hubdev", type=int, default=1, help="hub's device number (root hub = 1)")
    ap.add_argument("--port", type=int)
    ap.add_argument("--secs", type=float, default=5.0)
    ap.add_argument("--cycle", action="store_true")
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--list", action="store_true")
    a = ap.parse_args()

    node = hub_node(a.bus, a.hubdev)
    if a.list or a.port is None:
        print("hub devnode: %s" % node)
        print("  readable: %s   writable: %s" % (os.access(node, os.R_OK), os.access(node, os.W_OK)))
        if not os.access(node, os.W_OK):
            print("  ⛔ NOT WRITABLE — a hub control request needs write access. Grant it with a udev "
                  "rule for the wheel group, or one sudoers line, and this becomes possible remotely.")
        return 0

    if not os.access(node, os.W_OK):
        print("⛔ %s is not writable by this user — cannot send the hub control request." % node)
        print("   This is a PERMISSION limit, not a missing capability: the request itself needs no "
              "package and no network.")
        return 2

    if a.dry_run:
        print("DRY RUN: would CLEAR_FEATURE(PORT_POWER) on bus %d port %d, wait %.1fs, then "
              "SET_FEATURE(PORT_POWER)." % (a.bus, a.port, a.secs))
        return 0
    if not a.cycle:
        print("refusing to act without --cycle (or --dry-run)")
        return 2

    fd = os.open(node, os.O_RDWR)
    try:
        before = port_powered(fd, a.port)
        print("port %d power before: %s" % (a.port, "ON" if before else "OFF"))
        _ctrl(fd, RT_SET_PORT, REQ_CLEAR_FEATURE, FEAT_PORT_POWER, a.port)
        time.sleep(0.4)
        during = port_powered(fd, a.port)
        print("port %d power after CLEAR: %s%s" % (a.port, "ON" if during else "OFF",
              "   ⚠ the controller IGNORED the request — VBUS did not drop" if during else ""))
        time.sleep(a.secs)
        _ctrl(fd, RT_SET_PORT, REQ_SET_FEATURE, FEAT_PORT_POWER, a.port)
        time.sleep(0.4)
        print("port %d power restored: %s" % (a.port, "ON" if port_powered(fd, a.port) else "OFF"))
        if during:
            print("⇒ NOT a real power cycle. Report it as such; do not claim the radio was reset.")
            return 1
        print("⇒ VBUS was genuinely removed and restored.")
        return 0
    finally:
        os.close(fd)


if __name__ == "__main__":
    sys.exit(main())
