"""Build VoCat S31 packages or verify an existing pair offline.

    python tools/build_release_bins.py [version]
    python tools/build_release_bins.py --verify release/NAME-app.bin release/NAME-full.bin
"""
from __future__ import annotations

import argparse
import binascii
import hashlib
import json
import operator
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from functools import reduce
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CHATBOT = ROOT / "brookesia-s31" / "examples" / "agent" / "chatbot"
LOADER = ROOT / "brookesia-s31" / "examples" / "agent" / "ota_loader"
OUT_DIR = ROOT / "release"
OTADATA = 0x10000
MODEL = 0x12000
APP = 0x70000
DATA = 0xCB0000
ANIM = 0xD2D000
FLASH = 0x1000000
# Same eight partition records plus IDF MD5 record as the S31 Web Serial verifier.
RECOVERY_BY_TABLE = {
    "4ea7a4023c8ffd1fb442724a4afe65cca98c69afc9fd8a6054680dd0aa25b630": 0xB70000,
    "efc2bc5581a44060f6b4a11b1ac78d7d4d6c723e183578c73eaae0749b4479ad": 0xC30000,
}


def require(ok: bool, message: str) -> None:
    if not ok:
        raise ValueError(message)


def recovery_offset(table: bytes, version: str) -> int:
    match = re.fullmatch(r"([0-9]+)\.([0-9]+)\.([0-9]+)(?:[-.][a-zA-Z0-9._-]+)?", version)
    require(bool(match), "Invalid release version")
    addr = RECOVERY_BY_TABLE.get(hashlib.sha256(table[:288]).hexdigest())
    require(addr is not None and len(table) == 0xC00 and table[288:] == b"\xff" * (0xC00 - 288),
            "Unknown or damaged S31 partition table")
    require((tuple(map(int, match.groups())) > (4, 3, 1)) == (addr == 0xC30000),
            "Version does not match partition layout")
    return addr


def check_image(image: bytes, kind: str, project: bytes = b"", *, padded: bool = False) -> None:
    """Check the S31 header, segment boundaries, XOR, optional slot padding and appended SHA."""
    require(len(image) >= 32 and image[0] == 0xE9 and 1 <= image[1] <= 16
            and image[12:14] == b"\x20\x00" and image[23] == 1, f"{kind}: invalid image header")
    pos, checksum = 24, 0xEF
    for index in range(image[1]):
        require(pos + 8 <= len(image), f"{kind}: truncated segment header")
        size = struct.unpack_from("<I", image, pos + 4)[0]
        pos += 8
        require(size > 0 and size % 4 == 0 and pos + size <= len(image), f"{kind}: invalid segment")
        if not index and project:
            require(size >= 256 and image[pos:pos + 4] == b"\x32\x54\xcd\xab"
                    and image[pos + 48:pos + 80].split(b"\0", 1)[0] == project,
                    f"{kind}: wrong project or descriptor")
        checksum = reduce(operator.xor, memoryview(image)[pos:pos + size], checksum)
        pos += size
    digest_at = (pos + 16) & ~15
    end = digest_at + 32
    require(end <= len(image) and not any(image[pos:digest_at - 1])
            and image[digest_at - 1] == checksum, f"{kind}: truncated or bad checksum")
    require(hashlib.sha256(image[:digest_at]).digest() == image[digest_at:end], f"{kind}: SHA-256 mismatch")
    require(end == len(image) or (padded and image[end:] == b"\xff" * (len(image) - end)),
            f"{kind}: unexpected trailing bytes")


def initial_ota_data() -> bytes:
    """One valid selection entry for ota_0. The redundant sector starts erased."""
    crc = binascii.crc32(struct.pack("<I", 1), 0xFFFFFFFF)
    entry = struct.pack("<I20sII", 1, b"\xff" * 20, 0xFFFFFFFF, crc)
    return entry.ljust(MODEL - OTADATA, b"\xff")


