"""Common module sources, build rules, and image artifacts for both products.

Paths are relative to the selected OpenXJ380 checkout, while outputs stay in
the caller's out/ directory. Product modules such as graphics are added by the
parent build and never become dependencies of the standalone kernel.
"""
import base64
import hashlib
import json
import os
from pathlib import Path
import shutil
import stat
import tempfile
from urllib.request import urlopen


PROVIDER_ROOT = Path(__file__).resolve().parents[1]
WIFI_SOURCE_DIR = PROVIDER_ROOT / "kmod/wifi"
WIFI_FIRMWARE_PINS = WIFI_SOURCE_DIR / "firmware-pins.json"

DRIVER_SOURCES = {
    "e1000": ("e1000.cpp",),
    "pcnet": ("pcnet.cpp",),
    "vmxnet3": ("vmxnet3.cpp",),
    "rtl8139": ("rtl8139.cpp",),
    "virtio-net": ("virtio_net.cpp",),
    "wifi": ("wifi.cpp", "models.cpp", "firmware.cpp", "pcie.cpp", "boot8260.cpp", "mvm8260.cpp", "scan8260.cpp",
             "station8260.cpp", "wpa2.cpp", "tkip.cpp"),
}
XHCI_SOURCES = ("usb_core.cpp", "usb_hub.cpp", "usb_msc.cpp", "xhci.cpp")
WIFI_CRYPTO_SOURCES = ("aes", "ccm", "cipher", "cipher_wrap", "constant_time", "md", "nist_kw", "pkcs5",
                       "platform", "platform_util", "sha1")

# Keep this explicit: unused lwIP subsystems can require unsupported OS hooks.
# The redistribution notice generator consumes this same compiled-source list.
LWIP_C_SOURCES = (
    "lwip/core/def.c",
    "lwip/core/dns.c",
    "lwip/core/init.c",
    "lwip/core/inet_chksum.c",
    "lwip/core/ip.c",
    "lwip/core/mem.c",
    "lwip/core/memp.c",
    "lwip/core/netif.c",
    "lwip/core/pbuf.c",
    "lwip/core/stats.c",
    "lwip/core/sys.c",
    "lwip/core/tcp.c",
    "lwip/core/tcp_in.c",
    "lwip/core/tcp_out.c",
    "lwip/core/udp.c",
    "lwip/core/timeouts.c",
    "lwip/core/ipv4/dhcp.c",
    "lwip/core/ipv4/etharp.c",
    "lwip/core/ipv4/icmp.c",
    "lwip/core/ipv4/ip4.c",
    "lwip/core/ipv4/ip4_addr.c",
    "lwip/core/ipv6/icmp6.c",
    "lwip/core/ipv6/ethip6.c",
    "lwip/core/ipv6/ip6.c",
    "lwip/core/ipv6/ip6_addr.c",
    "lwip/core/ipv6/nd6.c",
    "lwip/core/ipv6/mld6.c",
    "lwip/netif/ethernet.c",
    "lwip/api/api_lib.c",
    "lwip/api/api_msg.c",
    "lwip/api/err.c",
    "lwip/api/netbuf.c",
    "lwip/api/netifapi.c",
    "lwip/api/tcpip.c",
)
NETSERVER_CXX_SOURCES = ("netserver.cpp", "arch/sys_arch.cpp", "arch/utils.cpp")
MODULE_NAMES = (*DRIVER_SOURCES, "netserver", "xhci", "gpu")
GPU_SOURCE_ROOT = Path("kmod/gpu")
GPU_MANIFEST = GPU_SOURCE_ROOT / "sources.txt"
GPU_LICENSE_FILES = ("LICENSE", "NOTICE", "amd/NOTICE", "nvidia/NOTICE")
GPU_LICENSE_DESTINATION = Path("system/licenses/graphics-gpu")


