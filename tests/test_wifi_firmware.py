"""Check the real Intel firmware parser with malformed and unaligned files."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class WifiFirmwareTests(unittest.TestCase):
    def test_parser_bounds_and_models(self):
        with tempfile.TemporaryDirectory(prefix="xj380-wifi-fw-") as temporary:
            binary = Path(temporary) / "firmware"
            subprocess.run([os.environ.get("CXX", "clang++"), "-std=gnu++17", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                            str(ROOT / "tests/wifi_firmware_harness.cpp"),
                            str(ROOT / "kmod/wifi/firmware.cpp"), str(ROOT / "kmod/wifi/models.cpp"),
                            "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
