# XJ380 Distribution Licenses

This file defines the license material that must accompany an XJ380 source or
binary distribution. The command-line image installs the repository notices at
`/usr/share/doc/xj380/licenses`.

## Source and CLI image components

| Component | License | Source location | Image location |
| --- | --- | --- | --- |
| Jitterentropy 3.7.0 | BSD-3-Clause | `licenses/jitterentropy.txt` and `third_party/jitterentropy/PROVENANCE.md` | `/system/licenses/jitterentropy.txt` |
| uACPI 7.0.0 | MIT | `third_party/uacpi/LICENSE`; `third_party/uacpi/SOURCE.json` | `/system/licenses/third-party/uacpi/` |
| XJ380 project | Apache-2.0 | `LICENSE` | `LICENSE` |
| Native first-party ext4 driver, journaled mutation core, offline formatter and fresh-volume factory build/readback | Apache-2.0 | `driver/fs/ext4/PROVENANCE.md`; `driver/fs/ext4/SOURCE.json`; `kernel/installer/` | `/system/licenses/native-ext4/` |
| NTFS P3 reader and bounded native metadata writer with Uinxed/DiscUtils attribution | Apache-2.0 AND MIT | `driver/fs/ntfs/PROVENANCE.md`; `driver/fs/ntfs/SOURCE.json`; `driver/fs/ntfs/REFERENCES.json` | `/system/licenses/native-ntfs/` |
| FatFs | ChaN permissive license | `driver/fs/fatfs/ff.cpp` | `fatfs.txt` |
| lwIP | BSD-style | compiled files under `kmod/netserver/lwip/` | `lwip-notice-full.txt` |
| Intel iwlwifi and OpenBSD iwm driver adaptations | BSD-3-Clause AND ISC | `kmod/wifi/NOTICE`; `kmod/wifi/NOTICE.iwm`; `kmod/wifi/upstream/SOURCE.json` | `/system/licenses/iwlwifi/` |
| Intel Wi-Fi device firmware | Intel firmware license | `kmod/wifi/firmware-pins.json`; fetched separately | `/system/licenses/iwlwifi/LICENCE.iwlwifi_firmware` |
| musl ELF definitions | MIT | `include/elf.h`; `third_party/musl-elf` | `musl-elf.txt`; `third-party compliance bundle` |
| Rust alloc/compiler_builtins archive | Apache-2.0 OR MIT | `liballoc-x86_64.a`; `third_party/rust-runtime` | `liballoc.txt`; `third-party compliance bundle` |
| talc allocator | MIT | `liballoc-x86_64.a`; `third_party/talc` | `third-party compliance bundle` |
| Linux UAPI ioctl definitions | GPL-2.0 WITH Linux-syscall-note | `include/ioctl.h`; `third_party/linux-uapi` | `third-party compliance bundle` |
| libutf | MIT | `kernel/utflib.cpp`; `include/proto.hpp`; `third_party/libutf` | `third-party compliance bundle` |
| XJ380 project notices | Project notice | `THIRD_PARTY_NOTICES.md` | `THIRD_PARTY_NOTICES.md` |
| MikanOS hankaku font | Apache-2.0 | `third_party/mikanos-hankaku`; `font/hankaku.bin` | `third-party compliance bundle` |
| MikanOS-derived framebuffer header | Apache-2.0 for derived portions | `include/efi/fbc.h`; `third_party/mikanos-hankaku/SOURCE.md` | `third-party compliance bundle` |

## Retained Linux compatibility payload

`complete` keeps its historical Linux compatibility and XBPS staging behavior.
The final image must add the exact license text, package version, source URL,
and any required source offer for every binary copied or installed by that
path:

| Component family | Required material | Image location |
| --- | --- | --- |
| musl | MIT license and matching source provenance | `musl/` |
| GCC runtime and glibc loader | GPL/LGPL notices plus matching source offer | `gcc-runtime/`, `glibc-runtime/` |
| BusyBox | GPL-2.0 license and complete corresponding source offer | `busybox/` |
| Fastfetch | Exact upstream license for the packaged release | `fastfetch/` |
| XBPS and Void packages | Per-package licenses, versions, repositories, and source obligations | `xbps/`, `void-packages/` |

## Release rule

Do not ship a `complete` image until the external binary inputs have been
resolved to exact versions and their license/source material has been copied
to the paths above. `THIRD_PARTY_NOTICES.md` alone is not sufficient.
