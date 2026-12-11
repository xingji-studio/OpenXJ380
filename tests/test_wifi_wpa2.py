# SPDX-License-Identifier: Apache-2.0
"""Exercise the module's crypto configuration against independent WPA2 vectors."""
import os
from pathlib import Path
import runpy
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class WifiWpa2Tests(unittest.TestCase):
    def test_interoperability_vectors(self):
        with tempfile.TemporaryDirectory(prefix="xj380-wpa2-") as temporary:
            work = Path(temporary)
            library = ROOT / "third_party/mbedtls-src"
            wifi = ROOT / "kmod/wifi"
            sources = runpy.run_path(str(ROOT / "tools/kernel_modules.py"))["WIFI_CRYPTO_SOURCES"]
            flags = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie",
                     "-I", str(library / "include"), "-I", str(wifi),
                     '-DMBEDTLS_CONFIG_FILE="wifi_mbedtls_config.h"']
            objects = []
            for name in sources:
                obj = work / (name + ".o")
                subprocess.run([os.environ.get("CC", "clang"), "-std=gnu11", *flags,
                                "-c", str(library / "library" / (name + ".c")), "-o", str(obj)], check=True)
                objects.append(str(obj))
            binary = work / "wpa2"
            subprocess.run([os.environ.get("CXX", "clang++"), "-std=gnu++17", "-Wall", "-Wextra", "-Werror",
                            *flags, "-fno-builtin", "-no-pie", "-Wl,--wrap=memcmp",
                            str(wifi / "wpa2.cpp"), str(wifi / "tkip.cpp"), str(ROOT / "tests/wifi_wpa2_harness.cpp"),
                            *objects, "-o", str(binary)], check=True)
            subprocess.run([str(binary), str(ROOT / "tests/fixtures/wifi_wpa2.txt")], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
