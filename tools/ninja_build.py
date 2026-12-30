#!/usr/bin/env python3
from __future__ import annotations

import argparse
import glob
import importlib.util
import os
import shlex
import shutil
import subprocess
import sys
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
OVMF_FIRMWARE_CANDIDATES = (
    Path("/usr/share/edk2/x64/OVMF.4m.fd"),
    Path("/usr/share/edk2/x64/OVMF_CODE.4m.fd"),
    Path("/usr/share/OVMF/OVMF_CODE.fd"),
    Path("/usr/share/edk2-ovmf/x64/OVMF_CODE.fd"),
    Path("/usr/share/qemu/OVMF.fd"),
    Path("/usr/share/ovmf/OVMF.fd"),
)

XBPS_BOOTSTRAP_BASE = (
    "base-minimal bash dash coreutils findutils sed grep gawk diffutils gzip tar "
    "bzip2 util-linux ncurses tzdata which fastfetch gcc binutils make strace "
    "inetutils bind-utils curl"
)


def env(name: str, default: str) -> str:
    value = os.environ.get(name)
    return default if value is None else value


def env_bool(name: str, default: str) -> bool:
    return env(name, default) == "1"


def uid_root(prefix: str) -> Path:
    return Path(f"/tmp/{prefix}-{os.getuid()}")


def run(args: list[str], *, cwd: Path = ROOT, env_extra: dict[str, str] | None = None) -> None:
    proc_env = os.environ.copy()
    if env_extra:
        proc_env.update(env_extra)
    subprocess.run(args, cwd=str(cwd), env=proc_env, check=True)


def shell(command: str, *, cwd: Path = ROOT, env_extra: dict[str, str] | None = None) -> None:
    proc_env = os.environ.copy()
    if env_extra:
        proc_env.update(env_extra)
    subprocess.run(["bash", "-lc", command], cwd=str(cwd), env=proc_env, check=True)


def capture(args: list[str]) -> str:
    try:
        return subprocess.check_output(args, cwd=str(ROOT), text=True, stderr=subprocess.DEVNULL).strip()
    except Exception:
        return ""


def ovmf_firmware() -> Path:
    override = os.environ.get("OVMF_FIRMWARE")
    if override:
        firmware = Path(override).expanduser()
        if not firmware.is_absolute():
            firmware = ROOT / firmware
        if firmware.is_file():
            return firmware
        raise FileNotFoundError(f"OVMF_FIRMWARE does not point to a file: {firmware}")

    for firmware in OVMF_FIRMWARE_CANDIDATES:
        if firmware.is_file():
            return firmware

    raise FileNotFoundError(
        "missing OVMF firmware; install the distro OVMF/edk2-ovmf package "
        "or set OVMF_FIRMWARE=/path/to/OVMF.fd"
    )


def chmod_rw(path: Path) -> None:
    shell(f'chmod -R u+rwX "{path}" 2>/dev/null || true')


def reset_dir(path: Path, *, explain_fix: bool = False) -> None:
    chmod_rw(path)
    if path.exists() or path.is_symlink():
        try:
            shutil.rmtree(path)
        except Exception:
            if explain_fix:
                print(f"Cannot remove {path}; fix ownership with:", file=sys.stderr)
                print(f"  sudo chown -R {os.getuid()}:{os.getgid()} {path}", file=sys.stderr)
            raise


def cp(src: str | Path, dst: str | Path) -> None:
    run(["cp", "-a", str(src), str(dst)])


def cp_glob(pattern: str, dst: str | Path) -> None:
    matches = sorted(glob.glob(str(ROOT / pattern)))
    if not matches:
        raise FileNotFoundError(pattern)
    run(["cp", "-a", *matches, str(dst)])


def rm_rf(path: str | Path) -> None:
    run(["rm", "-rf", str(path)])


def mkdir(path: str | Path) -> None:
    Path(path).mkdir(parents=True, exist_ok=True)


def stage_base(root: Path) -> None:
    run(["sh", "tools/stage_image_base.sh", str(root)])


def host_gcc_triple() -> str:
    return capture([env("HOST_GCC", "gcc"), "-dumpmachine"])


def stage_selfhost_user(root: Path) -> None:
    for rel in ("apps/user", "apps/include", "apps/lib", "apps/liballoc-x86_64.a"):
        rm_rf(root / rel)
    cp(ROOT / "user", root / "apps/user")
    cp(ROOT / "include", root / "apps/include")
    cp(ROOT / "lib", root / "apps/lib")
    cp(ROOT / "liballoc-x86_64.a", root / "apps/liballoc-x86_64.a")
    shell(f'find "{root / "apps/user"}" -type d -name .git -prune -exec rm -rf {{}} +')