def module_artifacts(builtin_xhci: bool, *, enable_gpu: bool = True) -> list[str]:
    """Return only the modules that should be loaded for this kernel mode."""
    disabled = {"xhci"} if builtin_xhci else set()
    if not enable_gpu:
        disabled.add("gpu")
    return [f"{name}.sys" for name in MODULE_NAMES if name not in disabled]


def copy_gpu_licenses(source_root: Path, image_root: Path) -> None:
    for name in GPU_LICENSE_FILES:
        destination = image_root / GPU_LICENSE_DESTINATION / name
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source_root / GPU_SOURCE_ROOT / name, destination)


def _validate_wifi_profile(data: bytes) -> bool:
    """Mirror the bounded profile grammar consumed by wifi.sys."""
    if not data or len(data) > 128:
        return False

    ssid = None
    psk = None
    for line in data.split(b"\n"):
        if b"\0" in line:
            return False
        if line.endswith(b"\r"):
            line = line[:-1]
        if not line:
            continue
        if line.startswith(b"ssid=") and ssid is None and len(line) > 5:
            ssid = line[5:]
        elif line.startswith(b"psk=") and psk is None and len(line) > 4:
            psk = line[4:]
        else:
            return False

    if ssid is None or not 1 <= len(ssid) <= 32 or psk is None or not 8 <= len(psk) <= 64:
        return False
    return len(psk) != 64 or all(byte in b"0123456789abcdefABCDEF" for byte in psk)


def _stage_private_file(destination: Path, data: bytes) -> None:
    """Atomically stage a secret with owner-only permissions on ext4 images."""
    descriptor, temporary_name = tempfile.mkstemp(prefix=".wifi-profile-", dir=destination.parent)
    temporary = Path(temporary_name)
    try:
        with os.fdopen(descriptor, "wb") as output:
            os.fchmod(output.fileno(), 0o600)
            output.write(data)
            output.flush()
            os.fsync(output.fileno())
        os.replace(temporary, destination)
    except Exception:
        temporary.unlink(missing_ok=True)
        raise


def _verify_firmware(data: bytes, pin: dict, source: Path | str) -> bytes:
    if len(data) != pin["size"] or hashlib.sha256(data).hexdigest() != pin["sha256"]:
        raise ValueError(f"Intel Wi-Fi firmware input does not match the pin: {source}")
    return data


def _read_firmware(source: Path, pin: dict) -> bytes:
    with source.open("rb") as handle:
        return _verify_firmware(handle.read(pin["size"] + 1), pin, source)


