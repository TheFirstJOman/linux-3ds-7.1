# Nacre AR6014 Wi-Fi hardware validation

**Result: functional Wi-Fi bring-up demonstrated on one physical Nintendo 3DS.** This is a single-device test record, not a general compatibility guarantee or stable release declaration.

## Test platform

- Nacre custom Buildroot image.
- Linux `7.1.0-g8e608591ec20-dirty` (`armv6l`).
- AR6014 on SDIO host `mmc1`.
- Interface: `wlan0`.
- Tested access point: 2.4 GHz, 2462 MHz (channel 11). SSID and BSSID intentionally omitted.

## Firmware extraction

The real console `wifi_fw.app` was recognized as a Nintendo 3DS CXI image. The NWM `.code` region was 327,680 bytes and the firmware pool was located at `0x98E8`.

| Extracted component | Size |
|---|---:|
| `stub_data` | 56 bytes |
| `stub_code` | 790 bytes |
| `main_type1` | 4,051 bytes |
| `main_type4` | 41,043 bytes |
| `database` | 488 bytes |
| `main_type5` | 30,966 bytes |

| Output | Size | SHA-256 |
|---|---:|---|
| `fw-ar6014.bin` | 4,961 bytes | `4eff315779bb0876f7a9460c998571ca8fdf107209a12a7b213c9c48d1c16f18` |
| `database.bin` | 488 bytes | `58da8ad2fea337e962d372f63fba639ec4b2bc9c6d5d812e00fa920304d59e03` |

These hashes apply to this local extraction only. Other consoles or firmware revisions may produce different outputs.

## Boot integration

The tested Buildroot image has separate `/lib` and `/usr/lib` directories. Persistent source files are stored under `/usr/lib/firmware`; `/etc/init.d/S09firmware` stages both into `/lib/firmware` before `/etc/init.d/S40wifi` loads the ath6kl modules and starts Wi-Fi.

The updated `S09firmware` checks that `database.bin` is exactly 488 bytes, copies both files, applies mode `0644`, and compares source and destination. The previous script was backed up outside `/etc/init.d` because `rcS` executes files matching `/etc/init.d/S??*`.

After a clean reboot, both source and runtime paths had the expected hashes. `wpa_supplicant` and BusyBox `udhcpc` were running.

## Device initialization

Captured logs showed:

- `mmc1: new SDIO card at address 0001`.
- SDIO ID `0271:0201`.
- `ath6kl_sdio` driver binding.
- `ath6kl_core` and `ath6kl_sdio` loaded.
- `ath6kl: AR6014: EEPROM ready`.
- `ath6kl: ar6014 hw 1.0 sdio fw 2.3.0.179 api 1`.
- `wlan0` and `phy0` registered, with managed mode and 2.4 GHz channels exposed.

The captured kernel log does not explicitly print the success return from each individual `request_firmware()` call. The source/runtime hashes and startup ordering were verified, and successful networking followed the reboot. Direct firmware-request instrumentation remains a possible follow-up for stronger proof.

## Network tests

The interface reported association with a 2.4 GHz access point at 2462 MHz. It obtained IPv4 and dynamic IPv6 configuration, a default route, and DNS resolvers. `wpa_supplicant` and `udhcpc` processes remained running.

| Test | Result |
|---|---|
| Gateway ping | 3/3 replies, 0% loss |
| Public IP ping (`1.1.1.1`) | 3/3 replies, 0% loss |
| DNS hostname ping (`example.com`) | 3/3 replies, 0% loss |
| Post-reboot public IP ping | 3/3 replies, 0% loss |
| Post-reboot DNS hostname ping | 3/3 replies, 0% loss |
| Captured RX errors | 0 |
| Captured TX errors | 0 |

## Known issues / next work

1. `iw dev wlan0 link` prints the connected AP and frequency but intermittently ends with `Connection timed out (-110)`. Packet traffic continued to work. Investigate the driver's management/control request path separately from the data path.
2. Boot logs show `Direct firmware load for regulatory.db failed with error -2` and `cfg80211: failed to load regulatory.db`. The tested 2.4 GHz association and internet traffic worked, but the regulatory database issue remains unresolved.
3. `wpa_cli` was not installed, so `wpa_state=COMPLETED` was not captured. The test used association output and end-to-end traffic.
4. A complete scan-results capture and regression testing across more devices and access points remain outstanding.

**Conclusion:** basic AR6014 Wi-Fi functionality is demonstrated on this one Nacre Buildroot configuration. The management timeout and regulatory database warning remain open issues.
