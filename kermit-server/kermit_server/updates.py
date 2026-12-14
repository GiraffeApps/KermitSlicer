"""Slicer updates: the installers kermit-server hands out and the command that publishes them.

Each platform has a folder under the updates directory holding one installer and a manifest.json
that names it:

    <updates_dir>/windows-x64/manifest.json
    <updates_dir>/windows-x64/KermitSlicer_Windows_Installer_V2.6.1_x64.exe

The slicer asks GET /api/updates/<platform> for the manifest, downloads the installer from the URL
in it and checks its SHA-256 before running it. Publishing writes the installer first and replaces
the manifest last, so a client never sees a manifest whose file is missing or half copied.

Publish from the server's shell:

    python -m kermit_server.updates publish --platform windows-x64 --version 2.6.1 Installer.exe
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import sys
import tempfile
from datetime import datetime, timezone

PLATFORMS = ("windows-x64", "windows-arm64", "macos-arm64", "macos-x64", "linux-x64")
MANIFEST = "manifest.json"
_VERSION_RE = re.compile(r"^\d+\.\d+(\.\d+)?(-[0-9A-Za-z.]+)?$")
_FILE_RE = re.compile(r"^[0-9A-Za-z][0-9A-Za-z._+-]{0,199}$")


def valid_version(version: str) -> bool:
    return bool(_VERSION_RE.match(version))


def valid_file_name(name: str) -> bool:
    return bool(_FILE_RE.match(name)) and ".." not in name


def manifest(updates_dir: str, platform: str) -> dict | None:
    """The published manifest for a platform, or None when there is none or it is unreadable."""
    if platform not in PLATFORMS:
        return None
    try:
        with open(os.path.join(updates_dir, platform, MANIFEST), encoding="utf-8") as f:
            data = json.load(f)
    except (OSError, ValueError):
        return None
    if not isinstance(data, dict) or not valid_version(str(data.get("version", ""))) \
            or not valid_file_name(str(data.get("file", ""))) \
            or not re.fullmatch(r"[0-9a-f]{64}", str(data.get("sha256", ""))):
        return None
    if not os.path.isfile(os.path.join(updates_dir, platform, data["file"])):
        return None
    return data


def installer_path(updates_dir: str, platform: str, file_name: str) -> str | None:
    """The path of the published installer when file_name is the one the manifest names, else None."""
    data = manifest(updates_dir, platform)
    if data is None or data["file"] != file_name:
        return None
    return os.path.join(updates_dir, platform, file_name)


def _sha256(path: str) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def publish(updates_dir: str, platform: str, version: str, installer: str, notes: str = "") -> dict:
    """Copies an installer into the updates directory and makes it the current release for platform."""
    if platform not in PLATFORMS:
        raise ValueError(f"unknown platform '{platform}' (one of {', '.join(PLATFORMS)})")
    if not valid_version(version):
        raise ValueError(f"'{version}' is not a version such as 2.6.1")
    file_name = os.path.basename(installer)
    if not valid_file_name(file_name):
        raise ValueError(f"'{file_name}' is not a usable file name (letters, digits, '.', '_', '+', '-')")
    folder = os.path.join(updates_dir, platform)
    os.makedirs(folder, exist_ok=True)
    previous = manifest(updates_dir, platform)

    dest = os.path.join(folder, file_name)
    if os.path.abspath(installer) != os.path.abspath(dest):
        fd, tmp = tempfile.mkstemp(dir=folder, prefix=".upload-")
        os.close(fd)
        try:
            shutil.copyfile(installer, tmp)
            os.replace(tmp, dest)
        except BaseException:
            os.unlink(tmp)
            raise
    data = {"version": version, "file": file_name, "sha256": _sha256(dest), "size": os.path.getsize(dest),
            "notes": notes, "published": datetime.now(timezone.utc).isoformat(timespec="seconds")}
    fd, tmp = tempfile.mkstemp(dir=folder, prefix=".manifest-")
    with os.fdopen(fd, "w", encoding="utf-8") as f:
        json.dump(data, f, indent=2)
    os.replace(tmp, os.path.join(folder, MANIFEST))

    # Keep only the installer the manifest names, once the manifest no longer points at the old one.
    if previous and previous["file"] != file_name:
        try:
            os.unlink(os.path.join(folder, previous["file"]))
        except OSError:
            pass
    return data


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="python -m kermit_server.updates",
                                     description="Publish a KermitSlicer installer for clients to update to.")
    sub = parser.add_subparsers(dest="command", required=True)
    pub = sub.add_parser("publish", help="make an installer the current release for a platform")
    pub.add_argument("--platform", required=True, choices=PLATFORMS)
    pub.add_argument("--version", required=True, help="the version the installer installs, such as 2.6.1")
    pub.add_argument("--notes", default="", help="release notes shown to users")
    pub.add_argument("--dir", default=os.environ.get("KERMIT_UPDATES_DIR", "./data/updates"),
                     help="updates directory (default: $KERMIT_UPDATES_DIR or ./data/updates)")
    pub.add_argument("installer")
    show = sub.add_parser("show", help="print the current release of every platform")
    show.add_argument("--dir", default=os.environ.get("KERMIT_UPDATES_DIR", "./data/updates"))
    args = parser.parse_args(argv)

    if args.command == "publish":
        try:
            data = publish(args.dir, args.platform, args.version, args.installer, args.notes)
        except (ValueError, OSError) as e:
            print(f"error: {e}", file=sys.stderr)
            return 1
        print(json.dumps(data, indent=2))
    else:
        for platform in PLATFORMS:
            data = manifest(args.dir, platform)
            print(f"{platform}: {data['version'] + ' ' + data['file'] if data else '-'}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
