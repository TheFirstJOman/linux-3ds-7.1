# Nintendo 3DS Wi-Fi (AR6014)

**Status: experimental, with functional Wi-Fi bring-up demonstrated on one Nacre Nintendo 3DS running Linux 7.1 / Buildroot.** The hardware test documented below covers AR6014 initialization, association, DHCP-provided network configuration, and successful IPv4/DNS traffic across clean reboots. It does not establish compatibility with every 3DS model, kernel build, access point, or distribution.

The Nintendo 3DS uses an Atheros AR6014 wireless device. This branch requires **two separate files extracted from your own console**:

| File | Runtime location | Requirement |
|---|---|---|
| `fw-ar6014.bin` | `/lib/firmware/ath6k/AR6014/hw1.0/fw-ar6014.bin` | AR6014 firmware container beginning with `AR6014FW` |
| `database.bin` | `/lib/firmware/database.bin` | Exactly 488 bytes |

The extra `database.bin` is a fork-specific requirement. Do not follow older instructions that install only `fw-ar6014.bin`.

## 1. Extract the firmware from your own 3DS

Do not download or redistribute someone else's console firmware. The extraction process uses the NWM system application from your own console.

1. Download the [3DS-Linux GodMode9 script](https://3dslinux.org/files/wifi_fw.gm9).
2. Copy `wifi_fw.gm9` to the SD card's `/gm9/scripts/` directory.
3. Power off the 3DS. Hold **START**, press Power, then choose **GodMode9** in the Luma3DS chainloader.
4. In GodMode9, press **HOME**, choose **Scripts...**, then run **wifi_fw**.
5. Let the script finish, then power off with **R + START** and put the SD card back in your computer.
6. Locate the generated `wifi_fw.app`. In the tested project setup this file appeared at the SD card root (`/wifi_fw.app`). If the script reports or writes a different location, use that actual path.

The upstream installation guide documents the GodMode9 flow at [3DS-Linux Installation Guide](https://3dslinux.org/installguide/). The file `wifi_fw.app` is an input dump, not a Linux firmware file.

## 2. Build both Linux firmware files

Use Python 3.8.10 or newer on the host. From the root of this repository, run:

```sh
python3 nintendo3ds/wifi/extract_wifi.py "/path/to/wifi_fw.app" \
  --output "$PWD/nintendo3ds/wifi/fw-ar6014.bin" \
  --dump-components "$PWD/nintendo3ds/wifi/wifi-components"
```

Replace `/path/to/wifi_fw.app` with the actual path to the file from the SD card.

The extractor writes:

- `nintendo3ds/wifi/fw-ar6014.bin`: the four-step `AR6014FW` upload container consumed by the driver.
- `nintendo3ds/wifi/wifi-components/database.bin`: the 488-byte platform dataset requested separately by the driver.
- Other extracted NWM components under `nintendo3ds/wifi/wifi-components/`, useful for diagnostics.

The extractor deliberately fails if it cannot identify a complete NWM layout containing the required 488-byte dataset. Do not install partial output.

Verify the two required files before continuing:

```sh
python3 - <<'PY'
from pathlib import Path

firmware = Path("nintendo3ds/wifi/fw-ar6014.bin")
database = Path("nintendo3ds/wifi/wifi-components/database.bin")

assert firmware.is_file() and firmware.stat().st_size > 16, "fw-ar6014.bin is missing or empty"
assert firmware.read_bytes()[:8] == b"AR6014FW", "unexpected AR6014 firmware container header"
assert database.is_file() and database.stat().st_size == 488, "database.bin must be exactly 488 bytes"

print(f"fw-ar6014.bin: {firmware.stat().st_size} bytes")
print(f"database.bin: {database.stat().st_size} bytes")
PY

shasum -a 256 nintendo3ds/wifi/fw-ar6014.bin \
  nintendo3ds/wifi/wifi-components/database.bin
```

Keep these files local. The repository contains the extraction utility and configuration example, not Nintendo firmware or personal console dumps.

## 3. Install both files into a Linux root filesystem

For a generic target root filesystem mounted on the host, install the two runtime files at their exact firmware lookup paths:

```sh
ROOTFS="/path/to/mounted-rootfs"

mkdir -p "$ROOTFS/lib/firmware/ath6kl/AR6014/hw1.0"
install -m 0644 nintendo3ds/wifi/fw-ar6014.bin \
  "$ROOTFS/lib/firmware/ath6kl/AR6014/hw1.0/fw-ar6014.bin"
install -m 0644 nintendo3ds/wifi/wifi-components/database.bin \
  "$ROOTFS/lib/firmware/database.bin"

sync
```

Check both files before booting:

```sh
ls -l "$ROOTFS/lib/firmware/database.bin"
ls -l "$ROOTFS/lib/firmware/ath6kl/AR6014/hw1.0/fw-ar6014.bin"
wc -c "$ROOTFS/lib/firmware/database.bin"
```

The `wc -c` result must be `488`. The firmware container must be present in the exact AR6014 subdirectory shown above.

### 3.1 Nacre Buildroot image: persistent boot staging (hardware-tested)

The tested Nacre image is a custom Buildroot system, not the Void/runit image described in some older 3DS-Linux instructions. On the tested root filesystem, `/lib` and `/usr/lib` are **separate directories**, not symlinks. Installing only under `/lib/firmware` is not sufficient for the existing Nacre boot staging script.

The persistent source files on Nacre belong here:

```text
/usr/lib/firmware/ath6k/AR6014/hw1.0/fw-ar6014.bin
/usr/lib/firmware/database.bin
```

The active `/etc/init.d/S09firmware` stages them into the kernel runtime lookup locations under `/lib/firmware`. The startup script must stage **both** files and validate the dataset size. The tested script is:

```sh
#!/bin/sh

SRC="/usr/lib/firmware/ath6k/AR6014/hw1.0"
DB_SRC="/usr/lib/firmware/database.bin"
DST="/lib/firmware/ath6k/AR6014/hw1.0"
DB_DST="/lib/firmware/database.bin"

case "$1" in
    start)
        if [ ! -s "$SRC/fw-ar6014.bin" ]; then
            echo "S09firmware: AR6014 firmware missing!"
            exit 1
        fi

        if [ ! -s "$DB_SRC" ]; then
            echo "S09firmware: database.bin missing!"
            exit 1
        fi

        DB_SIZE="$(wc -c < "$DB_SRC" | tr -d ' ')"
        if [ "$DB_SIZE" != "488" ]; then
            echo "S09firmware: database.bin must be 488 bytes!"
            exit 1
        fi

        mkdir -p "$DST" || exit 1
        cp -f "$SRC/fw-ar6014.bin" "$DST/fw-ar6014.bin" || exit 1
        cp -f "$DB_SRC" "$DB_DST" || exit 1

        chmod 0644 "$DST/fw-ar6014.bin" "$DB_DST"

        cmp -s "$SRC/fw-ar6014.bin" "$DST/fw-ar6014.bin" || exit 1
        cmp -s "$DB_SRC" "$DB_DST" || exit 1

        echo "S09firmware: AR6014 firmware and database staged."
        ;;
    stop)
        ;;
    *)
        echo "Usage: $0 {start|stop}"
        exit 2
        ;;
esac

exit 0
```

On the tested image, `/etc/init.d/rcS` runs `/etc/init.d/S??*` in lexical/numeric order. `S09firmware` therefore stages both files before `S40wifi` loads the wireless modules. The tested `S40wifi` script:

- Loads `ath6kl_core.ko` and `ath6kl_sdio.ko` if they are not already loaded.
- Waits for `wlan0`, then brings it up.
- Starts `/usr/sbin/wpa_supplicant` with `-D nl80211` and `/etc/wpa_supplicant.conf`.
- Starts BusyBox `udhcpc` using `/usr/share/udhcpc/default.script`.

The tested Nacre configuration file is `/etc/wpa_supplicant.conf` with mode `0600`. Do not publish its contents or commit credentials.

**Important init-script backup rule:** this `rcS` loop executes regular files matching `/etc/init.d/S??*`. Do not leave executable backups named like `S09firmware.pre-*` in `/etc/init.d`; the loop will execute them at boot. Store backups outside that directory, for example under `/root/nacre-init-backups/`.

A live Nacre install can stage files from the SD card's FAT32 partition as follows (adjust the device and mount point if they differ):

```sh
mkdir -p /mnt/3ds-sd
mount -t vfat -o ro /dev/mmcblk0p1 /mnt/3ds-sd

mkdir -p /usr/lib/firmware/ath6k/AR6014/hw1.0
cp /mnt/3ds-sd/nacre-firmware/fw-ar6014.bin \
  /usr/lib/firmware/ath6k/AR6014/hw1.0/fw-ar6014.bin
cp /mnt/3ds-sd/nacre-firmware/database.bin \
  /usr/lib/firmware/database.bin

chmod 0644 \
  /usr/lib/firmware/ath6k/AR6014/hw1.0/fw-ar6014.bin \
  /usr/lib/firmware/database.bin
```

Update `/etc/init.d/S09firmware` to the tested script above, move any executable `S09firmware.pre-*` backups out of `/etc/init.d`, and reboot. Verify that source and runtime copies have matching hashes after boot.

## 4. Configure WPA-PSK

For the generic configuration example, install the version-controlled template into the target root filesystem and edit it locally:

```sh
ROOTFS="/path/to/mounted-rootfs"
mkdir -p "$ROOTFS/etc"
install -m 0600 nintendo3ds/wifi/wpa_supplicant.conf.example \
  "$ROOTFS/etc/wpa_supplicant.conf"
```

Replace `YOUR_WIFI_SSID` and `YOUR_WIFI_PASSWORD` in the target's WPA configuration. Protect the file because it contains the network password:

```sh
chmod 600 "$ROOTFS/etc/wpa_supplicant.conf"
```

The example is for WPA-Personal with a pre-shared key. Start testing with a visible WPA2-Personal network. For a hidden SSID, uncomment `scan_ssid=1` inside the `network={...}` block. Do not commit a populated configuration file.

For the tested Nacre Buildroot image, the active configuration path is `/etc/wpa_supplicant.conf`. Its `S40wifi` startup script launches `wpa_supplicant`; do not start a second supplicant manually while the boot-managed process is running.

## 5. Bring up the interface and obtain an address

First identify the interface name. Do not assume it is `wlan0`:

```sh
ip link show
iw dev
dmesg | grep -Ei 'ath6kl|AR6014|firmware|sdio'
```

For manual testing on a system that does not already manage Wi-Fi, set `IFACE` to the wireless interface name shown by the system:

```sh
IFACE="wlan0"
ip link set dev "$IFACE" up
mkdir -p /var/run/wpa_supplicant
wpa_supplicant -B -D nl80211 -i "$IFACE" \
  -c /etc/wpa_supplicant.conf
```

On the tested Nacre Buildroot image, `S40wifi` already starts this process and BusyBox `udhcpc`. Do not run duplicate supplicant or DHCP clients.

When `wpa_cli` is installed, `wpa_cli -i "$IFACE" status` can report `wpa_state=COMPLETED`. The tested Nacre image did not include `wpa_cli`, so the hardware validation used the reported AP association, interface/IP state, packet counters, and end-to-end traffic instead.

A scan can normally be requested with:

```sh
wpa_cli -i "$IFACE" scan
wpa_cli -i "$IFACE" scan_results
```

A DHCP client is required if the interface has no address. The tested Nacre image uses BusyBox `udhcpc`; other images may use `dhcpcd`. Do not run multiple DHCP clients against the same interface.

Check the address, route, DNS, and connectivity:

```sh
ip addr show dev "$IFACE"
ip route
cat /etc/resolv.conf
ping -c 3 1.1.1.1
ping -c 3 example.com
```

A successful ping to an IP address confirms basic IP connectivity. A successful hostname ping also confirms DNS resolution.

### Alternative: Void Linux / runit images

This is an alternative for a Void-based root filesystem, **not the startup method used by the tested Nacre Buildroot image**. Void Linux images commonly use runit services for `wpa_supplicant` and `dhcpcd`. Check whether the services exist and are already enabled before creating links:

```sh
ls -ld /etc/sv/wpa_supplicant /etc/sv/dhcpcd 2>/dev/null
ls -l /var/service/wpa_supplicant /var/service/dhcpcd 2>/dev/null
```

If present but not enabled, create the service links (skip any link that already exists):

```sh
[ -e /var/service/wpa_supplicant ] || ln -s /etc/sv/wpa_supplicant /var/service/
[ -e /var/service/dhcpcd ] || ln -s /etc/sv/dhcpcd /var/service/
```

Review `/etc/sv/wpa_supplicant/conf` and set `WPA_INTERFACE` to the interface name if the service should bind only to that interface. Do not leave a manually started `wpa_supplicant` running alongside the service. Void references: [Wireless Networking](https://docs.voidlinux.org/config/network/index.html) and [wpa_supplicant](https://docs.voidlinux.org/config/network/wpa_supplicant.html).

## Troubleshooting

| Symptom | What to check |
|---|---|
| No wireless interface appears | Inspect `dmesg` for `ath6kl`, AR6014, SDIO, and firmware errors. Confirm the kernel was built with AR6014 `ath6kl_sdio` support. |
| Firmware request fails | Confirm `fw-ar6014.bin` is under `/lib/firmware/ath6kl/AR6014/hw1.0/` and `database.bin` is under `/lib/firmware/`. On Nacre Buildroot, also confirm both source files are under `/usr/lib/firmware/` and `S09firmware` stages them before `S40wifi`. |
| Dataset size mismatch | Re-run the extractor and confirm `database.bin` is exactly 488 bytes. Do not use a file from another device or a partial NWM extraction. |
| Interface exists but scan finds nothing | Bring the interface up, check for rfkill blocks if `rfkill` is available, and test with a nearby visible WPA2-Personal access point. |
| `iw dev wlan0 link` prints association details, then returns `Connection timed out (-110)` | On the tested Nacre build, this management query intermittently reported the connected AP and frequency before timing out. Internet traffic continued to work. Treat this as an outstanding driver/control-path issue; do not infer that all data traffic is broken from this query alone. |
| `regulatory.db` cannot be loaded | The tested image logged `Direct firmware load for regulatory.db failed with error -2` and `cfg80211: failed to load regulatory.db`. Basic 2.4 GHz connectivity still worked, but regulatory database packaging/configuration remains unresolved. |
| WPA association does not complete | Recheck SSID/password and AP security mode. Run `wpa_supplicant -dd -D nl80211 -i "$IFACE" -c /etc/wpa_supplicant.conf` in the foreground only after stopping the boot-managed instance. |
| WPA completes but there is no IP address | Check whether the image's DHCP client is installed and running for the interface. Inspect `ip addr` and `ip route`. |
| Ping by IP works but hostname fails | Association and routing may be fine; inspect DNS configuration and the DHCP-provided resolver. |

Useful diagnostics:

```sh
dmesg | grep -Ei 'ath6kl|AR6014|firmware|sdio|wlan'
ip link show
ip addr show
ip route
cat /etc/resolv.conf
```

## Hardware validation record

The following results were captured on one physical Nintendo 3DS running the Nacre Buildroot image with Linux `7.1.0-g8e608591ec20-dirty` (`armv6l`). The firmware was extracted from that console's own `wifi_fw.app` using the repository extractor.

### Extraction

The real NWM image was recognized as a Nintendo 3DS CXI image. Its NWM `.code` region was 327,680 bytes; the firmware pool was found at offset `0x98E8`. The extractor identified `stub_data` (56 bytes), `stub_code` (790 bytes), `main_type1` (4,051 bytes), `main_type4` (41,043 bytes), `database` (488 bytes), and `main_type5` (30,966 bytes).

It generated:

| Output | Size | SHA-256 for this local extraction |
|---|---:|---|
| `fw-ar6014.bin` | 4,961 bytes | `4eff315779bb0876f7a9460c998571ca8fdf107209a12a7b213c9c48d1c16f18` |
| `database.bin` | 488 bytes | `58da8ad2fea337e962d372f63fba639ec4b2bc9c6d5d812e00fa920304d59e03` |

These checksums identify the specific local extraction used for this test; other consoles or firmware revisions may produce different files.

### Device and boot

- SDIO card detected as `mmc1:0001`; SDIO ID reported `0271:0201`.
- `ath6kl_sdio` bound to the SDIO device; `ath6kl_core` and `ath6kl_sdio` were loaded.
- Kernel log reported `AR6014: EEPROM ready` and `ar6014 hw 1.0 sdio fw 2.3.0.179 api 1`.
- `wlan0` and `phy0` were registered; the PHY reported 2.4 GHz frequencies and managed mode.
- On the tested Buildroot rootfs, `/lib` and `/usr/lib` were separate directories. `S09firmware` was updated to stage both files; executable backup scripts were moved out of `/etc/init.d` because `rcS` executes `/etc/init.d/S??*`.
- After reboot, the source and runtime firmware files had matching SHA-256 hashes. `wpa_supplicant` and BusyBox `udhcpc` were running.

The boot log and successful connectivity tests establish the working configuration after the corrected staging sequence. The captured logs do not include a dedicated `request_firmware()` success message for each filename, so the exact return of each individual firmware request was not independently traced.

### Network functionality

- `wlan0` associated with a 2.4 GHz access point; `iw dev wlan0 link` reported frequency 2462 MHz (channel 11).
- The same `iw` query sometimes printed association information and then returned `Connection timed out (-110)`. This remains unresolved.
- DHCP configuration included IPv4, dynamic IPv6, a default route, and DNS resolvers.
- Gateway ping: 3/3 replies, 0% loss.
- Public IP ping to `1.1.1.1`: 3/3 replies, 0% loss.
- Hostname ping to `example.com`: 3/3 replies, 0% loss.
- Interface counters showed RX and TX traffic with zero RX and TX errors in the captured sample.
- After reboot, public IP ping and hostname ping again each returned 3/3 replies with 0% loss.

### Outstanding items

- Investigate the `iw` control-query timeout (`-110`) despite successful data traffic.
- Package or configure `regulatory.db`; the current image logs a failed lookup. The issue did not prevent the tested 2.4 GHz connection, but it should not be ignored.
- Capture explicit firmware request/load return status if additional driver instrumentation is added.
- Capture `wpa_state=COMPLETED` when `wpa_cli` is included, or add an equivalent supported status check.
- Add an automated or release-image-level test for the Nacre `S09firmware` / `S40wifi` boot path.

The documented result is a successful functional bring-up on one physical device/configuration, not a stable release or a guarantee of compatibility across hardware and access points.

The extraction steps follow the [3DS-Linux installation guide](https://3dslinux.org/installguide/). The firmware files are intentionally not distributed here.
