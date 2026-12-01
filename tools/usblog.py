#!/usr/bin/env python3
"""Receive the SweetOne3K console log over USB Ethernet (UDP 192.168.7.2 -> 192.168.7.1:5140).

The phone appears as a CDC-ECM device; Linux names the interface after it, with the MAC 02:00:5e:77:ee:01
(platform/usbnet.c). This brings up the NetworkManager profile "sweet-usb-log" on it (created once, the same as
ios-sweet's receiver uses: 192.168.7.1/24, no default route, IPv6 off), sends a small UDP probe every 2 s so the
phone learns the PC's MAC (it answers ARP), and writes every datagram to stdout and to a file under local/logs/
(ignored by git: device logs never go into the repository). No sudo needed when NetworkManager allows the user.
Usage: usblog.py [--duration S] [--out FILE]
"""
import argparse
import datetime
import json
import pathlib
import socket
import subprocess
import sys
import time

MAC = "02:00:5e:77:ee:01"
PROFILE = "sweet-usb-log"
PHONE = ("192.168.7.2", 9)


def interface():
    links = json.loads(subprocess.check_output(["ip", "-j", "link"], text=True))
    return next((l["ifname"] for l in links if l.get("address", "").lower() == MAC), None)


def nm(*args):
    return subprocess.run(["nmcli", *args], check=True, capture_output=True, text=True).stdout


def ensure_profile():
    names = nm("--escape", "no", "-g", "NAME", "connection", "show").splitlines()
    if PROFILE not in names:
        nm("connection", "add", "type", "ethernet", "con-name", PROFILE, "ifname", "*",
           "802-3-ethernet.mac-address", MAC, "ipv4.method", "manual", "ipv4.addresses", "192.168.7.1/24",
           "ipv4.never-default", "yes", "ipv6.method", "disabled", "connection.autoconnect", "yes")


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--duration", type=float, help="stop after this many seconds (default: until Ctrl-C)")
    ap.add_argument("--out", help="log file (default local/logs/usblog-<time>.txt)")
    args = ap.parse_args()
    root = pathlib.Path(__file__).resolve().parent.parent
    out_path = pathlib.Path(args.out) if args.out else \
        root / "local" / "logs" / datetime.datetime.now().strftime("usblog-%Y%m%d-%H%M%S.txt")
    out_path.parent.mkdir(parents=True, exist_ok=True)
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(("0.0.0.0", 5140))
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 20)
    sock.settimeout(0.5)
    ensure_profile()
    print(f"usblog: waiting for the phone ({MAC}); writing {out_path}", file=sys.stderr, flush=True)
    start = time.monotonic()
    up_on = None
    last_probe = 0.0
    total = 0
    with out_path.open("ab", buffering=0) as out:
        while args.duration is None or time.monotonic() - start < args.duration:
            name = interface()
            if name and name != up_on:
                try:
                    cur = nm("--escape", "no", "-g", "GENERAL.CONNECTION", "device", "show", name).strip()
                    if cur != PROFILE:
                        nm("connection", "up", PROFILE, "ifname", name)
                    up_on = name
                    print(f"usblog: {name} up (192.168.7.1)", file=sys.stderr, flush=True)
                except subprocess.CalledProcessError:
                    up_on = None
            elif not name:
                if up_on:
                    print("usblog: phone gone", file=sys.stderr, flush=True)
                up_on = None
            now = time.monotonic()
            if up_on and now - last_probe >= 2:
                try:
                    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as p:
                        p.bind(("192.168.7.1", 0))
                        p.sendto(b"sweetone3k", PHONE)
                except OSError:
                    pass
                last_probe = now
            try:
                data, _ = sock.recvfrom(65536)
            except socket.timeout:
                continue
            total += len(data)
            out.write(data)
            sys.stdout.buffer.write(data)
            sys.stdout.flush()
    print(f"\nusblog: {total} bytes", file=sys.stderr)


if __name__ == "__main__":
    main()
