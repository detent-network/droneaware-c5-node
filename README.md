# DroneAware ESP32-C5 node

Firmware for a low-cost DroneAware feeder built from two ESP32-C5 boards
wired together over a UART:

- **Board A** joins Wi-Fi, listens for Bluetooth Remote ID, and uploads
  everything to DroneAware. It also keeps board B's firmware up to date over
  the link.
- **Board B** sweeps the Wi-Fi channels for Remote ID and passes what it hears
  to board A. It never joins a network.

> **Beta.** Versions `c5node-0.x` are beta releases for testers. Nodes running
> them show a TEST badge in My Nodes. Expect changes before 1.0.

Most people don't need to build anything: the browser installer at
<https://droneaware.io/c5-beta/> installs the signed release and walks
through wiring and enrollment.

## Supported boards

One image runs on every supported board. The board model and the A/B role
are kept in NVS and written by the browser installer, so a pair can mix
models.

- Espressif ESP32-C5-KITC-A
- Seeed Studio XIAO ESP32-C5

Other ESP32-C5 boards may work but aren't supported yet. Chip revision v1.0
or later and 4 MB of flash are required.

## Build

Requires **ESP-IDF v6.0.3** (the firmware is not tested on other versions).

```
. ~/esp/esp-idf-v6.0.3/export.sh
idf.py -B build-usb -D SDKCONFIG=sdkconfig.usb \
    -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.usb" build
```

Official firmware is built, signed and published by DroneAware, and boards
accept only firmware signed by DroneAware. To run it, install it from the
installer page.

## Layout

| Path | What it is |
|---|---|
| `main/` | The firmware: capture, two-board link and updates, uplink, setup portal, status light, board table |
| `components/dns_server/` | Espressif's captive-portal DNS server example (Unlicense OR CC0-1.0), unmodified |
| `partitions.csv` | Two app slots for updates, plus the 4 KB `role` partition the installer writes |
| `host/` | Packaging, CI checks and bench tools |
| `.github/workflows/` | CI: checks and a test build on every pull request |
| `web/install/` | The browser installer page (Web Serial, esptool-js) |

Signing keys never go in this repository.

## Contributing

Bug reports and pull requests are welcome, especially support for more
boards. Contributions are accepted under the terms in [LICENSE](LICENSE).

Please report security problems privately, not as public issues, through
[DroneAware's private vulnerability reporting](https://github.com/fduflyer/DroneAware-Node-Releases/security/advisories/new),
or email support@droneaware.io.

## License

Source-available under the [DroneAware ESP32-C5 Feeder Node Software
License](LICENSE): you may build, use and modify it for your own DroneAware
feeder nodes. It is not open source in the OSI sense; commercial use needs a
separate license from DroneAware, LLC. Third-party components keep their own
licenses, listed in LICENSE.
