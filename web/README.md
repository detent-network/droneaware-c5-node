# Browser installer for the ESP32-C5 node

`install/` is a static site: copy the whole folder to any HTTPS host and
link to its `index.html`. Nothing runs on the server.

- **Make a release:** build (`idf.py -B build-usb ... build`), then
  `host/make_web.py`. It copies the four flash parts into
  `install/firmware/<version>/` and rewrites `install/firmware/manifest.json`,
  which is the only file the page reads to know what to install.
- **HTTPS is required.** Browsers only allow USB serial on secure pages
  (`https://`, or `http://localhost` for testing).
- **Same host for the page and the firmware.** The page fetches the firmware
  with `fetch()`; from another host that needs CORS headers, which GitHub
  release downloads don't send.
- **Caching:** serve `firmware/manifest.json` and `firmware/ota.json` with
  `Cache-Control: no-cache` (the page also asks for the manifest uncached).
  Versioned firmware folders can be cached forever.
- **Board updates (0.9.3 on):** board A reads `firmware/ota.json` and then
  downloads the firmware file it names, from `https://droneaware.io/c5-beta/firmware/`
  and, if that doesn't answer, `https://detent.network/c5-beta/firmware/`. Serve
  the same `install/` folder on both. `ota.json` with `"enabled": false` keeps a
  release on the page without sending it to boards.
- **Signed packages only:** host the `-signed.tar.gz` that `host/sign_release.py`
  makes, after checking its `.sig`. The page refuses firmware that isn't signed
  with the release key, and boards refuse it over the internet and the link.
- **Types:** `.js` as `text/javascript` (it's an ES module), `.bin` as
  `application/octet-stream`, `.json` as `application/json`.
- **Not indexed:** the page has `<meta name="robots" content="noindex">`.
  Anyone with the link can still open it and download the firmware.

`install/vendor/esptool-js-0.7.0.js` is Espressif's esptool-js 0.7.0
`bundle.js` from npm, unmodified (Apache-2.0, license alongside). npm sha512
integrity: `9wHuW/s9t4Vs6HKcr3pra3gbRVWwaN0eabMWodWH4KEJHEYZxgmWwZ3s0F4xcWVCZOc/L98bGZ4uWoZvR8KBKA==`.

Local test: `cd install && python3 -m http.server 8765 --bind 127.0.0.1`,
then open `http://localhost:8765` in Chrome or Edge on the same machine (or
forward the port, for example from VS Code's Ports panel).