def _cache_8260_firmware(cache: Path) -> None:
    pins = json.loads(WIFI_FIRMWARE_PINS.read_text(encoding="utf-8"))
    cache.mkdir(parents=True, exist_ok=True)
    for pin in [pins["license"], *pins["models"]["8260"]["files"]]:
        destination = cache / pin["name"]
        try:
            _read_firmware(destination, pin)
        except (FileNotFoundError, ValueError):
            url = f'{pins["gitiles"]}/{pin["name"]}?format=TEXT'
            encoded_size = 4 * ((pin["size"] + 2) // 3)
            with urlopen(url, timeout=30) as response:
                data = base64.b64decode(response.read(encoded_size + 2).strip(), validate=True)
            _verify_firmware(data, pin, url)
            temporary = None
            try:
                with tempfile.NamedTemporaryFile(dir=cache, delete=False) as output:
                    temporary = Path(output.name)
                    output.write(data)
                os.replace(temporary, destination)
            finally:
                if temporary is not None:
                    temporary.unlink(missing_ok=True)


def wifi_firmware_enabled() -> bool:
    setting = os.environ.get("IWLWIFI_FIRMWARE", "1")
    if setting not in ("0", "1"):
        raise ValueError("IWLWIFI_FIRMWARE must be 0 or 1")
    return setting == "1"


def stage_image_wifi(root: Path, project: Path) -> None:
    enabled = wifi_firmware_enabled()
    profile = os.environ.get("IWLWIFI_PROFILE_FILE")
    profile_file = project / Path(profile).expanduser() if profile else None
    firmware_dir = None
    if enabled:
        supplied = os.environ.get("IWLWIFI_FIRMWARE_DIR")
        firmware_dir = project / Path(supplied).expanduser() if supplied else project / "out/firmware/iwlwifi"
        if not supplied:
            try:
                _cache_8260_firmware(firmware_dir)
            except (OSError, ValueError) as error:
                raise ValueError(f"could not provision Intel 8260 firmware: {error}. "
                                 "Set IWLWIFI_FIRMWARE_DIR to a verified local copy or IWLWIFI_FIRMWARE=0.") from error
    stage_wifi_material(root, firmware_dir, profile_file, require_8260=enabled)
    if not enabled:
        pins = json.loads(WIFI_FIRMWARE_PINS.read_text(encoding="utf-8"))
        (root / "system/licenses/iwlwifi" / pins["license"]["name"]).unlink(missing_ok=True)
        for model in pins["models"].values():
            for pin in model["files"]:
                (root / "system/firmware/iwlwifi" / pin["name"]).unlink(missing_ok=True)


def stage_wifi_material(root: Path, firmware_dir: Path | None, profile_file: Path | None = None,
                        *, require_8260: bool = False) -> None:
    """Install driver notices and verify firmware and profile inputs."""
    files = {}
    if firmware_dir is not None:
        pins = json.loads(WIFI_FIRMWARE_PINS.read_text(encoding="utf-8"))
        selected = [model["files"] for name, model in pins["models"].items()
                    if (require_8260 and name == "8260") or
                    any((firmware_dir / pin["name"]).exists() for pin in model["files"])]
        if not selected:
            raise ValueError(f"no pinned Intel Wi-Fi firmware found in {firmware_dir}")
        for pin in [pins["license"], *(pin for model in selected for pin in model)]:
            files[pin["name"]] = _read_firmware(firmware_dir / pin["name"], pin)

    destination = root / "system/licenses/iwlwifi"
    destination.mkdir(parents=True, exist_ok=True)
    for notice in (PROVIDER_ROOT / "LICENSE", WIFI_SOURCE_DIR / "NOTICE", WIFI_SOURCE_DIR / "NOTICE.iwm",
                   WIFI_SOURCE_DIR / "upstream/SOURCE.json", WIFI_FIRMWARE_PINS):
        shutil.copyfile(notice, destination / notice.name)

    if profile_file is not None:
        profile_info = profile_file.lstat()
        if not stat.S_ISREG(profile_info.st_mode):
            raise ValueError("Intel Wi-Fi profile input must be a regular file")
        with profile_file.open("rb") as handle:
            profile = handle.read(129)
        if not _validate_wifi_profile(profile):
            raise ValueError("Intel Wi-Fi profile input is invalid or exceeds 128 bytes")
        profile_destination = root / "config/network/wifi.conf"
        profile_destination.parent.mkdir(parents=True, exist_ok=True)
        _stage_private_file(profile_destination, profile)

    if files:
        firmware = root / "system/firmware/iwlwifi"
        firmware.mkdir(parents=True, exist_ok=True)
        license_name = "LICENCE.iwlwifi_firmware"
        (destination / license_name).write_bytes(files.pop(license_name))
        for name, data in files.items():
            (firmware / name).write_bytes(data)


def emit_rules(n, base: str, describe) -> None:
    """Use the provider ABI for common modules, including in the parent build."""
    provider = Path(base)
    includes = f"-I./{provider / 'include'}"
    net_includes = f"{includes} -I./{provider / 'kmod/netserver'} -I./{provider / 'kmod/netserver/lwip/include'}"
    n.var(
        "KMOD_CXXFLAGS",
        "$DIAGNOSTIC_COLOR $OPT_FLAG $DEBUG_FLAG $EDITION_FLAGS -mno-red-zone -mstackrealign -nostdlib -ffreestanding "
        "-fno-builtin -m64 -fno-stack-protector -fno-exceptions -fno-strict-aliasing -fno-rtti "
        "-std=gnu++17 -fshort-wchar -nostdinc -fno-use-cxa-atexit -fno-threadsafe-statics -mno-80387 "
        "-Wno-int-to-pointer-cast -Wno-macro-redefined -Wno-c11-extensions -Wno-c99-extensions "
        "-Wno-gnu-statement-expression-from-macro-expansion -Wno-writable-strings -Wno-c++11-narrowing "
        "-fPIC -fvisibility=hidden -MMD -MP",
    )
    n.var(
        "KMOD_CFLAGS",
        "$DIAGNOSTIC_COLOR $OPT_FLAG $DEBUG_FLAG $EDITION_FLAGS -mno-red-zone -mstackrealign -nostdlib -ffreestanding "
        "-fno-builtin -m64 -fno-stack-protector -fno-exceptions -fno-strict-aliasing -std=gnu11 "
        "-fshort-wchar -nostdinc -mno-80387 -fPIC -fvisibility=hidden -MMD -MP",
    )
    netserver_trace_flags = " -DCONFIG_NETSERVER_DEBUG_TRACE=1" if os.environ.get("XJ380_NETSERVER_DEBUG_TRACE") == "1" else ""
    n.var("NETSERVER_CFLAGS", "$KMOD_CFLAGS " + net_includes + netserver_trace_flags)
    n.var("NETSERVER_CXXFLAGS", "$KMOD_CXXFLAGS " + net_includes + netserver_trace_flags)
    n.var("kmod_cxxflags", "$KMOD_CXXFLAGS")
    n.var("netserver_cflags", "$NETSERVER_CFLAGS")
    n.var("netserver_cxxflags", "$NETSERVER_CXXFLAGS")
    n.rule(
        "kmod_cxx",
        "mkdir -p $$(dirname $out) && $cxx $kmod_cxxflags " + includes + " -MF $out.d -c $in -o $out",
        describe("CXX", "$in"), depfile="$out.d",
    )
    wifi_crypto_flags = (f"-I./{provider / 'include/auth_compat'} "
                         f"-I./{provider / 'third_party/mbedtls-src/include'} -I./{provider / 'kmod/wifi'} "
                         "-DMBEDTLS_CONFIG_FILE='\"wifi_mbedtls_config.h\"'")
    n.var("WIFI_CRYPTO_FLAGS", wifi_crypto_flags)
    n.rule(
        "wifi_crypto_cc",
        "mkdir -p $$(dirname $out) && $cc $KMOD_CFLAGS $WIFI_CRYPTO_FLAGS -Dmemmove=wifi_crypto_memmove " +
        includes + " -MF $out.d -c $in -o $out",
        describe("CC", "$in"), depfile="$out.d",
    )
    n.rule(
        "netserver_cc",
        "mkdir -p $$(dirname $out) && $cc $netserver_cflags -MF $out.d -c $in -o $out",
        describe("CC", "$in"), depfile="$out.d",
    )
    n.rule(
        "netserver_cxx",
        "mkdir -p $$(dirname $out) && $cxx $netserver_cxxflags -MF $out.d -c $in -o $out",
        describe("CXX", "$in"), depfile="$out.d",
    )
    n.rule(
        "gpu_kmod_cxx",
        "mkdir -p $$(dirname $out) && $cxx $kmod_cxxflags $gpu_includes "
        "-fvisibility=default -MF $out.d -c $in -o $out",
        describe("CXX", "$in"), depfile="$out.d",
    )
    n.rule("kmod_link", "$cxx -shared $in $ldflags -o $out", describe("LD", "$out"))


def emit_gpu(n, root: Path, source_root: Path, provider_base: str) -> Path:
    """Use the same source list and link flags for either GPU checkout."""
    manifest = source_root / GPU_MANIFEST.name
    try:
        names = (root / manifest).read_text(encoding="utf-8").split()
    except FileNotFoundError:
        raise SystemExit(f"missing {manifest}; initialize it with git submodule update --init --recursive") from None
    includes = f"-I./{source_root / 'include'} -I./{Path(provider_base) / 'include'}"
    objects = []
    for name in names:
        source = source_root / name
        obj = Path("out/kmod/gpu") / Path(name).with_suffix(".o")
        n.build(obj, "gpu_kmod_cxx", source, variables={"gpu_includes": includes})
        objects.append(obj)

    exports = source_root / "exports.map"
    target = Path("out/gpu.sys")
    n.build(
        target, "kmod_link", objects, implicit=[exports],
        variables={"ldflags": "-nostdlib -Wl,-e,dlmain,-Bsymbolic,-z,muldefs "
                              f"-Wl,-soname,/system/mod/gpu.sys,--version-script,{exports}"},
    )
    return target


def emit(n, base: str = ".", *, root: Path = Path("."), enable_gpu: bool = True) -> list[Path]:
    """Emit the same common module graph in either checkout's output tree."""
    source_root = Path(base) / "kmod"
    targets = []
    entry_flags = "-nostdlib -Wl,-e,dlmain"
    n.comment("COMMON KERNEL MODULES - OpenXJ380 sources and ABI")
    for name, sources in DRIVER_SOURCES.items():
        objects = []
        for source in sources:
            obj = Path("out/kmod") / name / Path(source).with_suffix(".o")
            variables = {"kmod_cxxflags": "$KMOD_CXXFLAGS $WIFI_CRYPTO_FLAGS"} if source in ("wpa2.cpp", "tkip.cpp") else None
            n.build(obj, "kmod_cxx", source_root / name / source, variables=variables)
            objects.append(obj)
        if name == "wifi":
            # Both builds use the provider's pinned Mbed TLS sources under Apache-2.0.
            library = Path(base) / "third_party/mbedtls-src/library"
            for source in WIFI_CRYPTO_SOURCES:
                obj = Path("out/kmod/wifi/mbedtls") / (source + ".o")
                n.build(obj, "wifi_crypto_cc", library / (source + ".c"))
                objects.append(obj)
        target = Path("out") / f"{name}.sys"
        n.build(target, "kmod_link", objects, variables={"ldflags": entry_flags})
        targets.append(target)

    net_objects = []
    for sources, rule in ((LWIP_C_SOURCES, "netserver_cc"), (NETSERVER_CXX_SOURCES, "netserver_cxx")):
        for source in sources:
            obj = Path("out/kmod/netserver") / Path(source).with_suffix(".o")
            n.build(obj, rule, source_root / "netserver" / source)
            net_objects.append(obj)
    net_target = Path("out/netserver.sys")
    n.build(net_target, "kmod_link", net_objects, variables={"ldflags": entry_flags + " -Wl,-z,muldefs"})
    targets.append(net_target)

    # Separate PIC objects from the built-in xHCI objects. Always build the
    # artifact; image staging excludes it when the kernel already owns xHCI.
    xhci_objects = []
    for source in XHCI_SOURCES:
        obj = Path("out/kmod_module/xhci") / Path(source).with_suffix(".o")
        n.build(obj, "kmod_cxx", source_root / "xhci" / source)
        xhci_objects.append(obj)
    xhci_target = Path("out/xhci.sys")
    n.build(
        xhci_target, "kmod_link", xhci_objects,
        variables={"ldflags": entry_flags + " -Wl,-Bsymbolic -Wl,-z,muldefs"},
    )
    targets.append(xhci_target)
    if enable_gpu:
        targets.append(emit_gpu(n, root, Path(base) / GPU_SOURCE_ROOT, base))
    return targets