def stage_fastfetch(root: Path) -> None:
    source = ROOT / Path(env("APP_FASTFETCH", "resources/apps/fastfetch")).expanduser()
    executable = root / "apps/fastfetch/fastfetch"
    mkdir(executable.parent)
    run(["cp", "-aL", str(source), str(executable)])
    executable.chmod(0o755)
    deps_script = env("STAGE_ELF_DEPS", "")
    if deps_script:
        run([deps_script, str(root), str(source)])
        return
    dependencies = subprocess.run(["ldd", str(source)], cwd=ROOT, capture_output=True, text=True)
    if dependencies.returncode:
        message = (dependencies.stderr or dependencies.stdout).strip()
        if message in ("not a dynamic executable", "statically linked"):
            return
        raise SystemExit(f"Cannot resolve Fastfetch libraries: {message}")
    for line in dependencies.stdout.splitlines():
        name, separator, resolved = line.strip().partition(" => ")
        if resolved == "not found":
            raise SystemExit(f"Missing Fastfetch library: {name}")
        library = (resolved if separator else name).rsplit(" (", 1)[0]
        if library.startswith("/"):
            destination = root / library.lstrip("/")
            mkdir(destination.parent)
            run(["cp", "-aL", library, str(destination)])


def stage_final_fastfetch_command(root: Path) -> None:
    command = root / "usr/bin/fastfetch"
    if not command.is_symlink() and command.is_file() and os.access(command, os.X_OK):
        return
    mkdir(command.parent)
    command.unlink(missing_ok=True)
    command.symlink_to("../../apps/fastfetch/fastfetch")


def stage_linux_compat(root: Path) -> None:
    stage_selfhost_user(root)
    triple = host_gcc_triple()
    cp("/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2", root / "lib64/ld-linux-x86-64.so.2")
    cp(ROOT / "resources/musl/ld-musl-x86_64.so.1", root / "lib/ld-musl-x86_64.so.1")
    cp(ROOT / "resources/musl/libc.so", root / "lib/libc.so")
    cp(ROOT / "resources/musl/libc.musl-x86_64.so.1", root / "lib/libc.musl-x86_64.so.1")
    cp(ROOT / "resources/musl/libgcc_s.so.1", root / "lib/libgcc_s.so.1")
    if triple:
        cp(f"/lib/{triple}/libc.so.6", root / "lib64/libc.so.6")

    if env_bool("IMAGE_BUSYBOX", "1"):
        mkdir(root / "apps/busybox")
        cp(env("APP_BUSYBOX", "resources/apps/busybox"), root / "apps/busybox/busybox")
    if (ROOT / "lolcat_100.0.1-3_all.deb").exists():
        cp(ROOT / "lolcat_100.0.1-3_all.deb", root / "apps/lolcat.deb")

    stage_env = {
        "IMAGE_TOOLCHAIN": env("IMAGE_TOOLCHAIN", "clang"),
        "HOST_GCC": env("HOST_GCC", "gcc"),
        "HOST_CLANG": env("HOST_CLANG", "clang"),
        "HOST_CLANGXX": env("HOST_CLANGXX", "clang++"),
        "HOST_LLVM_AR": env("HOST_LLVM_AR", "llvm-ar"),
        "HOST_LLVM_RANLIB": env("HOST_LLVM_RANLIB", "llvm-ranlib"),
        "STAGE_ELF_DEPS": env("STAGE_ELF_DEPS", "tools/stage_elf_deps.sh"),
    }
    run(["sh", env("STAGE_IMAGE_TOOLCHAIN", "tools/stage_image_toolchain.sh"), str(root)], env_extra=stage_env)
    stage_fastfetch(root)

    package_manager = env("IMAGE_PACKAGE_MANAGER", "xbps")
    if package_manager == "xbps":
        run(
            ["sh", env("STAGE_IMAGE_XBPS", "tools/stage_image_xbps.sh"), str(root)],
            env_extra={
                "IMAGE_BUSYBOX": env("IMAGE_BUSYBOX", "1"),
                "APP_BUSYBOX": env("APP_BUSYBOX", "resources/apps/busybox"),
                "STAGE_ELF_DEPS": env("STAGE_ELF_DEPS", "tools/stage_elf_deps.sh"),
            },
        )
        if env("XBPS_BOOTSTRAP", XBPS_BOOTSTRAP_BASE):
            prepared = Path(env("XBPS_PREPARE_ROOT", "Bf/xbps-root"))
            if not (prepared / "var/db/xbps").is_dir():
                print(f"missing prepared xbps root: {prepared}", file=sys.stderr)
                print("run: ninja prepare", file=sys.stderr)
                raise SystemExit(1)
            run(
                ["sh", env("STAGE_PREPARED_ROOT", "tools/stage_prepared_root.sh"), str(prepared), str(root)],
                env_extra={"IMAGE_BUSYBOX": env("IMAGE_BUSYBOX", "1")},
            )
    elif package_manager != "none":
        print(f"unsupported IMAGE_PACKAGE_MANAGER={package_manager} (expected xbps or none)", file=sys.stderr)
        raise SystemExit(1)


