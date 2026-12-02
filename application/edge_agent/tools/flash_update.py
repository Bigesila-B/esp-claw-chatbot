#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Install an ESP-Claw update over USB after checking the installed partition table."""

import argparse
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


ENTRY = struct.Struct("<HBBII16sI")


def partitions(table):
    entries = {}
    for magic, kind, subtype, offset, size, raw_name, flags in ENTRY.iter_unpack(table):
        if magic != 0x50AA:
            break
        name = raw_name.rstrip(b"\0").decode("ascii")
        entries[name] = (kind, subtype, offset, size, flags)
    return entries


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True)
    parser.add_argument("--build-dir", type=Path, default=Path("build"))
    parser.add_argument("--app-slot", help="Installed active app slot, required on multi-slot layouts")
    parser.add_argument("--with-system", action="store_true", help="Also update the read-only system image")
    parser.add_argument("--check-only", action="store_true", help="Read and check the layout without writing")
    args = parser.parse_args()

    build = args.build_dir.resolve()
    manifest = json.loads((build / "flasher_args.json").read_text(encoding="utf-8"))
    params = manifest["extra_esptool_args"]
    table_path = manifest["partition-table"]
    expected = (build / table_path["file"]).read_bytes()
    entries = partitions(expected)
    app_names = [name for name, (kind, *_rest) in entries.items() if kind == 0]
    slot = args.app_slot or (app_names[0] if len(app_names) == 1 else None)
    if slot not in app_names:
        parser.error("Specify the active --app-slot. Available slots are " + ", ".join(app_names))

    images = []
    for partition, image in [(slot, "app")] + ([("system", "system")] if args.with_system else []):
        kind, subtype, offset, size, flags = entries[partition]
        filename = build / manifest[image]["file"]
        matches_type = kind == 0 if image == "app" else (kind, subtype) == (1, 0x81)
        if not matches_type or flags or not 0 < filename.stat().st_size <= size:
            parser.error(f"The {image} image cannot be written to partition {partition}")
        images.extend((hex(offset), str(filename)))

    esptool = [sys.executable, "-m", "esptool", "--chip", params["chip"], "--port", args.port]
    with tempfile.TemporaryDirectory(prefix="esp-claw-layout-") as temp:
        current = Path(temp) / "partition-table.bin"
        subprocess.run(
            esptool + ["--after", "hard_reset", "read_flash", table_path["offset"], str(len(expected)), str(current)],
            check=True,
        )
        if current.read_bytes() != expected:
            parser.error("Installed partition layout differs. Back up and migrate the device before updating.")

    print("Partition table matches. Update partitions:", slot, "system" if args.with_system else "", flush=True)
    if not args.check_only:
        subprocess.run(esptool + ["--baud", "460800", "write_flash"] + manifest["write_flash_args"] + images, check=True)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, KeyError, struct.error, subprocess.CalledProcessError) as error:
        sys.exit(f"Update failed: {error}")
