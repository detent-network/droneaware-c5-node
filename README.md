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

Official releases are signed, and the firmware checks every update against
the key that signed it. **An unsigned build doesn't start at all**: ESP-IDF
stops it at boot, because it could never verify an update. So sign your build
with a key of your own before flashing it. Make the key once, and keep it
outside this repository:

```
python -m espsecure generate-signing-key --version 2 --scheme rsa3072 ~/c5-my-dev-key.pem
```

Then, after each build, sign it and flash it (keeps the board's Wi-Fi,
enrollment and role):

```
python -m espsecure sign-data --version 2 --keyfile ~/c5-my-dev-key.pem \
    --output build-usb/c5node-signed.bin build-usb/c5node.bin
python -m esptool --chip esp32c5 -p /dev/ttyACM0 write-flash \
    0x2000 build-usb/bootloader/bootloader.bin 0x8000 build-usb/partition_table/partition-table.bin \
    0xf000 build-usb/ota_data_initial.bin 0x20000 build-usb/c5node-signed.bin
```

(`idf.py flash` writes the unsigned image, which then won't start.)

A board accepts updates over the internet or from its partner board only
when they are signed with the same key as the firmware it runs. So a board
running your build won't take official updates, and an official board won't
take yours: flash both boards of a pair yourself, and reinstall both from the
installer page to go back to official releases.

## Release (maintainers)

Every pull request is checked by CI: no private keys in the files or the
history, the host tools compile, the firmware builds with ESP-IDF v6.0.3, and
the signed image will still fit an update slot.

1. Set `FW_VERSION` in `main/node.h` and merge it. The `c5node-0.` prefix
   makes the server show a TEST badge and skip health alerts; keep it until
   1.0.
2. Run the **Release** workflow (Actions → Release → Run workflow) with the
   version, e.g. `0.9.5`. It builds, checks that the version matches
   `main/node.h`, attests the files, and creates a **draft** release holding
   the unsigned package `c5-beta-install-c5node-<version>.tar.gz` and its
   SHA-256.
3. On the release machine, download that package, compare its SHA-256 with
   the draft's, and sign it with `host/sign_release.py`. The signing keys
   never go to GitHub.
4. Upload the `-signed.tar.gz` and its `.sig` to the draft and publish it.
   Send the same two files to the server.

A package rebuilt for any reason always gets a new name (`-r2`, `-r3`, ...),
never the name of one already sent. To build a package locally instead, run
`host/make_web.py` after a build, then
`cd web && tar czf c5-beta-install-<version>.tar.gz install`.

Hosting notes for the install page are in `web/README.md`.

## Layout

| Path | What it is |
|---|---|
| `main/` | The firmware: capture, two-board link and updates, uplink, setup portal, status light, board table |
| `components/dns_server/` | Espressif's captive-portal DNS server example (Unlicense OR CC0-1.0), unmodified |
| `partitions.csv` | Two app slots for updates, plus the 4 KB `role` partition the installer writes |
| `host/` | Packaging, signing and CI checks (`make_web.py`, `sign_release.py`, `check_release.py`) and bench tools |
| `.github/workflows/` | CI: checks on every pull request, and the Release workflow |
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