def copy_epf_rtld(root: Path) -> None:
    mkdir(root / "system/lib/epf")
    mkdir(root / "apps/epf-dynamic-demo")
    cp(ROOT / "out/ld-epf-x86_64.epf", root / "system/lib/ld-epf-x86_64.epf")
    cp(ROOT / "out/libepf-demo.eps", root / "system/lib/epf/libepf-demo.eps")
    for name in ("libepf-runtime.eps", "libepf-tls.eps", "libepf-tls-ie.eps", "libepf-cxx-tls.eps"):
        cp(ROOT / "out" / name, root / "system/lib/epf" / name)
    cp(ROOT / "out/epf-tls-demo.epf", root / "apps/epf-dynamic-demo/epf-tls-demo.epf")
    cp(ROOT / "out/epf-cxx-tls-demo.epf", root / "apps/epf-dynamic-demo/epf-cxx-tls-demo.epf")
    mkdir(root / "system/include")
    cp(ROOT / "include/epf_runtime.h", root / "system/include/epf_runtime.h")
    cp(ROOT / "out/epf-dynamic-demo.epf", root / "apps/epf-dynamic-demo/epf-dynamic-demo.epf")
    cp(ROOT / "docs/EPF.md", root / "apps/epf-dynamic-demo/README.md")


def copy_native_rtld(root: Path) -> None:
    mkdir(root / "system/lib")
    for name in ("ld-xj380-x86_64.so.1", "libnative-demo.so.1", "libxapi.so.1",
                 "libnative-runtime.so.1", "libnative-tls.so.1", "libnative-tls-ie.so.1", "libnative-cxx-tls.so.1"):
        cp(ROOT / "out" / name, root / "system/lib" / name)
    mkdir(root / "apps/native-dynamic-demo")
    cp(ROOT / "out/native-dynamic-demo.elf", root / "apps/native-dynamic-demo/native-dynamic-demo.elf")
    for name in ("native-tls-demo.elf", "native-cxx-tls-demo.elf"):
        cp(ROOT / "out" / name, root / "apps/native-dynamic-demo" / name)
    mkdir(root / "system/include")
    cp(ROOT / "include/native_runtime.h", root / "system/include/native_runtime.h")
    cp(ROOT / "out/xapi-shared-demo.elf", root / "apps/native-dynamic-demo/xapi-shared-demo.elf")
    cp(ROOT / "docs/ELF_DYNAMIC_LINKING.md", root / "apps/native-dynamic-demo/README.md")


def copy_system_apps(root: Path) -> None:
    copy_native_rtld(root)
    copy_epf_rtld(root)
    system = root / "apps/system/shell"
    mkdir(system)
    cp(ROOT / "out/shell.elf", system / "shell.elf")
    mountiso = root / "apps/system/mountiso"
    mkdir(mountiso)
    cp(ROOT / "out/mountiso.elf", mountiso / "mountiso.elf")


def copy_common_assets(root: Path) -> None:
    mkdir(root / "system/docs")
    (root / "system/activept.cfk").write_text("OpenXJ380 system root\n", encoding="utf-8")
    cp(ROOT / "docs/EXT4.md", root / "system/docs")
    cp(ROOT / "docs/EXT4_LICENSE_AUDIT.md", root / "system/docs")
    cp(ROOT / "docs/IDE.md", root / "system/docs")
    cp(ROOT / "docs/IDE_LICENSE_AUDIT.md", root / "system/docs")
    ext4_notices = root / "system/licenses/native-ext4"
    mkdir(ext4_notices)
    cp(ROOT / "LICENSE", ext4_notices / "LICENSE")
    cp(ROOT / "driver/fs/ext4/PROVENANCE.md", ext4_notices)
    cp(ROOT / "driver/fs/ext4/SOURCE.json", ext4_notices)
    cp(ROOT / "driver/fs/ext4/REFERENCES.json", ext4_notices)
    cp(ROOT / "driver/fs/ext4/LWEXT4_BSD_NOTICE.txt", ext4_notices)
    ide_notices = root / "system/licenses/native-ide"
    mkdir(ide_notices)
    cp(ROOT / "LICENSE", ide_notices / "LICENSE")
    cp(ROOT / "driver/ide/PROVENANCE.md", ide_notices)
    cp(ROOT / "driver/ide/SOURCE.json", ide_notices)
    ntfs_notices = root / "system/licenses/native-ntfs"
    iso_notices = root / "system/licenses/native-iso9660"
    mkdir(iso_notices)
    cp(ROOT / "LICENSE", iso_notices / "LICENSE")
    for name in ("PROVENANCE.md", "SOURCE.json", "REFERENCES.json"):
        cp(ROOT / "driver/fs/iso9660" / name, iso_notices)
    cp(ROOT / "docs/ISO9660.md", root / "system/docs/ISO9660.md")
    mkdir(ntfs_notices)
    for name in ("PROVENANCE.md", "SOURCE.json", "REFERENCES.json", "UINXED_LICENSE.txt", "UINXED_NOTICE.txt",
                 "DISCUTILS_LICENSE.txt", "DISCUTILS_NOTICE.txt"):
        cp(ROOT / "driver/fs/ntfs" / name, ntfs_notices)
    cp(ROOT / "docs/NTFS.md", root / "system/docs/NTFS.md")
    cp(ROOT / "docs/NTFS_WRITE_DESIGN.md", root / "system/docs/NTFS_WRITE_DESIGN.md")
    cp(ROOT / "docs/NTFS_WINDOWS_ACCEPTANCE.md", root / "system/docs/NTFS_WINDOWS_ACCEPTANCE.md")
    cp(ROOT / "resources/licenses/es1371.txt", root / "system/licenses/es1371.txt")
    cp(ROOT / "licenses/jitterentropy.txt", root / "system/licenses/jitterentropy.txt")


