<!-- SPDX-License-Identifier: Apache-2.0 -->
# OpenXJ380 system configuration

`/config` stores native, system-wide OpenXJ380 configuration. It is an ordinary
directory on the mounted system root, and is required in newly staged system
images and installer temporary roots. This guide is installed as
`/config/README.md`.

Use a component-specific subdirectory, such as `/config/<component>/`, for new
native global settings. Keep user preferences in the corresponding user
directory. Store temporary files, logs, caches, and other changing runtime data
outside `/config`.

`/etc` remains available for Linux/POSIX compatibility and package configuration.
`/system/config` remains available to existing components that already use that
path. These directories are separate: there is no automatic alias, fallback,
or migration between them.

The Intel Wireless-AC 8260 driver reads its private WPA2-Personal profile from
`/config/network/wifi.conf` during module startup. An administrator can provision
the file on the system volume before boot, or the authorized Control Center can
save or remove it after a successful connection. Ordinary applications cannot
read or modify it. It contains one `ssid=` line (up to 32 bytes) and one `psk=` line
(an 8–63 byte passphrase or a 64-digit hexadecimal PMK), and is limited to 128
bytes. The profile is stored as plain text on the system volume. AX200 and
AX210 are detected but do not yet have working transports. See `docs/WIFI.md`
for pinned firmware and hardware acceptance steps.

Rebuilding an image installs the current directory layout and guide into that
new image. It does not migrate configuration in an existing installation.
