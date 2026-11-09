#!/usr/bin/env python3
"""Sign a c5node release on the release machine (Dan's Mac), where the keys live.

    python3 sign_release.py c5-beta-install-c5node-X.Y.Z.tar.gz

Takes the unsigned install package built on the build machine and writes,
next to it:

    c5-beta-install-c5node-X.Y.Z-signed.tar.gz       the package to host
    c5-beta-install-c5node-X.Y.Z-signed.tar.gz.sig   its signature, for the server

Two signatures, two keys (see "Keys" below):
  1. The firmware image itself, with the firmware key (Secure Boot V2,
     RSA-3072). Boards check this one: from 0.9.3 a board accepts an update
     over the link only when it is signed with the same key as the firmware it
     runs. The manifest's size and checksums are updated to the signed image.
  2. The finished tarball, with the release key (an SSH signature). The server
     checks this one before it deploys anything.

Nothing here ever prints, copies or uploads a private key.

Needs: Python 3.10 or newer (macOS's own python3 is 3.9: install one from
python.org or Homebrew), OpenSSH 8.1+ (macOS has it), and esptool 5.6.0 for
espsecure, in its own environment:

    python3 -m venv ~/.droneaware/venv
    ~/.droneaware/venv/bin/pip install esptool==5.6.0
    ~/.droneaware/venv/bin/python sign_release.py <package>

Keys (made once, never in a repository, a chat, an email or the build machine):

    ~/.droneaware/c5-firmware-signing.pem   firmware key. Losing it means every
                                            board, A and B, must be reinstalled
                                            by USB: back it up offline.
    ~/.droneaware/c5-release-signing        release key (SSH, Ed25519).
                                            Replaceable: make a new one and tell
                                            the server.
"""
import argparse
import hashlib
import io
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tarfile
import tempfile

HOME = pathlib.Path.home()
NAMESPACE = "droneaware-c5-release"


def key_digest_of(image: bytes):
    """SHA-256 of the public key in the image's first signature block: what boards trust."""
    if len(image) < 4096 or image[-4096] != 0xE7:
        return None
    blk = image[-4096:-4096 + 1216]
    return hashlib.sha256(blk[36:36 + 776]).hexdigest()


def safe_extract(t: tarfile.TarFile, dest: pathlib.Path):
    """Only plain files and folders, all inside dest."""
    if hasattr(tarfile, "data_filter"):
        t.extractall(dest, filter="data")
        return
    root = dest.resolve()
    for m in t.getmembers():
        target = (dest / m.name).resolve()
        if not (m.isfile() or m.isdir()) or not str(target).startswith(str(root) + os.sep):
            sys.exit(f"refusing package entry {m.name!r}")
    t.extractall(dest)


def run(cmd, **kw):
    r = subprocess.run(cmd, capture_output=True, text=True, **kw)
    if r.returncode:
        sys.exit(f"failed: {' '.join(map(str, cmd))}\n{r.stdout}{r.stderr}")
    return r.stdout


def main():
    if sys.version_info < (3, 10):
        sys.exit("needs Python 3.10 or newer (esptool 5.6.0 does); see the top of this file")
    ap = argparse.ArgumentParser(description="Sign a c5node install package.")
    ap.add_argument("package", type=pathlib.Path)
    ap.add_argument("--firmware-key", type=pathlib.Path, default=HOME / ".droneaware/c5-firmware-signing.pem")
    ap.add_argument("--release-key", type=pathlib.Path, default=HOME / ".droneaware/c5-release-signing")
    a = ap.parse_args()

    for k in (a.firmware_key, a.release_key):
        if not k.exists():
            sys.exit(f"missing key {k}")
        if k.stat().st_mode & 0o077:
            sys.exit(f"{k} can be read by other users: chmod 600 {k}")

    # 1. The package must be the one the build machine reported.
    pkg = a.package.read_bytes()
    print(f"package  {a.package.name}\nsha256   {hashlib.sha256(pkg).hexdigest()}")
    if input("Does this SHA-256 match the one the build machine gave you? [y/N] ").strip().lower() != "y":
        sys.exit("stopped: get the package again and compare")

    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        with tarfile.open(fileobj=io.BytesIO(pkg)) as t:
            safe_extract(t, tmp)
        fw = tmp / "install" / "firmware"
        man_path = fw / "manifest.json"
        man = json.loads(man_path.read_text())
        app = next(f for f in man["files"] if f["part"] == "app")
        app_path = fw / app["path"]
        unsigned = app_path.read_bytes()
        if hashlib.sha256(unsigned).hexdigest() != app["sha256"]:
            sys.exit("the firmware in the package doesn't match its manifest")
        if key_digest_of(unsigned):
            sys.exit("the firmware is already signed (the bench test key?): package the unsigned build")

        # 2. Sign the firmware and check it against the key's own public half.
        signed_path = tmp / "signed.bin"
        esp = [sys.executable, "-m", "espsecure"]
        run(esp + ["sign-data", "--version", "2", "--keyfile", str(a.firmware_key),
                   "--output", str(signed_path), str(app_path)])
        out = run(esp + ["verify-signature", "--version", "2", "--keyfile", str(a.firmware_key), str(signed_path)])
        if "verification successful" not in out:
            sys.exit(f"the signed firmware didn't verify:\n{out}")
        run(esp + ["digest-sbv2-public-key", "--keyfile", str(a.firmware_key), "--output", str(tmp / "digest.bin")])
        key_digest = (tmp / "digest.bin").read_bytes().hex()
        signed = signed_path.read_bytes()
        if key_digest_of(signed) != key_digest:
            sys.exit("the signature block doesn't carry this key; not releasing")
        shutil.move(signed_path, app_path)
        (tmp / "digest.bin").unlink()

        # 3. The page installs exactly what the manifest says.
        app.update(size=len(signed), sha256=hashlib.sha256(signed).hexdigest(), md5=hashlib.md5(signed).hexdigest())
        man["signature"] = {"scheme": "secure-boot-v2-rsa3072", "key_digest": key_digest}
        man_path.write_text(json.dumps(man, indent=2) + "\n")

        # What boards read to update themselves over the internet.
        push = input("Send this release to boards over the internet too? "
                     "(No: only USB installs from the page get it) [Y/n] ").strip().lower() != "n"
        ota = {"version": man["version"], "build": man["build"], "path": app["path"], "size": app["size"],
               "sha256": app["sha256"], "key_digest": key_digest, "enabled": push}
        (fw / "ota.json").write_text(json.dumps(ota, indent=2) + "\n")

        # 4. Repackage under a new name, then sign the tarball for the server.
        name = a.package.name.removesuffix(".tar.gz") + "-signed.tar.gz"
        out_pkg = a.package.with_name(name)
        if out_pkg.exists():
            sys.exit(f"{out_pkg} already exists; a changed package always gets a new name")
        with tarfile.open(out_pkg, "w:gz") as t:
            t.add(tmp / "install", arcname="install")

    sig = out_pkg.with_name(out_pkg.name + ".sig")
    if sig.exists():
        sig.unlink()
    run(["ssh-keygen", "-Y", "sign", "-f", str(a.release_key), "-n", NAMESPACE, str(out_pkg)])
    print(f"\nfirmware {man['version']} signed, key digest {key_digest}")
    print("boards   " + ("update to it over the internet" if push else "NOT sent over the internet: page installs only"))
    print(f"package  {out_pkg.name}\nsha256   {hashlib.sha256(out_pkg.read_bytes()).hexdigest()}")
    print(f"sig      {sig.name}\n\nSend both files to the server.")


if __name__ == "__main__":
    main()
