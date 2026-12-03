#!/usr/bin/env python3
"""Validate and package raw ESP32-C3 app images from a split-layout build."""

import argparse
import hashlib
import io
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys

from esptool.bin_image import LoadFirmwareImage

ROOT = Path(__file__).resolve().parents[1]
TABLE = Path("partition_table/partition-table.bin")
TABLE_OFFSET = 0x8000
PARTITION_ENTRY = struct.Struct("<HBBII16sI")
APP_DESCRIPTOR_MAGIC = 0xABCD5432
FLASH_SIZE = 8 * 1024 * 1024
APPLICATION = ("application", "ai_passport_stage", "factory", 0x10000, 0x1B0000, 0x00)
RECOVERY = ("recovery", "ai_passport_rec_stage", "recovery", 0x6C0000, 0x140000, 0x20)


def require(condition, message):
    if not condition:
        raise ValueError(message)


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def load_layout(path):
    # Use the SDK validator for partition checksums, alignment and overlap.
    validator = Path(os.environ["IDF_PATH"]) / "components/partition_table/gen_esp32part.py"
    subprocess.run(
        [sys.executable, str(validator), "--flash-size", "8MB", str(path)],
        check=True,
        stdout=subprocess.DEVNULL,
    )
    table = path.read_bytes()
    require(len(table) == 0xC00, "Unexpected partition table length")
    partitions = {}
    for magic, kind, subtype, offset, size, label, flags in PARTITION_ENTRY.iter_unpack(table):
        if magic != 0x50AA:
            break
        partitions[label.rstrip(b"\0").decode("ascii")] = (kind, subtype, offset, size, flags)
    return table, partitions


def metadata(build, spec, layout, local_table, source):
    role, project, partition, offset, capacity, subtype = spec
    require(layout.get(partition) == (0, subtype, offset, capacity, 0),
            f"{role}: unexpected target partition in the shared flash layout")
    flash = json.loads((build / "flasher_args.json").read_text())
    require(flash["extra_esptool_args"]["chip"] == "esp32c3"
            and flash["flash_settings"]["flash_size"] == "8MB"
            and int(flash["partition-table"]["offset"], 0) == TABLE_OFFSET
            and int(flash["app"]["offset"], 0) == offset
            and flash["app"]["file"] == f"{project}.bin",
            f"{role}: build flash parameters do not match the supported layout")

    image_bytes = (build / f"{project}.bin").read_bytes()
    require(0 < len(image_bytes) <= capacity, f"{role}: image exceeds its partition")
    image = LoadFirmwareImage("esp32c3", io.BytesIO(image_bytes))
    require(image.chip_id == 5
            and image.checksum == image.calculate_checksum()
            and image.append_digest
            and image.stored_digest == image.calc_digest,
            f"{role}: invalid ESP32-C3 image checksum or digest")
    require(struct.unpack_from("<I", image_bytes, 32)[0] == APP_DESCRIPTOR_MAGIC,
            f"{role}: missing ESP-IDF application descriptor")
    version = image_bytes[48:80].split(b"\0", 1)[0].decode("ascii")
    project_name = image_bytes[80:112].split(b"\0", 1)[0].decode("ascii")
    require(re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+", version) and project_name == project,
            f"{role}: unexpected version or project name in the application descriptor")

    return image_bytes, {
        "schema_version": 1,
        "source_commit": source,
        "target": "esp32c3",
        "flash_bytes": FLASH_SIZE,
        "device_partition_table": {
            "offset": f"0x{TABLE_OFFSET:x}",
            "bytes": len(local_table),
            "sha256": sha256(local_table),
        },
        "image": {
            "file": f"{role}.bin",
            "project": project_name,
            "version": version,
            "offset": f"0x{offset:x}",
            "partition_bytes": capacity,
            "bytes": len(image_bytes),
            "sha256": sha256(image_bytes),
            "elf_sha256": image_bytes[176:208].hex(),
        },
    }


def copy_licenses(destination, build, role):
    idf = Path(os.environ["IDF_PATH"]).resolve()
    sdk_components = idf / "components"
    licenses = [
        (ROOT / "LICENSE", "LICENSE"),
        (ROOT / "THIRD-PARTY.md", "THIRD-PARTY.md"),
        (idf / "LICENSE", "esp-idf/LICENSE"),
    ]
    local = {
        "application": (
            "firmware/LICENSE.upstream",
            "firmware/components/opus/src/COPYING",
            "firmware/components/ap_ui/LICENSE.confetti",
            "firmware/components/ap_ui/fonts/NOTICE.txt",
            "firmware/components/ap_ui/fonts/OFL.txt",
        ),
        "recovery": ("recovery/LICENSE.upstream", "recovery/ports/LICENSE.mbedtls"),
    }
    licenses.extend((ROOT / name, name) for name in local[role])
    description = json.loads((build / "project_description.json").read_text())
    managed = ROOT / "firmware/managed_components"
    for entry in description["build_component_paths"]:
        if not entry:
            continue
        component = Path(entry).resolve()
        if component.is_relative_to(sdk_components):
            base, prefix = idf, "esp-idf/"
        elif component.is_relative_to(managed):
            base, prefix = ROOT, ""
        else:
            continue
        for path in component.rglob("*"):
            if path.is_file() and re.fullmatch(
                r"(?:licen[cs]e|copying|notice)(?:[. -].*)?", path.name, re.I
            ):
                licenses.append((path, prefix + path.relative_to(base).as_posix()))
    for source, name in licenses:
        target = destination / name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, target)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--application", type=Path, required=True)
    parser.add_argument("--recovery", type=Path, required=True)
    parser.add_argument("--source", required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    require(re.fullmatch(r"[0-9a-f]{40}", args.source), "Expected a full Git commit SHA")

    table, partitions = load_layout(args.application / TABLE)
    _, link_partitions = load_layout(args.recovery / TABLE)
    require(set(link_partitions) == {"netcfg", "recovery"}
            and link_partitions["recovery"] == (0, 0, RECOVERY[3], RECOVERY[4], 0)
            and link_partitions["netcfg"] == partitions.get("netcfg"),
            "Unexpected Recovery link-only partition table")

    packages = [
        (spec[0], *metadata(build, spec, partitions, table, args.source))
        for build, spec in ((args.application, APPLICATION), (args.recovery, RECOVERY))
    ]
    args.output.mkdir(parents=True)
    flashing = (ROOT / "FLASHING.md").read_bytes()
    for role, data, manifest in packages:
        path = args.output / role
        path.mkdir()
        filename = manifest["image"]["file"]
        (path / filename).write_bytes(data)
        (path / "manifest.json").write_text(
            json.dumps(manifest, indent=2) + "\n", encoding="utf-8"
        )
        (path / "SHA256SUMS").write_text(f"{sha256(data)}  {filename}\n", encoding="ascii")
        (path / "FLASHING.md").write_bytes(flashing)
        build = args.application if role == "application" else args.recovery
        copy_licenses(path / "licenses", build, role)
        image = manifest["image"]
        print(f"{role} {image['version']} {image['offset']} {image['bytes']} bytes {image['sha256']}")


if __name__ == "__main__":
    main()
