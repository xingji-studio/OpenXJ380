# SPDX-License-Identifier: Apache-2.0
"""Exercise the XWM text-input protocol without a display server."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class XwmTextInputTests(unittest.TestCase):
    def test_focus_lifetime_and_utf8_messages(self):
        with tempfile.TemporaryDirectory(prefix="xj380-xwm-text-") as directory:
            binary = Path(directory) / "xwm-text"
            subprocess.run([os.environ.get("CXX", "g++"), "-std=c++17", "-O1", "-g",
                            "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined", "-fno-pie", "-no-pie",
                            str(ROOT / "tests/xwm_text_input_harness.cpp"), str(ROOT / "user/x11/xwm.cpp"),
                            "-o", str(binary)], check=True, timeout=60)
            subprocess.run([str(binary)], check=True, timeout=15,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
