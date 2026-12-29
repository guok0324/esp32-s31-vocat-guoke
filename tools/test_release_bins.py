"""Offline: python -B tools/test_release_bins.py. Never rebuilds or replaces archived firmware."""
import hashlib
import operator
import struct
import tempfile
import unittest
from functools import reduce
from pathlib import Path
from unittest.mock import patch

import build_release_bins as release


def image(project, version=b"4.3.9", marker=1):
    data = bytearray(32 + 256)
    data[:2] = b"\xe9\x01"
    data[12], data[23] = 32, 1
    struct.pack_into("<II", data, 28, 256, 0xABCD5432)
    data[48:48 + len(version)] = version
    data[80:80 + len(project)] = project
    data[176] = marker
    data += bytes(15) + bytes([reduce(operator.xor, data[32:], 0xEF)])
    return bytes(data) + hashlib.sha256(data).digest()


def table(expanded=True):
    factory = 0xC30000 if expanded else 0xB70000
    rows = [(1, 2, 0x9000, 0x6000, b"nvs"), (1, 1, 0xF000, 0x1000, b"phy_init"),
            (1, 0, 0x10000, 0x2000, b"otadata"), (1, 131, 0x12000, 0x5E000, b"model"),
            (0, 16, 0x70000, factory - 0x70000, b"ota_0"), (0, 0, factory, 0xCB0000 - factory, b"factory"),
            (1, 131, 0xCB0000, 0x7D000, b"littlefs_data"), (1, 131, 0xD2D000, 0x2D0000, b"anim_icon")]
    raw = b"".join(struct.pack("<HBBII16sI", 0x50AA, *r, 0) for r in rows)
    return (raw + b"\xeb\xeb" + b"\xff" * 14 + hashlib.md5(raw).digest()).ljust(0xC00, b"\xff")


def model_pack(payload=b"wake-model-v2"):
    return (struct.pack("<I32sI32sII", 1, b"wake", 1, b"wake.dat", 80, len(payload)) + payload)


def littlefs():
    header = b"\xf0\x0f\xff\xf7littlefs\x2f\xe0\x00\x10" + struct.pack("<III", 0x00020001, 0x1000, 125)
    return struct.pack("<I", 1) + header


class ReleaseTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.app = self.root / "app.bin"
        self.full = self.root / "full.bin"
        self.raw = image(b"example_agent_chatbot")
        self.recovery = image(b"vocat_ota_loader", b"1.0.0")
        self.app.write_bytes(self.raw)
        self.segments = {0x2000: image(b"boot"), 0x8000: table(), 0x70000: self.raw,
                         0x10000: release.initial_ota_data(), 0x12000: model_pack(),
                         0xC30000: self.recovery, 0xCB0000: littlefs(), 0xD2D000: struct.pack("<III", 1, 0, 44) + bytes(44)}

    @staticmethod
    def merge(dest, segments):
        data = bytearray(b"\xff" * (0xD2D000 + 56))
        for addr, segment in segments.items():
            data[addr:addr + len(segment)] = segment
        dest.write_bytes(data)

    def test_pair_and_wrong_build_with_same_version(self):
        self.merge(self.full, self.segments)
        self.assertEqual(release.verify_pair(self.app, self.full), "4.3.9")
        self.app.write_bytes(image(b"example_agent_chatbot", marker=2))
        with self.assertRaisesRegex(ValueError, "standalone app"):
            release.verify_pair(self.app, self.full)

    def test_missing_recovery_like_435(self):
        del self.segments[0xC30000]
        self.merge(self.full, self.segments)
        with self.assertRaisesRegex(ValueError, "Recovery: invalid image header"):
            release.verify_pair(self.app, self.full)

    def test_full_boot_selection(self):
        original = self.segments[0x10000]
        for edit in (b"\xff" * 0x2000, original[:28] + bytes(4) + original[32:],
                     original[:0x1000] + original[:0x1000]):
            with self.subTest(edit=hashlib.sha256(edit).hexdigest()):
                self.segments[0x10000] = edit
                self.merge(self.full, self.segments)
                with self.assertRaisesRegex(ValueError, "OTA selection"):
                    release.verify_pair(self.app, self.full)

    def test_full_model_format(self):
        for edit in (b"", bytes(4), model_pack()[:72] + struct.pack("<II", 80, 0xFFFFFFFF),
                     model_pack()[:72] + struct.pack("<II", 4, 2) + b"xx",
                     model_pack() + b"\x00"):
            self.segments[0x12000] = edit
            self.merge(self.full, self.segments)
            with self.assertRaisesRegex(ValueError, "model pack"):
                release.verify_pair(self.app, self.full)
        self.segments[0x12000] = model_pack(b"a-different-model-content")
        self.merge(self.full, self.segments)
        self.assertEqual(release.verify_pair(self.app, self.full), "4.3.9")

    def test_full_littlefs_geometry(self):
        for edit in (b"", b"littlefs", littlefs()[:28] + struct.pack("<I", 124)):
            self.segments[0xCB0000] = edit
            self.merge(self.full, self.segments)
            with self.assertRaisesRegex(ValueError, "LittleFS"):
                release.verify_pair(self.app, self.full)
        self.segments[0xCB0000] = b"\xff" * 0x1000 + littlefs()
        self.merge(self.full, self.segments)
        self.assertEqual(release.verify_pair(self.app, self.full), "4.3.9")

    def test_loader_integrity(self):
        for raw in (self.recovery[:-1], self.recovery + b"\0", image(b"other_loader")):
            with self.assertRaisesRegex(ValueError, "Recovery"):
                release.check_image(raw, "Recovery", b"vocat_ota_loader")
        for i in (0, 12, 23, 31, 176, -1):
            bad = bytearray(self.recovery)
            bad[i] ^= 1
            with self.subTest(i=i), self.assertRaisesRegex(ValueError, "Recovery"):
                release.check_image(bad, "Recovery", b"vocat_ota_loader")

    def test_layout(self):
        self.assertEqual(release.recovery_offset(table(False), "4.3.1"), 0xB70000)
        for data, version in ((table(False), "4.3.9"), (table(), "4.3.1"),
                              (table()[:272] + bytes(16) + table()[288:], "4.3.9"),
                              (table()[:-1], "4.3.9")):
            with self.assertRaises(ValueError):
                release.recovery_offset(data, version)

    def test_staging_race_and_repeated_publish(self):
        b = self.root / "build"
        for name, offset in (("bootloader/bootloader.bin", 0x2000), ("partition_table/partition-table.bin", 0x8000),
                             ("example_agent_chatbot.bin", 0x70000), ("vocat_ota_loader.bin", 0xC30000),
                             ("srmodels/srmodels.bin", 0x12000), ("littlefs_data.bin", 0xCB0000),
                             ("anim_icon.bin", 0xD2D000)):
            file = b / name
            file.parent.mkdir(parents=True, exist_ok=True)
            file.write_bytes(self.segments.get(offset, bytes(8)))
        (b / "project_description.json").write_text('{"project_version":"4.3.9"}')
        (b / "ota_data_initial.bin").write_bytes(bytes(0x2000))
        out = self.root / "release"

        def merge_only(cmd, check):
            (b / "example_agent_chatbot.bin").write_bytes(image(b"example_agent_chatbot", marker=3))
            entries = cmd[cmd.index("16MB") + 1:]
            parts = {int(a, 16): Path(p).read_bytes() for a, p in zip(entries[::2], entries[1::2])}
            self.merge(Path(cmd[cmd.index("-o") + 1]), parts)

        with patch.multiple(release, CHATBOT=self.root, LOADER=self.root, OUT_DIR=out), \
                patch.object(release.subprocess, "run", merge_only):
            app, full = release.build_pair("4.3.9")
            self.assertEqual(app.read_bytes(), self.raw)
            self.assertEqual(release.verify_pair(app, full), "4.3.9")
            with self.assertRaisesRegex(ValueError, "already exists"):
                release.build_pair("4.3.9")
            self.assertEqual(app.read_bytes(), self.raw)
            (b / "example_agent_chatbot.bin").write_bytes(self.raw)
            self.assertEqual(release.build_pair("4.3.9"), (app, full))
            (b / "vocat_ota_loader.bin").write_bytes(bytes(0x80001))
            with self.assertRaisesRegex(ValueError, "Invalid segment size"):
                release.build_pair("4.3.9")

    def test_actual_435_negative_when_present(self):
        pair = [release.OUT_DIR / f"vocat-s31-v4.3.5-{kind}.bin" for kind in ("app", "full")]
        if not all(p.is_file() for p in pair):
            self.skipTest("No historical 4.3.5 pair")
        if pair[1].read_bytes()[0xC30000:0xCB0000] != b"\xff" * 0x80000:
            self.skipTest("Archive is not the historical missing-Recovery fixture")
        with self.assertRaisesRegex(ValueError, "Recovery: invalid image header"):
            release.verify_pair(*pair)


if __name__ == "__main__":
    unittest.main()
