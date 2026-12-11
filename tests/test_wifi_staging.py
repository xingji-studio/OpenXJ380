"""Check Wi-Fi firmware acquisition and private profile staging."""
import base64
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import stat
import tempfile
import unittest
from unittest.mock import patch


ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("kernel_modules", ROOT / "tools/kernel_modules.py")
KERNEL_MODULES = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(KERNEL_MODULES)


class WifiStagingTests(unittest.TestCase):
    def test_default_fetches_pinned_8260_then_reuses_cache_and_can_opt_out(self):
        with tempfile.TemporaryDirectory(prefix="xj380-wifi-firmware-") as temporary:
            work = Path(temporary)
            files = {"iwlwifi-8000C-36.ucode": b"test firmware", "LICENCE.iwlwifi_firmware": b"test license"}
            pins = {name: {"name": name, "size": len(data), "sha256": hashlib.sha256(data).hexdigest()}
                    for name, data in files.items()}
            manifest = work / "firmware-pins.json"
            manifest.write_text(json.dumps({
                "gitiles": "https://example.invalid/firmware",
                "license": pins["LICENCE.iwlwifi_firmware"],
                "models": {"8260": {"files": [pins["iwlwifi-8000C-36.ucode"]]}},
            }))
            firmware = work / "image/system/firmware/iwlwifi/iwlwifi-8000C-36.ucode"
            license_file = work / "image/system/licenses/iwlwifi/LICENCE.iwlwifi_firmware"

            def download(url, *, timeout):
                file = url.rsplit("/", 1)[1].split("?", 1)[0]
                return io.BytesIO(base64.b64encode(files[file]))

            with (patch.dict(os.environ, {}, clear=True),
                  patch.object(KERNEL_MODULES, "WIFI_FIRMWARE_PINS", manifest),
                  patch.object(KERNEL_MODULES, "urlopen", side_effect=download) as fetch):
                KERNEL_MODULES.stage_image_wifi(work / "image", work)
                self.assertEqual(firmware.read_bytes(), files[firmware.name])
                self.assertEqual(license_file.read_bytes(), files[license_file.name])
                KERNEL_MODULES.stage_image_wifi(work / "image", work)
                self.assertEqual(fetch.call_count, 2)
                with patch.dict(os.environ, {"IWLWIFI_FIRMWARE": "0", "IWLWIFI_FIRMWARE_DIR": "missing"}):
                    KERNEL_MODULES.stage_image_wifi(work / "image", work)
                self.assertFalse(firmware.exists())
                self.assertFalse(license_file.exists())
                self.assertEqual(fetch.call_count, 2)

    def test_profile_parser_matches_driver_limits(self):
        valid_profiles = (
            b"ssid=Office WiFi\npsk=correct-horse-battery-staple\n",
            b"ssid=12345678901234567890123456789012\r\npsk=" + b"a" * 64,
        )
        invalid_profiles = (
            b"ssid=\npsk=correct-horse\n",
            b"ssid=" + b"s" * 33 + b"\npsk=correct-horse\n",
            b"ssid=Office\npsk=short\n",
            b"ssid=Office\npsk=" + b"g" * 64,
            b"ssid=Office\npsk=correct-horse\npsk=another-secret\n",
            b"ssid=Office\npsk=correct-horse\nunknown=value\n",
            b"ssid=Office\0\npsk=correct-horse\n",
            b"ssid=Office\npsk=" + b"p" * 120,
        )
        for profile in valid_profiles:
            with self.subTest(valid=True, size=len(profile)):
                self.assertTrue(KERNEL_MODULES._validate_wifi_profile(profile))
        for profile in invalid_profiles:
            with self.subTest(valid=False, size=len(profile)):
                self.assertFalse(KERNEL_MODULES._validate_wifi_profile(profile))

    def test_profile_is_staged_as_owner_only_and_not_rewritten(self):
        with tempfile.TemporaryDirectory(prefix="xj380-wifi-stage-") as temporary:
            work = Path(temporary)
            source = work / "local-profile.conf"
            contents = b"ssid=Lab\npsk=correct-horse-battery-staple\n"
            source.write_bytes(contents)
            root = work / "image-root"

            KERNEL_MODULES.stage_wifi_material(root, None, source)

            staged = root / "config/network/wifi.conf"
            self.assertEqual(staged.read_bytes(), contents)
            self.assertEqual(stat.S_IMODE(staged.stat().st_mode), 0o600)
            self.assertEqual(source.read_bytes(), contents)
            self.assertTrue((root / "system/licenses/iwlwifi/NOTICE").is_file())

    def test_invalid_profile_is_rejected_without_staging_it(self):
        with tempfile.TemporaryDirectory(prefix="xj380-wifi-stage-") as temporary:
            work = Path(temporary)
            source = work / "local-profile.conf"
            source.write_bytes(b"ssid=Lab\npsk=short\n")
            root = work / "image-root"

            with self.assertRaisesRegex(ValueError, "profile input is invalid"):
                KERNEL_MODULES.stage_wifi_material(root, None, source)
            self.assertFalse((root / "config/network/wifi.conf").exists())

    def test_non_regular_profile_input_is_rejected(self):
        with tempfile.TemporaryDirectory(prefix="xj380-wifi-stage-") as temporary:
            work = Path(temporary)
            source = work / "profile-link"
            source.symlink_to(work / "missing")

            with self.assertRaisesRegex(ValueError, "regular file"):
                KERNEL_MODULES.stage_wifi_material(work / "image-root", None, source)


if __name__ == "__main__":
    unittest.main()