_module_spec = importlib.util.spec_from_file_location("kernel_modules", ROOT / "tools/kernel_modules.py")
KERNEL_MODULES = importlib.util.module_from_spec(_module_spec)
_module_spec.loader.exec_module(KERNEL_MODULES)


def copy_modules(root: Path) -> None:
    builtin_xhci = env_bool("BUILTIN_XHCI", "1")
    enable_gpu = env_bool("GPU_MODULE", "1")
    module_names = KERNEL_MODULES.module_artifacts(builtin_xhci, enable_gpu=enable_gpu)
    destination = root / "system/mod"
    mkdir(destination)
    for name in KERNEL_MODULES.MODULE_NAMES:
        rm_rf(destination / f"{name}.km")
    if builtin_xhci:
        rm_rf(destination / "xhci.sys")
    if enable_gpu:
        KERNEL_MODULES.copy_gpu_licenses(ROOT, root)
    else:
        rm_rf(destination / "gpu.sys")
        rm_rf(root / KERNEL_MODULES.GPU_LICENSE_DESTINATION)
    for module_name in module_names:
        cp(ROOT / "out" / module_name, destination)
    try:
        KERNEL_MODULES.stage_image_wifi(root, ROOT)
    except (OSError, ValueError) as error:
        raise SystemExit(f"Intel Wi-Fi image staging: {error}") from error


def copy_license_material(root: Path, *, complete: bool) -> None:
    destination = root / "usr/share/doc/xj380/licenses"
    mkdir(destination)
    cp(ROOT / "LICENSE", destination / "LICENSE")
    cp(ROOT / "LICENSES.md", destination / "LICENSES.md")
    cp(ROOT / "THIRD_PARTY_NOTICES.md", destination / "THIRD_PARTY_NOTICES.md")
    for license_file in sorted((ROOT / "licenses").glob("*.txt")):
        cp(license_file, destination / license_file.name)

    if not complete:
        return

    external_root = Path(env("COMPLETE_LICENSES", "licenses/complete"))
    required = ("musl", "gcc-runtime", "glibc-runtime", "busybox", "fastfetch", "xbps", "void-packages")
    missing = [name for name in required if not (ROOT / external_root / name).is_dir()]
    if missing:
        raise RuntimeError(
            "complete image license material is missing under "
            f"{external_root}: {', '.join(missing)}; set COMPLETE_LICENSES to the resolved source directory"
        )
    for name in required:
        cp(ROOT / external_root / name, destination / name)

    # Package-manager installs expose their notices below /usr/share/licenses.
    # Preserve them with the resolved XBPS material instead of flattening them.
    system_licenses = root / "usr/share/licenses"
    if system_licenses.is_dir():
        shell(f'cp -a "{system_licenses}"/. "{destination / "xbps"}"/')


def fix_links(root: Path) -> None:
    shell(f'find "{root}" -xtype l -delete')
    shell(
        "find "
        + str(root)
        + r""" -type l -exec sh -c 'for lnk do tmp=${lnk}.xj380-copy; cp -aL "$lnk" "$tmp" 2>/dev/null && rm -f "$lnk" && mv "$tmp" "$lnk" || { rm -rf "$tmp"; rm -f "$lnk"; }; done' sh {} +"""
    )


def stage_full_system(root: Path, *, include_linux_compat: bool, filesystem: str = "ext4") -> None:
    if filesystem not in ("fat32", "ext4"):
        raise ValueError("filesystem must be fat32 or ext4")
    stage_base(root)
    cp(ROOT / "out/BOOTX64.efi", root / "EFI/BOOT/BOOTX64.EFI")
    cp(ROOT / "out/kernel.krl", root / "system")
    copy_system_apps(root)
    if include_linux_compat:
        stage_linux_compat(root)
    if env_bool("XJ380_FINAL_RELEASE_MODE", "0"):
        if not include_linux_compat:
            stage_fastfetch(root)
        stage_final_fastfetch_command(root)
    copy_common_assets(root)
    copy_modules(root)
    copy_license_material(root, complete=include_linux_compat)
    mkdir(root / "system/licenses")
    cp(ROOT / "out/compliance/third-party", root / "system/licenses/third-party")
    if filesystem == "fat32":
        fix_links(root)


def prepare() -> None:
    if env("IMAGE_PACKAGE_MANAGER", "xbps") == "xbps" and env("XBPS_BOOTSTRAP", XBPS_BOOTSTRAP_BASE):
        root = Path(env("XBPS_PREPARE_ROOT", "Bf/xbps-root"))
        marker = root / ".xj380-bootstrap-complete"
        chmod_rw(root)
        rm_rf(root)
        run(
            ["sh", env("STAGE_XBPS_BOOTSTRAP", "tools/stage_xbps_bootstrap.sh"), str(root)],
            env_extra={
                "IMAGE_BUSYBOX": env("IMAGE_BUSYBOX", "1"),
                "XBPS_BOOTSTRAP": env("XBPS_BOOTSTRAP", XBPS_BOOTSTRAP_BASE),
                "XBPS_BOOTSTRAP_BASE": env("XBPS_BOOTSTRAP_BASE", XBPS_BOOTSTRAP_BASE),
                "BF_DIR": env("BF_DIR", "Bf"),
            },
        )
        marker.touch()
    else:
        print(f"Nothing to prepare for IMAGE_PACKAGE_MANAGER={env('IMAGE_PACKAGE_MANAGER', 'xbps')}")


