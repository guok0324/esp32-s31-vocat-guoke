"""Package VoCat ESP32-S31 release binaries:
  1. vocat-s31-v<VER>-app.bin   (Standalone main app for ota_0 @ 0x70000 & wireless OTA)
  2. vocat-s31-v<VER>-full.bin  (Merged 0x0 single-file factory image for brand-new blank boards)
"""
from __future__ import annotations

import binascii
import hashlib
import json
import struct
import tempfile
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CHATBOT = ROOT / "brookesia-s31" / "examples" / "agent" / "chatbot"
LOADER = ROOT / "brookesia-s31" / "examples" / "agent" / "ota_loader"
OUT_DIR = ROOT / "release"


def app_partitions(table_path: Path) -> tuple[str, str]:
    addresses: dict[int, int] = {}
    for magic, kind, subtype, offset, *_ in struct.iter_unpack("<HBBII16sI", table_path.read_bytes()):
        if magic in (0xEBEB, 0xFFFF):
            break
        if magic != 0x50AA:
            raise SystemExit("Invalid partition table entry")
        if kind == 0 and subtype in (0, 0x10):
            addresses[subtype] = offset
    layout = (addresses.get(0x10), addresses.get(0))
    if layout not in ((0x70000, 0xB70000), (0x70000, 0xC30000)):
        raise SystemExit("Unsupported VoCat application layout")
    app, recovery = layout
    return hex(app), hex(recovery)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while chunk := f.read(256 * 1024):
            h.update(chunk)
    return h.hexdigest()


def main() -> None:
    py = sys.executable
    bdir = CHATBOT / "build"
    ldir = LOADER / "build"
    partition_table = bdir / "partition_table" / "partition-table.bin"
    app_offset, recovery_offset = app_partitions(partition_table)

    segments: list[tuple[str, Path]] = [
        ("0x2000", bdir / "bootloader" / "bootloader.bin"),
        ("0x8000", partition_table),
        ("0x10000", bdir / "ota_data_initial.bin"),
        ("0x12000", bdir / "srmodels" / "srmodels.bin"),
        (app_offset, bdir / "example_agent_chatbot.bin"),
        (recovery_offset, ldir / "vocat_ota_loader.bin"),
        ("0xcb0000", bdir / "littlefs_data.bin"),
        ("0xd2d000", bdir / "anim_icon.bin"),
    ]
    for off, p in segments:
        if not p.is_file():
            raise SystemExit(f"Missing required build artifact for {off}: {p}")

    ver = json.loads((bdir / "project_description.json").read_text(encoding="utf-8"))["project_version"]
    app = bdir / "example_agent_chatbot.bin"
    with app.open("rb") as image:
        header = image.read(80)
    if (len(header) < 80 or header[0] != 0xE9 or struct.unpack_from("<I", header, 32)[0] != 0xABCD5432
            or header[48:80].split(b"\0", 1)[0].decode("ascii") != ver):
        raise SystemExit("App descriptor does not match configured project version")
    if (len(sys.argv) > 1 and sys.argv[1].lstrip("vV") != ver) or not ver or any(
        c not in "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ.-_" for c in ver
    ):
        raise SystemExit("Release version mismatch")
    for index, (offset, image) in enumerate(segments):
        end = int(segments[index + 1][0], 16) if index + 1 < len(segments) else 16 * 1024 * 1024
        if not 0 < image.stat().st_size <= end - int(offset, 16):
            raise SystemExit(f"Invalid segment size: {image}")
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=OUT_DIR) as temp:
        stage = Path(temp)
        app_dst = stage / f"vocat-s31-v{ver}-app.bin"
        shutil.copy2(bdir / "example_agent_chatbot.bin", app_dst)

        # Match the ESP-IDF otadata record for ota_0 with rollback disabled.
        # A fresh install can boot the app directly, without an intermediate Recovery reset.
        stock_ota_data = bdir / "ota_data_initial.bin"
        ota_data = stage / "ota_data_ota0.bin"
        ota_seq = struct.pack("<I", 1)
        ota_crc = binascii.crc32(ota_seq, 0xFFFFFFFF)
        entry = struct.pack("<I20sII", 1, b"\xff" * 20, 0xFFFFFFFF, ota_crc)
        ota_data.write_bytes(entry.ljust(stock_ota_data.stat().st_size, b"\xff"))
        segments = [(offset, ota_data if image == stock_ota_data else image) for offset, image in segments]

        full_dst = stage / f"vocat-s31-v{ver}-full.bin"
        cmd = [
            py, "-m", "esptool",
            "--chip", "esp32s31",
            "merge-bin",
            "-o", str(full_dst),
            "--flash-mode", "dio",
            "--flash-freq", "80m",
            "--flash-size", "16MB",
        ]
        for off, p in segments:
            cmd.extend([off, str(p)])

        subprocess.run(cmd, check=True)

        with full_dst.open("rb") as merged:
            for offset, image in segments:
                merged.seek(int(offset, 16))
                data = image.read_bytes()
                if data != merged.read(len(data)):
                    raise SystemExit(f"Merged segment mismatch: {image}")
        artifacts = (app_dst, full_dst)
        published = []
        try:
            for artifact in artifacts:
                dest = OUT_DIR / artifact.name
                backup = stage / (artifact.name + ".old")
                if dest.exists():
                    dest.replace(backup)
                published.append((dest, backup))
                artifact.replace(dest)
        except BaseException:
            for dest, backup in reversed(published):
                if backup.exists():
                    backup.replace(dest)
                else:
                    dest.unlink(missing_ok=True)
            raise

    print("\n=== RELEASE ARTIFACTS ===")
    for p in (OUT_DIR / app_dst.name, OUT_DIR / full_dst.name):
        print(f"  {p.name:32s}  {p.stat().st_size:>10,d} B   sha256={sha256_file(p)}")


if __name__ == "__main__":
    main()
