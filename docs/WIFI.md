<!-- SPDX-License-Identifier: Apache-2.0 -->
# Intel Wi-Fi

`wifi.sys` is a loadable kernel module and registers supported adapters with
the existing XNet network-device interface. On Intel Wireless-AC 8260 it
downloads the pinned API 36 firmware, initializes the radio, performs a
passive scan, and can join a WPA2-Personal network with CCMP unicast. The
station can receive either CCMP or TKIP broadcast and multicast traffic,
depending on what the access point advertises. After the WPA2 four-way
handshake authorizes the station, XNet handles IPv4 DHCP, DNS, TCP, and UDP
through its normal network backend.

The current hardware transport and station implementation support Wireless-AC
8260 PCI IDs `8086:24f3` and `8086:24f4` (subject to subsystem identification).
AX200 (`8086:2723`) and AX210 (`8086:2725`) are recognized, but their device
transports and station support are not implemented yet. The pinned AX firmware
metadata is for future work and does not mean those cards are usable today.

## Firmware and image

The driver requires the exact firmware listed in
[`kmod/wifi/firmware-pins.json`](../kmod/wifi/firmware-pins.json):
`iwlwifi-8000C-36.ucode` (2,428,004 bytes,
SHA-256 `a830767818a47b5c51ae3a763fa7a65b03703ce38d3ef5918d8cd7ba82859c64`).
Firmware is optional at build time; without it the module loads but cannot
initialize the adapter. To include it in a new image, obtain the pinned file
and its matching `LICENCE.iwlwifi_firmware` from the Intel firmware release,
then build with:

```sh
IWLWIFI_FIRMWARE_DIR=/absolute/path/to/firmware ./ninja -f build.ninja vdisk
```

Staging verifies the pinned size and hash, installs the binary under
`/system/firmware/iwlwifi/`, and copies its license and driver notices under
`/system/licenses/iwlwifi/`. The Intel firmware license has its own terms;
review them before redistributing an image that includes the optional binary.

## Interactive Wi-Fi and boot profile

The XNet Wi-Fi control API reports the latest scan and radio status. Clients
can scan, select a BSSID from that scan, and connect or disconnect at runtime
with ChangeSettings permission. XJ380 exposes these controls in Control Center
→ Network, before the existing IP settings. The password dialog includes an
automatic-connection checkbox. When selected, the driver saves the SSID and
derived PMK only after WPA2 authorization succeeds. Clearing the checkbox
disables the saved profile after the new connection succeeds. Writable ext4
volumes store it in `/config/network/wifi.conf` with mode `0600`. Writable
FAT32 volumes alternate between `/config/network/wifi.0.cfg` and `wifi.1.cfg`
and check each record before using it. The checkbox is preselected only when
the selected SSID matches the saved profile. Manual
credentials are otherwise kept in memory for one connection attempt.
A successful manual command replaces automatic retries for the rest of the boot.

At module startup the driver reads the saved profile. On FAT32 it reads a
manually supplied `/config/network/wifi.conf` when there are no FAT32 records.
For a newly built image, create a profile outside the repository and
pass its path to image staging. The default system volume is ext4, and staging
writes the profile with mode `0600` so ordinary accounts cannot read it. Do not
use a FAT32 system volume for a profile containing a real password because
FAT32 does not preserve Unix file permissions.

```text
ssid=YourNetworkName
psk=YourWPA2Passphrase
```

Keep that file private on the host, then build the image with:

```sh
IWLWIFI_PROFILE_FILE=/absolute/path/to/wifi.conf \
IWLWIFI_FIRMWARE_DIR=/absolute/path/to/firmware \
./ninja -f build.ninja vdisk
```

`IWLWIFI_PROFILE_FILE` is optional; without it the image contains no Wi-Fi
credentials. `IWLWIFI_FIRMWARE_DIR` must contain the pinned firmware and its
license. The profile is validated during staging, copied to
`/config/network/wifi.conf`, and never printed by the build tools. For an
existing installation, copy the same file into `/config/network/wifi.conf`
using an administrator-controlled ext4 workflow and set its permissions to
`0600` before booting.

`ssid` is the exact SSID, up to 32 bytes. `psk` is an 8–63 byte WPA2
passphrase or exactly 64 hexadecimal digits representing the PMK. The file is
limited to 128 bytes; use one `ssid=` line and one `psk=` line, with an
optional final newline. The station selects WPA2 PSK and CCMP for pairwise
traffic on mixed WPA/WPA2 networks that offer those suites. Open networks,
WPA1, TKIP for pairwise traffic, WPA3, enterprise authentication, and required
Protected Management Frames are not supported. XJ380 restricts application
access to these files. FAT32 has no Unix file permissions, so another system
that mounts the USB drive can read the stored PMK.

With a configured profile, the driver scans and retries association after
failures. The first successful scan is available as a snapshot at `/dev/wifi0`; it contains
BSSID, channel, signal level, security type, and escaped SSID. The station
becomes the selected network interface after WPA2 authorization. DHCP and DNS
then use XNet's regular configuration and lease handling. If no profile is
present, the driver performs a scan and waits for an interactive connection.
Disconnect before rescanning; while connected, you can select another access
point from the last scan.

## Bring-up and acceptance

On a machine with an 8260, modules enabled, and the pinned firmware installed,
check the serial log for `runtime PHY ready`, a completed scan, and
`WPA2 port authorized`. Inspect `/dev/wifi0` to confirm the target access point
appears. Connect using the control API (or boot with a configured profile).
Then verify the Wi-Fi interface obtained an IPv4 address and DNS works.
For the internet acceptance test, disconnect Ethernet and use the browser or
`httpget` to fetch an HTTPS page. Confirm the
active interface is Wi-Fi and that DNS resolution and the HTTPS request both
complete without the wired interface.

The host test suite exercises firmware transfer, PCIe operations, scanning,
association, WPA2, CCMP and TKIP group receive, replay handling, and XNet packet I/O. QEMU network tests
use a wired emulated adapter and local loopback peers; they do not emulate an
8260 radio or prove an over-the-air connection. A physical 8260 test is still
required to claim the internet acceptance test above.