def installer_prepare() -> None:
    if env("IMAGE_PACKAGE_MANAGER", "xbps") != "xbps" or not env("XBPS_BOOTSTRAP", XBPS_BOOTSTRAP_BASE):
        return
    root = Path(env("XBPS_PREPARE_ROOT", "Bf/xbps-root"))
    marker = root / ".xj380-bootstrap-complete"
    if marker.is_file() or (root / "usr/bin/gcc").is_file():
        return
    print(f"Preparing installer xbps root: {root}")
    prepare()


def vdisk_filesystem(filesystem: str | None = None) -> str:
    """Resolve the system filesystem at packaging time, after any CLI override."""
    filesystem = (env("VDISK_FS", "ext4") if filesystem is None else filesystem).lower()
    if filesystem not in ("fat32", "ext4"):
        raise SystemExit("VDISK_FS must be fat32 or ext4")
    return filesystem


def vdisk(*, complete: bool, filesystem: str | None = None, image_path: Path | None = None) -> None:
    filesystem = vdisk_filesystem(filesystem)
    image = ROOT / (image_path or Path(env("VDISK_IMAGE", "XJ380.img")))
    vdisk_root = Path(env("VDISK_ROOT", f"/tmp/xj380-vdisk-{os.getuid()}/XJ380"))
    if image.resolve().is_relative_to(vdisk_root.resolve()):
        raise SystemExit("VDISK_IMAGE must be outside VDISK_ROOT")
    reset_dir(vdisk_root, explain_fix=True)
    stage_full_system(vdisk_root, include_linux_compat=complete, filesystem=filesystem)
    command = [sys.executable, str(ROOT / "tools/make_disk_image.py"),
               "--root", str(vdisk_root), "--image", str(image), "--fs", filesystem,
               "--sudo", env("VDISK_SUDO", "")]
    for variable, option in (("VDISK_SIZE_MIB", "--size-mib"), ("VDISK_ESP_MIB", "--esp-mib")):
        if variable in os.environ:
            command += [option, os.environ[variable]]
    if filesystem == "fat32" and os.environ.get("VDISK_FAT_MIB"):
        command += ["--fat-mib", os.environ["VDISK_FAT_MIB"]]
    run(command)
    reset_dir(vdisk_root, explain_fix=True)


def installer_system_stage(*, filesystem: str | None = None) -> None:
    filesystem = env("INSTALLER_FS", "ext4") if filesystem is None else filesystem
    if filesystem != "ext4":
        raise SystemExit("INSTALLER_FS must be ext4")
    installer_prepare()
    root = Path(env("INSTALLER_SYSTEM_ROOT", f"/tmp/xj380-installer-{os.getuid()}/system-root"))
    reset_dir(root)
    stage_full_system(root, include_linux_compat=True, filesystem=filesystem)
    command = ["python3", env("MAKE_PAK", "tools/make_pak.py"), str(root),
               env("INSTALLER_SYSTEM_PAK", "out/system-payload.pak")]
    # PAK2 retains ext4 links and metadata without duplicating linked files.
    command += ["--format", "pak2"]
    run(command)


def installer_root_stage() -> None:
    root = Path(env("INSTALLER_ROOT", f"/tmp/xj380-installer-{os.getuid()}/installer-root"))
    reset_dir(root)
    for rel in (
        "apps",
        "apps/system",
        "apps/builtin",
        "config",
        "tmp",
    ):
        mkdir(root / rel)
    cp(ROOT / "docs/CONFIG.md", root / "config/README.md")
    copy_system_apps(root)
    run(["python3", env("MAKE_PAK", "tools/make_pak.py"), str(root), env("INSTALLER_ROOT_PAK", "out/installer-root.pak")])


def installer_iso() -> None:
    (ROOT / "XJ380-installer.iso").unlink(missing_ok=True)
    run(
        [
            "sh",
            env("MAKE_INSTALLER_ISO", "tools/make_installer_iso.sh"),
            env("INSTALLER_ISO_ROOT", f"/tmp/xj380-installer-{os.getuid()}/iso-root"),
            "out/BOOTX64.efi",
            "out/kernel.krl",
            env("INSTALLER_ROOT_PAK", "out/installer-root.pak"),
            env("INSTALLER_SYSTEM_PAK", "out/system-payload.pak"),
        ]
    )


def vmdk() -> None:
    (ROOT / "XJ380.vmdk").unlink(missing_ok=True)
    run(["qemu-img", "convert", "-O", "vmdk", env("VDISK_IMAGE", "XJ380.img"), "XJ380.vmdk"])


