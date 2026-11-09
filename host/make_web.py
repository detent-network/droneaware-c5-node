#!/usr/bin/env python3
"""Package a build for the browser installer.

    host/make_web.py [--allow-signed] [build-dir]        (default: build-usb)

Writes web/install/firmware/<version>/ with the four flash parts and
web/install/firmware/manifest.json, which the install page reads. Only the
parts in flasher_args.json are written, at their own offsets, so a reinstall
leaves the nvs partition (Wi-Fi, node credential, board role) alone. A single
merged image would fill the gap over nvs with 0xFF and wipe it.

From 0.9.3 the firmware must be signed, but not here: this packages the
UNSIGNED build, and host/sign_release.py signs it on the release machine,
where the key lives. An image that is already signed is refused (it would be
the bench test key), unless --allow-signed, for trying the page on the bench.

Then copy web/install/ to the host as-is (see web/README.md).
"""
import hashlib
import json
import pathlib
import re
import shutil
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
args_in = [a for a in sys.argv[1:] if not a.startswith("--")]
allow_signed = "--allow-signed" in sys.argv[1:]
build = ROOT / (args_in[0] if args_in else "build-usb")
out = ROOT / "web" / "install" / "firmware"

version = re.search(r'#define FW_VERSION\s+"([^"]+)"', (ROOT / "main" / "node.h").read_text())[1]
args = json.loads((build / "flasher_args.json").read_text())
elf = next(build.glob("*.elf"))
build_id = hashlib.sha256(elf.read_bytes()).hexdigest()[:8]   # what `status` calls "build"

# The image must say which version it is; a stale build dir would ship the wrong one.
app = build / args["app"]["file"]
if version.encode() not in app.read_bytes():
    sys.exit(f"{app} doesn't contain {version}: rebuild first")

# A Secure Boot V2 signature sector follows the image at a 4 KB boundary; the
# key digest (what boards trust) is SHA-256 of the key fields of its first block.
def signature_of(data):
    if len(data) < 4096 or data[-4096] != 0xE7:
        return None
    blk = data[-4096:-4096 + 1216]
    return {"scheme": "secure-boot-v2-rsa3072", "key_digest": hashlib.sha256(blk[36:36 + 776]).hexdigest()}

app_sig = signature_of(app.read_bytes())
if app_sig and not allow_signed:
    sys.exit(f"{app} is already signed (key {app_sig['key_digest'][:16]}...): package the unsigned build "
             "and sign it with host/sign_release.py, or pass --allow-signed for a bench test")

# One version per package, so nobody can install an older build from it.
dest = out / version
if out.exists():
    for old in out.iterdir():
        if old.is_dir():
            shutil.rmtree(old)
dest.mkdir(parents=True)

NAMES = {"bootloader": "bootloader", "partition-table": "partition table", "otadata": "boot slot selector",
         "app": "firmware"}
files = []
for key in ("bootloader", "partition-table", "otadata", "app"):
    src = build / args[key]["file"]
    data = src.read_bytes()
    if len(data) % 4:
        sys.exit(f"{src} isn't a multiple of 4 bytes; the page's flash check assumes it is")
    shutil.copyfile(src, dest / src.name)
    files.append({
        "part": key,
        "name": NAMES[key],
        "offset": int(args[key]["offset"], 16),
        "path": f"{version}/{src.name}",
        "size": len(data),
        "sha256": hashlib.sha256(data).hexdigest(),
        "md5": hashlib.md5(data).hexdigest(),
    })

# The board's role goes in its own partition, written with the firmware; the
# firmware applies it at its next start and erases it (link_role_from_installer).
role_part = next(l.split(",") for l in (ROOT / "partitions.csv").read_text().splitlines()
                 if l.split(",")[0].strip() == "role")
role_off, role_size = int(role_part[3], 16), int(role_part[4], 16)

# The boards come from the firmware's own table (main/board.c), so the
# installer can't offer one the firmware doesn't know. What the page shows
# and checks about each board lives here.
table = re.findall(r'\{\s*"([a-z0-9-]+)",\s*"([^"]+)",\s*BOARD_LED_(\w+)', (ROOT / "main" / "board.c").read_text())
BOARD_PAGE = {
    "kitc-a": {"label": "ESP32-C5-KITC-A", "about": "Two USB-C ports and a color status light. Pins labeled 23, 24, 5V and G.",
               "flash_mb": 4, "pins": {"tx": "23", "rx": "24", "v": "5V", "g": "G"}},
    "xiao":   {"label": "Seeed Studio XIAO ESP32-C5", "about": "Thumb-sized, one USB-C port and a small yellow light. Pins labeled D4, D5, VBUS (its 5V pin) and GND.",
               "flash_mb": 8, "pins": {"tx": "D4", "rx": "D5", "v": "VBUS", "g": "GND"}},
    "other":  {"label": "Another ESP32-C5 board", "about": "Untested. It may not work; the status light stays off.",
               "flash_mb": None, "pins": {"tx": "GPIO23", "rx": "GPIO24", "v": "5V", "g": "GND"}},
}
missing = [b for b, _, _ in table if b not in BOARD_PAGE]
if missing:
    sys.exit(f"board.c has boards the installer doesn't describe: {missing}")
boards = [{"id": b, "led": led.lower(), **BOARD_PAGE[b]} for b, _, led in table]

# One role record per role and board: "DAROLE1 <role> 23 24 board=<id>".
roles = {}
for r in ("a", "b"):
    roles[r] = {}
    for b in boards:
        data = f"DAROLE1 {r} 23 24 board={b['id']}\n".encode().ljust(role_size, b"\xff")
        name = f"role-{r}-{b['id']}.bin"
        (dest / name).write_bytes(data)
        roles[r][b["id"]] = {"part": "role", "name": f"board {r.upper()} role", "offset": role_off,
                             "path": f"{version}/{name}", "size": len(data),
                             "sha256": hashlib.sha256(data).hexdigest(), "md5": hashlib.md5(data).hexdigest()}

manifest = {
    "version": version,
    "build": build_id,
    "chip": "ESP32-C5",
    "min_revision": [1, 0],          # IDF v6 images don't boot on earlier silicon
    "min_flash_mb": 4,
    "flash": args["flash_settings"],
    "files": files,
    "signature": app_sig,            # None until host/sign_release.py signs the firmware
    "boards": boards,
    "roles": roles,
}
(out / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")

# What boards read to update themselves over the internet (main/fwupdate.c):
# flat, so the firmware's small JSON helpers can read it. sign_release.py
# rewrites it with the signed firmware's size, checksum and key.
app_entry = next(f for f in files if f["part"] == "app")
ota = {"version": version, "build": build_id, "path": app_entry["path"], "size": app_entry["size"],
       "sha256": app_entry["sha256"], "key_digest": app_sig["key_digest"] if app_sig else "", "enabled": True}
(out / "ota.json").write_text(json.dumps(ota, indent=2) + "\n")
print(f"packaged {version} (build {build_id}) into {dest.relative_to(ROOT)}")
for f in files + [x for r in roles.values() for x in r.values()]:
    print(f"  0x{f['offset']:06x}  {f['size']:>8}  {f['path']}")
