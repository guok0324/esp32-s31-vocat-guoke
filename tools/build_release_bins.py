"""Package VoCat ESP32-S31 release binaries:
  1. vocat-s31-v<VER>-app.bin   (Standalone main app for ota_0 @ 0x70000 & wireless OTA)
  2. vocat-s31-v<VER>-full.bin  (Merged 0x0 single-file factory image for brand-new blank boards)
"""
from __future__ import annotations

import hashlib
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CHATBOT = ROOT / "brookesia-s31" / "examples" / "agent" / "chatbot"
LOADER = ROOT / "brookesia-s31" / "examples" / "agent" / "ota_loader"
OUT_DIR = ROOT / "release"


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while chunk := f.read(256 * 1024):
            h.update(chunk)
    return h.hexdigest()


def main() -> None:
    ver = sys.argv[1].lstrip("vV") if len(sys.argv) > 1 else "3.2.0"
    py = sys.executable
    bdir = CHATBOT / "build"
    ldir = LOADER / "build"

    segments: list[tuple[str, Path]] = [
        ("0x2000", bdir / "bootloader" / "bootloader.bin"),
        ("0x8000", bdir / "partition_table" / "partition-table.bin"),
        ("0x10000", bdir / "ota_data_initial.bin"),
        ("0x12000", bdir / "srmodels" / "srmodels.bin"),
        ("0x70000", bdir / "example_agent_chatbot.bin"),       # ota_0 (11 MB main Watch OS)
        ("0xb70000", ldir / "vocat_ota_loader.bin"),           # factory (1.25 MB Recovery OTA Loader)
        ("0xcb0000", bdir / "littlefs_data.bin"),
        ("0xd2d000", bdir / "anim_icon.bin"),
    ]
    for off, p in segments:
        if not p.is_file():
            raise SystemExit(f"Missing required build artifact for {off}: {p}")

    OUT_DIR.mkdir(parents=True, exist_ok=True)
    app_dst = OUT_DIR / f"vocat-s31-v{ver}-app.bin"
    shutil.copy2(bdir / "example_agent_chatbot.bin", app_dst)

    full_dst = OUT_DIR / f"vocat-s31-v{ver}-full.bin"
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

    print("\n=== RELEASE ARTIFACTS ===")
    for p in (app_dst, full_dst):
        print(f"  {p.name:32s}  {p.stat().st_size:>10,d} B   sha256={sha256_file(p)}")


if __name__ == "__main__":
    main()