def qemu_cmd() -> str:
    debug_flag = "-s -S" if env_bool("DEBUG", "1") else ""
    sudo_cmd = ""
    if env_bool("SUDO", "1"):
        sudo_cmd = f"sudo -E env DISPLAY={os.environ.get('DISPLAY', '')} XAUTHORITY={os.environ.get('XAUTHORITY', '')} "
    kvm_flag = "--enable-kvm -cpu host" if env_bool("KVM", "1") else "-cpu max"
    image = shlex.quote(env("VDISK_IMAGE", "XJ380.img").replace(",", ",,"))
    if env_bool("USB_BOOT", "0"):
        storage = (
            f"-drive if=none,id=usbdisk,file={image},index=0,format=raw "
            "-device usb-storage,bus=xhci.0,port=3,drive=usbdisk,bootindex=0"
        )
    else:
        storage = (
            f"-drive if=none,id=harddisk,file={image},index=0,format=raw "
            "-device ahci,id=ahci -device ide-hd,bus=ahci.0,drive=harddisk,bootindex=0"
        )
    firmware = shlex.quote(str(ovmf_firmware()))
    return (
        f"{sudo_cmd}qemu-system-x86_64 --display {env('DISPLAY_BACKEND', 'gtk')} -M q35 -bios {firmware} "
        f"-m 8192 -smp {env('SMP', '4')} {kvm_flag} -object rng-builtin,id=rng0 -device virtio-rng-pci,rng=rng0 -device qemu-xhci,id=xhci {storage} "
        "-boot strict=on "
        f"{env('USB_XHCI_DEVICES', '-device usb-kbd,bus=xhci.0,port=1 -device usb-mouse,bus=xhci.0,port=2')} "
        f"-serial file:serial.log -audiodev {env('AUDIO_BACKEND', 'sdl')},id=snd0 "
        f"-device ich9-intel-hda -device {env('HDA_CODEC', 'hda-output')},audiodev=snd0 "
        "-netdev user,id=net0,hostfwd=tcp::2323-:2323 -device e1000,netdev=net0 "
        f"{debug_flag} -monitor stdio"
    )


def run_qemu() -> None:
    (ROOT / "serial.log").unlink(missing_ok=True)
    try:
        command = qemu_cmd()
    except FileNotFoundError as error:
        raise SystemExit(str(error)) from None
    shell(command)


def clean() -> None:
    for rel in ("out", "XJ380.img", "serial.log", "kernel/build_config.h"):
        rm_rf(ROOT / rel)
    print("Removed build files.")


def root_sources() -> tuple[list[Path], list[Path], list[Path]]:
    roots = [ROOT / p for p in ("kernel", "driver", "graphics", "font", "lib")]
    c_files: list[Path] = []
    cpp_files: list[Path] = []
    h_files = list((ROOT / "include").rglob("*.h")) + list((ROOT / "include").rglob("*.hpp"))
    for base in roots:
        c_files.extend(base.rglob("*.c"))
        cpp_files.extend(base.rglob("*.cpp"))
    return sorted(c_files), sorted(cpp_files), sorted(h_files)


def format_sources() -> None:
    c_files, cpp_files, h_files = root_sources()
    for path in c_files + cpp_files + h_files:
        print(f"Formatting {path.relative_to(ROOT)}")
        run(["clang-format", "-i", str(path)])
    print("Formatted all the code ...")


def check_sources() -> None:
    c_files, cpp_files, _ = root_sources()
    nodebug = env_bool("XJ380_NODEBUG_MODE", "0")
    optimized = nodebug or env_bool("XJ380_FINAL_RELEASE_MODE", "0")
    optimization_flag = "-O2" if optimized else "-O0"
    debug_flag = "" if nodebug else "-g"
    c_flags = (
        f"{optimization_flag} {debug_flag} -mno-red-zone -mstackrealign -nostdlib -ffreestanding -fno-builtin "
        "-m64 -fno-stack-protector -fno-exceptions -std=c11 -fshort-wchar -nostdinc "
        "-mno-80387 -I./include"
    ).split()
    cpp_flags = (
        f"{optimization_flag} {debug_flag} -mno-red-zone -mstackrealign -nostdlib -ffreestanding -fno-builtin "
        "-m64 -fno-stack-protector -fno-exceptions -fno-rtti -std=gnu++17 -fshort-wchar "
        "-nostdinc -fno-use-cxa-atexit -fno-threadsafe-statics -mno-80387 "
        "-Wno-int-to-pointer-cast -Wno-macro-redefined -Wno-c11-extensions "
        "-Wno-c99-extensions -Wno-gnu-statement-expression-from-macro-expansion "
        "-I./include -Wno-writable-strings -Wno-c++11-narrowing"
    ).split()
    for path in c_files:
        print(f"Checking C {path.relative_to(ROOT)}")
        run(["clang-tidy", str(path), "--", *c_flags])
    for path in cpp_files:
        print(f"Checking CPP {path.relative_to(ROOT)}")
        run(["clang-tidy", str(path), "--", *cpp_flags])
    print("Checked all the code ...")


def gen_clangd() -> None:
    templates = sorted(ROOT.rglob(".clangd_template"))
    for template in templates:
        out = template.with_name(".clangd")
        out.unlink(missing_ok=True)
    workspace = str(ROOT)
    for template in templates:
        out = template.with_name(".clangd")
        text = template.read_text(encoding="utf-8").replace("${workspaceFolder}", workspace)
        out.write_text("# Generated by Ninja build\n" + text, encoding="utf-8")
        print(f"\033[1;32m[Done]\033[0m {out.relative_to(ROOT)} was generated.")
    print("\033[1;32m[Done]\033[0m .clangd configurations was generated.\n")


