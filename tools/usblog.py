#!/usr/bin/env python3
"""Receive the SweetOne3K console log over USB Ethernet (UDP 192.168.7.2 -> 192.168.7.1:5140).

The phone appears as a CDC-ECM device; Linux names the interface after it, with the MAC 02:00:5e:77:ee:01
(platform/usbnet.c). This brings up the NetworkManager profile "sweet-usb-log" on it (created once, the same as
ios-sweet's receiver uses: 192.168.7.1/24, no default route, IPv6 off), sends a small UDP probe every 2 s so the
phone learns the PC's MAC (it answers ARP), and writes every datagram to stdout and to a file under local/logs/
(ignored by git: device logs never go into the repository). No sudo needed when NetworkManager allows the user.
With --reboot-when-done it sends "reboot-fastboot" (UDP port 5141) once the phone prints its end-of-test line and
waits until fastboot sees the phone again; --reboot sends the command right away.
Usage: usblog.py [--duration S] [--out FILE] [--reboot-when-done] [--reboot]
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
COMMAND = ("192.168.7.2", 5141)
DONE_MARK = b"HOLD POWER + VOL-DOWN FOR FASTBOOT"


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


def send_reboot(timeout=10.0):
    """Send the command a few times; retry while the route is (re)appearing (NetworkManager re-activation)."""
    end = time.monotonic() + timeout
    sent = 0
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as p:
        while sent < 3 and time.monotonic() < end:
            try:
                p.sendto(b"reboot-fastboot", COMMAND)
                sent += 1
            except OSError:
                pass
            time.sleep(0.1)
    return sent > 0


def wait_fastboot(timeout):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        try:
            out = subprocess.run(["fastboot", "devices"], capture_output=True, text=True, timeout=5).stdout
        except (OSError, subprocess.TimeoutExpired):
            out = ""
        if "fastboot" in out:
            return True
        time.sleep(1)
    return False


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--duration", type=float, help="stop after this many seconds (default: until Ctrl-C)")
    ap.add_argument("--out", help="log file (default local/logs/usblog-<time>.txt)")
    ap.add_argument("--reboot-when-done", action="store_true", help="reboot the phone to fastboot after the test")
    ap.add_argument("--reboot", action="store_true", help="only send the reboot command, then wait for fastboot")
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
    if args.reboot:
        if not send_reboot():
            print("usblog: no route to the phone", file=sys.stderr)
            return 1
        ok = wait_fastboot(60)
        print(f"usblog: reboot command sent; fastboot {'back' if ok else 'NOT seen in 60 s'}", file=sys.stderr)
        return 0 if ok else 1
    print(f"usblog: waiting for the phone ({MAC}); writing {out_path}", file=sys.stderr, flush=True)
    start = time.monotonic()
    up_on = None
    last_probe = 0.0
    total = 0
    tail = b""
    rebooting = False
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
            tail = (tail + data)[-256:]
            if args.reboot_when_done and not rebooting and DONE_MARK in tail:
                rebooting = True
                time.sleep(0.5)  # let the last lines arrive
                ok = send_reboot()
                print(f"\nusblog: test done; reboot command {'sent' if ok else 'NOT sent (no route)'}",
                      file=sys.stderr, flush=True)
                end = time.monotonic() + 3
                while time.monotonic() < end:  # the reboot report line
                    try:
                        data, _ = sock.recvfrom(65536)
                        out.write(data)
                        sys.stdout.buffer.write(data)
                    except socket.timeout:
                        pass
                ok = wait_fastboot(60)
                print(f"usblog: fastboot {'back' if ok else 'NOT seen in 60 s'}", file=sys.stderr, flush=True)
                break
    print(f"\nusblog: {total} bytes", file=sys.stderr)


if __name__ == "__main__":
    main()
