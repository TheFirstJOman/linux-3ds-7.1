#!/usr/bin/env python3
"""Synthetic tests for the AR6014 NWM extractor and firmware container."""

import importlib.util
import struct
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parents[1] / "extract_wifi.py"
SPEC = importlib.util.spec_from_file_location("extract_wifi", SCRIPT)
extract_wifi = importlib.util.module_from_spec(SPEC)
assert SPEC.loader is not None
SPEC.loader.exec_module(extract_wifi)


class ExtractWifiTests(unittest.TestCase):
    def make_nwm_code(self, include_database=True):
        code = bytearray(0x4000)
        pool = 0x2000

        def put(offset, value):
            struct.pack_into("<I", code, offset, value)

        def address(offset):
            return extract_wifi.RUNTIME_BASE + offset

        put(pool, extract_wifi.MAIN_DST)
        put(pool + 4, extract_wifi.POOL_MAGIC)
        put(pool + 8, address(0x1000))
        put(pool + 0x0C, address(0x1100))
        put(pool + 0x10, address(0x1100))
        put(pool + 0x14, address(0x1120))
        put(pool + 0x18, address(0x1200))
        put(pool + 0x1C, address(0x1220))
        if include_database:
            put(pool + 0x20, address(0x1300))
            put(pool + 0x24, address(0x1300 + extract_wifi.EXPECTED_SIZES["database"]))
            put(pool + 0x28, extract_wifi.DATABASE_DST)
        put(pool + 0x2C, address(0x1500))
        put(pool + 0x30, address(0x1500 + extract_wifi.EXPECTED_SIZES["stub_code"]))
        put(pool + 0x34, extract_wifi.STUB_CODE_DST)
        put(pool + 0x38, address(0x1900))
        put(pool + 0x3C, address(0x1900 + extract_wifi.EXPECTED_SIZES["stub_data"]))
        return bytes(code)

    def test_valid_nwm_pool_contains_required_dataset(self):
        pool, blocks = extract_wifi.find_nwm_blocks(self.make_nwm_code())
        self.assertEqual(pool, 0x2000)
        self.assertIn("database", blocks)
        self.assertEqual(blocks["database"][1] - blocks["database"][0], 488)

    def test_partial_nwm_pool_without_database_is_rejected(self):
        with self.assertRaises(extract_wifi.ExtractError):
            extract_wifi.find_nwm_blocks(self.make_nwm_code(include_database=False))

    def test_container_has_expected_magic_and_four_upload_steps(self):
        code = self.make_nwm_code()
        _, blocks = extract_wifi.find_nwm_blocks(code)
        container = extract_wifi.build_container(blocks, code)
        self.assertEqual(container[:8], b"AR6014FW")
        version, count = struct.unpack_from("<II", container, 8)
        self.assertEqual(version, 1)
        self.assertEqual(count, 4)
        self.assertEqual(len(container), 16 + count * 12 + sum(
            blocks[name][1] - blocks[name][0]
            for name in ("stub_data", "stub_code", "main_type1")
        ))


if __name__ == "__main__":
    unittest.main()
