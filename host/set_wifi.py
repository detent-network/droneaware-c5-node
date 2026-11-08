#!/usr/bin/env python3
"""
Move an enrolled c5node to a different Wi-Fi network without enrolling again.
The password is read without echo and goes only to the board.

    set_wifi.py --port /dev/serial/by-id/usb-Espressif_..._<MAC>-if00 [--slot home|mobile|work]

The node keeps one network per slot (home, mobile hotspot, work) and joins
home first, then work, then mobile when more than one is in range.
"""
import argparse
import getpass
import sys
import time

import serial


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", required=True)
    ap.add_argument("--slot", choices=["home", "mobile", "work"], default="home")
    a = ap.parse_args()

    ssid = input("Wi-Fi network name: ").strip()
    password = getpass.getpass("Password (not shown): ")
    if not ssid or "\t" in ssid + password:
        sys.exit("network name required; no tabs allowed")

    s = serial.Serial()
    s.port, s.baudrate, s.timeout = a.port, 115200, 0.3
    s.dtr = s.rts = False
    s.open()
    end = time.time() + 5          # opening the port resets the board; let it boot
    while time.time() < end:
        s.read(4096)
    s.write(f"wifi\t{ssid}\t{password}\t{a.slot}\n".encode())
    buf = b""
    end = time.time() + 5
    while time.time() < end and b"wifi" not in buf:
        buf += s.read(4096)
    s.close()
    line = next((l for l in buf.decode("utf-8", "replace").splitlines() if l.startswith("wifi")), "")
    print(line or "no answer from the board (is it enrolled?)")


if __name__ == "__main__":
    main()