def human_size(size: int) -> str:
    value = float(size)
    for unit in ("B", "KB", "MB", "GB", "TB"):
        if value < 1024.0 or unit == "TB":
            return f"{value:.1f} {unit}" if unit != "B" else f"{int(value)} B"
        value /= 1024.0
    return f"{size} B"


def print_size_group(title: str, files: list[Path]) -> None:
    print(f"\n{title}")
    print("-" * 64)
    any_file = False
    for path in files:
        full = ROOT / path
        if not full.is_file():
            print(f"{path.as_posix():42} 未生成")
            continue
        any_file = True
        print(f"{path.as_posix():42} {human_size(full.stat().st_size):>12}")
    if not any_file:
        print("没有已生成的文件。")


def size_report() -> None:
    print("XJ380 构建产物大小")
    print("=" * 64)
    print_size_group("核心", [Path("out/kernel.krl"), Path("out/BOOTX64.efi")])
    print_size_group(
        "主要应用",
        [
            Path("out/shell.elf"),
        ],
    )
    print_size_group("内核模块", [Path("out") / f"{name}.sys" for name in KERNEL_MODULES.MODULE_NAMES])
    print_size_group(
        "镜像 / 安装介质",
        [
            Path("XJ380.img"),
            Path("XJ380.vmdk"),
            Path("XJ380-installer.iso"),
            Path("out/system-payload.pak"),
            Path("out/installer-root.pak"),
        ],
    )


def find_tool(names: list[str]) -> str | None:
    extra_paths = [
        Path("/usr/sbin"),
        Path("/sbin"),
        Path("/usr/local/sbin"),
        Path.home() / ".cargo/bin",
        Path("/snap/bin"),
        Path("/home/leon/.rustup/toolchains/stable-x86_64-unknown-linux-gnu/bin"),
    ]
    for name in names:
        found = shutil.which(name)
        if found:
            return found
        for base in extra_paths:
            candidate = base / name
            if candidate.exists() and os.access(candidate, os.X_OK):
                return str(candidate)
    return None


def env_tool(name: str, default: str) -> str:
    value = env(name, default).strip()
    if not value:
        return default
    return value.split()[0]


def check_required_tool(
    missing: list[tuple[str, str, str]],
    display: str,
    aliases: list[str],
    purpose: str,
    hint: str,
) -> str | None:
    found = find_tool(aliases)
    if found:
        print(f"[OK]   {display:28} {found}")
        return found

    print(f"[缺失] {display:28} {purpose}")
    missing.append((display, purpose, hint))
    return None


def check_tools() -> None:
    filesystem = vdisk_filesystem()
    missing: list[tuple[str, str, str]] = []
    prefix = env("COMPILER_PREFIX", "")
    print("XJ380 Ninja 构建工具检查")
    print("=" * 64)

    check_required_tool(missing, "clang", [env_tool("CC", prefix + "clang"), "clang"],
                        "编译内核 C/ASM 和部分模块", "sudo apt install clang")
    check_required_tool(missing, "clang++", [env_tool("CPP", prefix + "clang++"), "clang++"],
                        "编译内核 C++ 和模块", "sudo apt install clang")
    check_required_tool(missing, "g++", [env_tool("CXX", "g++"), "g++"], "编译用户态 C++",
                        "sudo apt install g++")
    check_required_tool(missing, "ld", [env_tool("LD", prefix + "ld"), "ld"], "链接内核和用户态 ELF",
                        "sudo apt install binutils")
    check_required_tool(missing, "ld.lld", ["ld.lld", "lld"], "提供 LLVM lld 链接器，避免 CI/本地缺 lld 后分散失败",
                        "sudo apt install lld")
    check_required_tool(missing, "objcopy", [env_tool("OBJC", prefix + "objcopy"), "objcopy"],
                        "打包内置二进制资源", "sudo apt install binutils")
    check_required_tool(missing, "nasm", [env_tool("NASM", prefix + "nasm"), "nasm"], "编译 NASM 汇编",
                        "sudo apt install nasm")
    rustc = check_required_tool(missing, "rustc", [env_tool("RUSTC", "rustc"), "rustc"],
                                "编译 Rust no_std 用户态应用", "rustup toolchain install stable")
    check_required_tool(missing, "x86_64-w64-mingw32-gcc", ["x86_64-w64-mingw32-gcc"], "编译 UEFI bootloader",
                        "sudo apt install gcc-mingw-w64-x86-64")
    check_required_tool(missing, "python3", ["python3"], "生成 Ninja 和打包 installer payload",
                        "sudo apt install python3")
    check_required_tool(missing, "ninja", ["ninja", "ninja-build"], "执行 Ninja 构建",
                        "sudo apt install ninja-build")
    check_required_tool(missing, "mcopy", ["mcopy"], "写入 FAT 磁盘镜像", "sudo apt install mtools")
    check_required_tool(missing, "sgdisk", ["sgdisk"], "创建 GPT/EFI 分区", "sudo apt install gdisk")
    check_required_tool(missing, "mkfs.vfat", ["mkfs.vfat"], "格式化 FAT32 EFI 分区",
                        "sudo apt install dosfstools")
    if filesystem == "ext4":
        check_required_tool(missing, "mke2fs", ["mke2fs"], "创建并填充 ext4 系统分区", "sudo apt install e2fsprogs")
        check_required_tool(missing, "e2fsck", ["e2fsck"], "校验 ext4 系统分区", "sudo apt install e2fsprogs")
        check_required_tool(missing, "debugfs", ["debugfs"], "核对 ext4 根分区内核与引导绑定", "sudo apt install e2fsprogs")
    check_required_tool(missing, "qemu-system-x86_64", ["qemu-system-x86_64"], "运行 XJ380 / installer",
                        "sudo apt install qemu-system-x86")
    check_required_tool(missing, "qemu-img", ["qemu-img"], "生成 VMDK 镜像", "sudo apt install qemu-utils")
    check_required_tool(missing, "xorriso", ["xorriso"], "生成 UEFI 安装 ISO", "sudo apt install xorriso")

    if rustc:
        rust_target = env("RUST_TARGET", "x86_64-unknown-none")
        libdir = env("RUST_TARGET_LIBDIR", "")
        if not libdir:
            libdir = capture([rustc, "--print", "target-libdir", "--target", rust_target])
        rust_libs_ok = False
        if libdir:
            rust_libs_ok = bool(list(Path(libdir).glob("libcore-*.rlib"))) and bool(
                list(Path(libdir).glob("libcompiler_builtins-*.rlib"))
            )
        if rust_libs_ok:
            print(f"[OK]   rust target {rust_target:14} {libdir}")
        else:
            print(f"[缺失] rust target {rust_target:14} 编译 Rust no_std 用户态应用需要该目标")
            missing.append((f"rust target {rust_target}", "缺少 libcore/libcompiler_builtins",
                            f"rustup target add {rust_target} 或设置 RUST_TARGET_LIBDIR"))

    if missing:
        print("\n缺失工具和建议安装命令：")
        for display, purpose, hint in missing:
            print(f"- {display}: {purpose}；建议：{hint}")
        raise SystemExit(1)

    print("\n所有关键工具都已找到。")


