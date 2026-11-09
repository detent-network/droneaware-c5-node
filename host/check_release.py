#!/usr/bin/env python3
"""Checks CI runs on every pull request and release build.

    host/check_release.py secrets
        No private keys or key files in the tracked files, and no private key
        anywhere in the history (run from a full clone: fetch-depth 0).

    host/check_release.py build [--version X.Y.Z] [build-dir]
        After a build: the firmware states the version in main/node.h (and,
        with --version, that it is the one being released), and the signed
        image will still fit an update slot. Signing adds a 4 KB signature
        sector after the image, which esp_ota_end must find inside the slot.

Standard library only, so it runs anywhere CI does.
"""
import csv
import json
import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
KEY_MARKERS = re.compile(rb"-----BEGIN (?:RSA |EC |DSA |OPENSSH |ENCRYPTED )?PRIVATE KEY-----")
KEY_NAMES = re.compile(r"(\.pem|\.key|\.p12|\.pfx|id_rsa|id_ed25519)$|signing", re.I)
SIG_SECTOR = 4096
WARN_FREE = 0.10        # warn when an update slot is more than 90% full


def git(*args):
    return subprocess.run(["git", *args], cwd=ROOT, capture_output=True, check=True).stdout


def check_secrets():
    bad = []
    for name in git("ls-files", "-z").decode().split("\0"):
        if not name:
            continue
        if KEY_NAMES.search(name.rsplit("/", 1)[-1]):
            bad.append(f"{name}: looks like a key file")
        p = ROOT / name
        if p.is_file() and KEY_MARKERS.search(p.read_bytes()):
            bad.append(f"{name}: contains a private key")
    if git("rev-parse", "--is-shallow-repository").strip() == b"true":
        bad.append("shallow clone: the history can't be checked (use fetch-depth: 0)")
    elif KEY_MARKERS.search(git("log", "--all", "-p", "--no-color")):
        bad.append("a private key appears somewhere in the history")
    for b in bad:
        print(f"::error::{b}")
    if bad:
        sys.exit(1)
    print("secrets: no private keys in the files or the history")


def slot_size():
    sizes = []
    for row in csv.reader((ROOT / "partitions.csv").read_text().splitlines()):
        row = [c.strip() for c in row]
        if len(row) >= 5 and not row[0].startswith("#") and row[1] == "app":
            sizes.append(int(row[4], 0))
    if not sizes:
        sys.exit("::error::no app partitions in partitions.csv")
    return min(sizes)


def check_build(build, want):
    version = re.search(r'#define FW_VERSION\s+"([^"]+)"', (ROOT / "main/node.h").read_text())[1]
    if want and version != f"c5node-{want.removeprefix('c5node-')}":
        sys.exit(f"::error::releasing {want}, but main/node.h says {version}: set FW_VERSION first")
    args = json.loads((build / "flasher_args.json").read_text())
    app = (build / args["app"]["file"]).read_bytes()
    if version.encode() not in app:
        sys.exit(f"::error::the firmware doesn't contain {version}")
    slot = slot_size()
    signed = (len(app) + SIG_SECTOR - 1) // SIG_SECTOR * SIG_SECTOR + SIG_SECTOR
    if signed > slot:
        sys.exit(f"::error::signed firmware would be {signed} bytes, the update slot is {slot}")
    free = 1 - signed / slot
    note = f"{version}: signed firmware {signed} bytes, update slot {slot} ({free:.0%} free)"
    print(f"::warning::{note}" if free < WARN_FREE else note)


def main():
    a = sys.argv[1:]
    if a[:1] == ["secrets"]:
        check_secrets()
    elif a[:1] == ["build"]:
        a = a[1:]
        want = None
        if "--version" in a:
            i = a.index("--version")
            want = a[i + 1]
            del a[i:i + 2]
        check_build(ROOT / (a[0] if a else "build-usb"), want)
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()
