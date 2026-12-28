"""Verify the native 8260 bootstrap against independent DMA/register traces."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class WifiBoot8260Tests(unittest.TestCase):
    def test_download_receive_and_failure_ownership(self):
        with tempfile.TemporaryDirectory(prefix="xj380-wifi-8260-") as temporary:
            binary = Path(temporary) / "boot8260"
            subprocess.run([os.environ.get("CXX", "clang++"), "-std=gnu++17", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                            str(ROOT / "tests/wifi_boot8260_harness.cpp"), str(ROOT / "kmod/wifi/boot8260.cpp"),
                            str(ROOT / "kmod/wifi/mvm8260.cpp"), str(ROOT / "kmod/wifi/firmware.cpp"),
                            str(ROOT / "kmod/wifi/scan8260.cpp"), str(ROOT / "kmod/wifi/station8260.cpp"),
                            str(ROOT / "kmod/wifi/pcie.cpp"), str(ROOT / "kmod/wifi/models.cpp"),
                            "-o", str(binary)], check=True)
            fixture = os.environ.get("XJ380_WIFI_TEST_8260_FIRMWARE")
            subprocess.run([str(binary), *([fixture] if fixture else [])], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