def graph() -> None:
    ninja = find_tool(["ninja", "ninja-build"])
    if not ninja:
        print("缺少 ninja，无法输出构建图。建议：sudo apt install ninja-build", file=sys.stderr)
        raise SystemExit(1)

    out_dir = ROOT / "out"
    out_dir.mkdir(parents=True, exist_ok=True)
    dot_path = out_dir / "build-graph.dot"
    targets = env("NINJA_GRAPH_TARGETS", "all vdisk installer.iso").split()
    with dot_path.open("w", encoding="utf-8") as f:
        subprocess.run([ninja, "-t", "graph", *targets], cwd=str(ROOT), stdout=f, check=True)

    print(f"已输出 Ninja 构建图: {dot_path.relative_to(ROOT)}")
    dot = find_tool(["dot"])
    if dot:
        svg_path = out_dir / "build-graph.svg"
        subprocess.run([dot, "-Tsvg", str(dot_path), "-o", str(svg_path)], cwd=str(ROOT), check=True)
        print(f"已输出 SVG 构建图: {svg_path.relative_to(ROOT)}")
    else:
        print("未找到 graphviz dot，跳过 SVG。需要 SVG 可安装：sudo apt install graphviz")


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("command")
    parser.add_argument("--fs", type=str.lower, choices=("fat32", "ext4"),
                        help="system filesystem for vdisk/complete (or VDISK_FS; default: ext4 with FAT32 ESP)")
    parser.add_argument("--image", type=Path, help="output for vdisk/complete (or VDISK_IMAGE)")
    parser.add_argument("--installer-fs", choices=("ext4",),
                        help="filesystem for installer-system-stage (or INSTALLER_FS)")
    args = parser.parse_args()
    if (args.fs or args.image) and args.command not in ("vdisk", "complete"):
        parser.error("--fs and --image apply only to vdisk and complete")
    if args.installer_fs and args.command != "installer-system-stage":
        parser.error("--installer-fs applies only to installer-system-stage")

    commands = {
        "prepare": prepare,
        "installer-prepare": installer_prepare,
        "stage-selfhost-user": lambda: stage_selfhost_user(Path(env("VDISK_ROOT", f"/tmp/xj380-vdisk-{os.getuid()}/XJ380"))),
        "stage-linux-compat": lambda: stage_linux_compat(Path(env("VDISK_ROOT", f"/tmp/xj380-vdisk-{os.getuid()}/XJ380"))),
        "vdisk": lambda: vdisk(complete=False, filesystem=args.fs, image_path=args.image),
        "complete": lambda: vdisk(complete=True, filesystem=args.fs, image_path=args.image),
        "installer-system-stage": lambda: installer_system_stage(filesystem=args.installer_fs),
        "installer-root-stage": installer_root_stage,
        "installer-iso": installer_iso,
        "vmdk": vmdk,
        "run": run_qemu,
        "clean": clean,
        "format": format_sources,
        "check": check_sources,
        "gen-clangd": gen_clangd,
        "size": size_report,
        "check-tools": check_tools,
        "graph": graph,
    }
    try:
        commands[args.command]()
    except KeyError:
        parser.error(f"unknown command: {args.command}")


if __name__ == "__main__":
    main()
