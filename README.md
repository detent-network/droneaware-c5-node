# DroneAware ESP32-C5 node

Firmware for a low-cost DroneAware feeder built from two ESP32-C5 boards
wired together over a UART:

- **Board A** joins Wi-Fi, listens for Bluetooth Remote ID, and uploads
  everything to DroneAware. It also keeps board B's firmware up to date over
  the link.
- **Board B** sweeps the Wi-Fi channels for Remote ID and passes what it hears
  to board A. It never joins a network.

One image runs on every supported board (ESP32-C5-KITC-A, Seeed Studio XIAO
ESP32-C5). The board model and the A/B role are kept in NVS and written by the
browser installer, so a pair can mix models.

## Build

Requires **ESP-IDF v6.0.3** (the firmware is not tested on other versions).

```
. ~/esp/esp-idf-v6.0.3/export.sh
idf.py -B build-usb -D SDKCONFIG=sdkconfig.usb \
    -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.usb" build
```

Flash a board over USB (keeps its Wi-Fi, enrollment and role):

```
idf.py -B build-usb -D SDKCONFIG=sdkconfig.usb \
    -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.usb" -p /dev/ttyACM0 flash
```

## Release

1. Set `FW_VERSION` in `main/node.h`. The `c5node-0.` prefix makes the server
   show a TEST badge and skip health alerts; keep it until 1.0.
2. Build, then run `host/make_web.py`. It writes the flash parts and
   `manifest.json` into `web/install/firmware/` (not tracked here).
3. Package the page: `cd web && tar czf c5-beta-install-<version>.tar.gz install`.
   A changed package always gets a new name (`-r2`, `-r3`, ...), never the
   same name as one already sent.
4. Attach the tarball to a GitHub release of this repository, tagged with the
   firmware version.

Hosting notes for the install page are in `web/README.md`.

## Layout

| Path | What it is |
|---|---|
| `main/` | The firmware: capture, two-board link and updates, uplink, setup portal, status light, board table |
| `components/dns_server/` | Espressif's captive-portal DNS server example (Unlicense OR CC0-1.0), unmodified |
| `partitions.csv` | Two app slots for updates, plus the 4 KB `role` partition the installer writes |
| `host/` | Packaging (`make_web.py`) and bench tools |
| `web/install/` | The browser installer page (Web Serial, esptool-js) |

Signing keys never go in this repository.
