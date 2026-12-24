#!/usr/bin/env python3
"""Collect the flashable binaries from an ESP-IDF build into a release folder.

Reads build/flash_args (written by `idf.py build`) so the flash offsets always match
the build, and writes to the output folder:
  bootloader.bin, partition-table.bin, swtv_ir.bin   the images, flattened
  flash_args                                         esptool args with flat file names
  swtv-firmware.json                                 manifest for the PC app

Usage: package_release.py <build_dir> <out_dir> <version>
"""
import json
import os
import shutil
import sys


def main() -> int:
    build_dir, out_dir, version = sys.argv[1:4]
    with open(os.path.join(build_dir, "flash_args"), encoding="utf-8") as f:
        lines = [line.split() for line in f if line.strip()]

    # First line holds the flash settings, e.g. --flash_mode dio --flash_freq 40m --flash_size 2MB
    settings = dict(zip(lines[0][0::2], lines[0][1::2]))
    os.makedirs(out_dir, exist_ok=True)

    parts = []
    for offset, rel_path in lines[1:]:
        name = os.path.basename(rel_path)
        shutil.copyfile(os.path.join(build_dir, rel_path), os.path.join(out_dir, name))
        parts.append({"offset": offset, "file": name,
                      "size": os.path.getsize(os.path.join(out_dir, name))})
    parts.sort(key=lambda p: int(p["offset"], 16))

    with open(os.path.join(out_dir, "flash_args"), "w", encoding="utf-8", newline="\n") as f:
        f.write(" ".join(lines[0]) + "\n")
        for p in parts:
            f.write(f'{p["offset"]} {p["file"]}\n')

    manifest = {
        "name": "swtv_ir",
        "version": version,
        "chip": "esp32",
        "flash_mode": settings.get("--flash_mode"),
        "flash_freq": settings.get("--flash_freq"),
        "flash_size": settings.get("--flash_size"),
        # Flash every part on a new board. For an update, the app part alone is enough,
        # and leaves NVS (saved TV brand) untouched either way.
        "parts": parts,
        "app_offset": next(p["offset"] for p in parts if p["file"] == "swtv_ir.bin"),
    }
    with open(os.path.join(out_dir, "swtv-firmware.json"), "w", encoding="utf-8", newline="\n") as f:
        json.dump(manifest, f, indent=2)
        f.write("\n")
    print(json.dumps(manifest, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