def check_model_pack(image: bytes) -> None:
    # ESP-SR pack_model.py: 32-byte names, LE counts and offset/length pairs.
    # Check bounds and the erased tail without pinning model names or contents.
    size = len(image)
    pos = 4
    count, = struct.unpack_from("<I", image)
    require(0 < count <= (size - pos) // 76, "Invalid model pack count")
    files = []
    for _ in range(count):
        require(pos + 36 <= size and image[pos] not in (0, 255), "Invalid model pack header")
        count, = struct.unpack_from("<I", image, pos + 32)
        pos += 36
        require(0 < count <= (size - pos) // 40, "Invalid model pack file count")
        for _ in range(count):
            name = image[pos:pos + 32]
            require(name[0] not in (0, 255) and b"\0" in name, "Invalid model pack file name")
            files.append(struct.unpack_from("<II", image, pos + 32))
            pos += 40
    for offset, length in files:
        require(offset == pos and 0 < length <= size - pos, "Invalid model pack data range")
        pos += length
    require(image[pos:] == b"\xff" * (size - pos), "Invalid model pack padding")


def check_littlefs(image: bytes) -> None:
    # LittleFS v2 superblock metadata pair. This checks image type and geometry;
    # it does not replace comparing the full section with the frozen build input.
    block = 0x1000
    require(len(image) == ANIM - DATA, "Invalid LittleFS image size")
    for base in (0, block):
        if image[base + 4:base + 20] != b"\xf0\x0f\xff\xf7littlefs\x2f\xe0\x00\x10":
            continue
        revision, = struct.unpack_from("<I", image, base)
        version, block_size, block_count = struct.unpack_from("<III", image, base + 20)
        if revision != 0xFFFFFFFF and version >> 16 == 2 and block_size == block and block_count == len(image) // block:
            return
    raise ValueError("Invalid LittleFS superblock or geometry")


def verify_pair(app_path: Path, full_path: Path, version: str | None = None) -> str:
    require(0 < app_path.stat().st_size <= 0xBC0000 and ANIM + 12 <= full_path.stat().st_size <= FLASH,
            "Invalid app or full image size")
    app, full = app_path.read_bytes(), full_path.read_bytes()
    actual = app[48:80].split(b"\0", 1)[0].decode("ascii")
    require(version is None or actual == version, "App version mismatch")
    for path, kind in ((app_path, "app"), (full_path, "full")):
        if path.name.startswith("vocat-s31-v"):
            require(path.name == f"vocat-s31-v{actual}-{kind}.bin", "Release filename/version mismatch")
    recovery = recovery_offset(full[0x8000:0x8C00], actual)
    require(APP + len(app) <= recovery, "App exceeds ota_0")
    check_image(full[0x2000:0x8000], "Bootloader", padded=True)
    check_image(full[recovery:DATA], "Recovery", b"vocat_ota_loader", padded=True)
    check_image(app, "App", b"example_agent_chatbot")
    require(full[APP:APP + len(app)] == app and full[APP + len(app):recovery] == b"\xff" * (recovery - APP - len(app)),
            "Full image does not contain exactly the standalone app")
    require(full[OTADATA:MODEL] == initial_ota_data(), "Invalid OTA selection record for ota_0")
    check_model_pack(full[MODEL:APP])
    check_littlefs(full[DATA:ANIM])
    count, checksum, length = struct.unpack_from("<III", full, ANIM)
    end = ANIM + 12 + length
    require(0 < count * 44 <= length and end <= len(full) and full[end:] == b"\xff" * (len(full) - end)
            and sum(full[ANIM + 12:end]) & 0xFFFF == checksum, "Invalid animation pack")
    return actual


def publish_pair(app: Path, full: Path) -> tuple[Path, Path]:
    targets = OUT_DIR / app.name, OUT_DIR / full.name
    if any(path.exists() for path in targets):
        require(all(path.is_file() and path.read_bytes() == src.read_bytes()
                    for path, src in zip(targets, (app, full))),
                "Release already exists with different or incomplete contents; use a new version")
        return targets
    # Stage and release are on the same volume. Link creation never replaces a racing publisher.
    os.link(app, targets[0])
    try:
        os.link(full, targets[1])
    except BaseException:
        if targets[0].exists() and targets[0].samefile(app):
            targets[0].unlink()
        raise
    return targets


def build_pair(requested: str | None) -> tuple[Path, Path]:
    bdir = CHATBOT / "build"
    version = json.loads((bdir / "project_description.json").read_text(encoding="utf-8"))["project_version"]
    require(not requested or requested.lstrip("vV") == version, "Release version mismatch")
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=OUT_DIR) as temp:
        stage = Path(temp)
        table = stage / "partition-table.bin"
        shutil.copyfile(bdir / "partition_table" / table.name, table)
        recovery = recovery_offset(table.read_bytes(), version)
        app = stage / f"vocat-s31-v{version}-app.bin"
        full = stage / f"vocat-s31-v{version}-full.bin"
        segments = [
            (0x2000, bdir / "bootloader" / "bootloader.bin"),
            (0x8000, table),
            (OTADATA, bdir / "ota_data_initial.bin"),
            (MODEL, bdir / "srmodels" / "srmodels.bin"),
            (APP, bdir / "example_agent_chatbot.bin"),
            (recovery, LOADER / "build" / "vocat_ota_loader.bin"),
            (DATA, bdir / "littlefs_data.bin"),
            (ANIM, bdir / "anim_icon.bin"),
        ]
        # Merge only frozen files. Never reopen build outputs to compare against the result.
        for i, (offset, src) in enumerate(segments):
            dest = app if offset == APP else stage / src.name
            if dest != src:
                shutil.copyfile(src, dest)
            limit = segments[i + 1][0] if i + 1 < len(segments) else FLASH
            require(0 < dest.stat().st_size <= limit - offset, f"Invalid segment size: {src.name}")
            segments[i] = (offset, dest)
        check_image((stage / "vocat_ota_loader.bin").read_bytes(), "Recovery", b"vocat_ota_loader")
        # A fresh install boots ota_0 directly, with rollback disabled.
        ota_data = stage / "ota_data_initial.bin"
        require(ota_data.stat().st_size == 0x2000, "Wrong otadata size")
        ota_data.write_bytes(initial_ota_data())

        cmd = [sys.executable, "-m", "esptool", "--chip", "esp32s31", "merge-bin",
               "-o", str(full), "--flash-mode", "dio", "--flash-freq", "80m", "--flash-size", "16MB"]
        for offset, image in segments:
            cmd.extend([hex(offset), str(image)])
        subprocess.run(cmd, check=True)
        with full.open("rb") as merged:
            for offset, image in segments:
                merged.seek(offset)
                data = image.read_bytes()
                require(data == merged.read(len(data)), f"Merged segment mismatch: {image.name}")
        verify_pair(app, full, version)
        return publish_pair(app, full)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("version", nargs="?")
    parser.add_argument("--verify", type=Path, nargs=2, metavar=("APP", "FULL"), help="check only; never write files")
    args = parser.parse_args()
    if args.verify:
        artifacts = args.verify
        version = verify_pair(*artifacts, args.version)
        print(f"Verified S31 v{version}: paired app, bootloader, layout, recovery, OTA selection, model, LittleFS and animation pack")
    else:
        artifacts = build_pair(args.version)
    for p in artifacts:
        print(f"{p.name}: {p.stat().st_size:,} B sha256={hashlib.sha256(p.read_bytes()).hexdigest()}")


if __name__ == "__main__":
    try:
        main()
    except (ValueError, OSError) as exc:
        raise SystemExit(str(exc)) from exc
