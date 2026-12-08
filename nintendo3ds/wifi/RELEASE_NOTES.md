# Nintendo 3DS Linux 7.1: Wi-Fi + SD Card

**Status: experimental hardware bring-up; functional Wi-Fi verified locally on one Nacre Buildroot image.**

This branch records the Nintendo 3DS Linux 7.1 AR6014 Wi-Fi and CTR SDHC / SD-card work. One physical Nacre Nintendo 3DS has demonstrated AR6014 initialization, access-point association, DHCP-provided network configuration, and successful IP/DNS traffic after clean reboots. This is a single-device validation result, not a stable release or broad compatibility claim. Independent review and regression testing are still requested.

## Included

- AR6014 initialization changes in the ath6kl driver.
- ath6kl SDIO handling updates for the AR6014 device.
- CTR SDHC changes covering SD-card command/data handling and in-band SDIO interrupt delivery.
- A credential-free WPA-PSK configuration example under `nintendo3ds/wifi/`.
- A host-side `extract_wifi.py` helper that builds the AR6014 firmware container from a decrypted NWM `wifi_fw.app` dump from the user's own console.
- Synthetic tests for NWM component selection and container construction.
- Documentation for generic rootfs installation and the Nacre Buildroot startup arrangement exercised during hardware validation.

## Firmware requirements

The AR6014 path requests two separate files:

- `/lib/firmware/ath6kl/AR6014/hw1.0/fw-ar6014.bin`, a self-describing `AR6014FW` container.
- `/lib/firmware/database.bin`, exactly 488 bytes.

Neither file is included in this repository. Extract them from the user's own console using the GodMode9 workflow documented in `nintendo3ds/wifi/README.md`. The extractor rejects NWM layouts that do not contain the required 488-byte database component. Do not commit generated firmware, NWM dumps, or populated Wi-Fi credentials.

## Nacre Buildroot integration observed

The tested Nacre image uses BusyBox-style `/etc/init.d` startup, not Void/runit:

- `rcS` executes regular `/etc/init.d/S??*` scripts in lexical/numeric order.
- `S09firmware` stages `fw-ar6014.bin` and `database.bin` from `/usr/lib/firmware` into `/lib/firmware`.
- `S40wifi` loads the ath6kl modules, waits for `wlan0`, starts `wpa_supplicant` using `/etc/wpa_supplicant.conf`, and starts BusyBox `udhcpc`.
- On the tested image `/lib` and `/usr/lib` are separate directories. The updated `S09firmware` checks that the dataset is exactly 488 bytes and verifies both staged copies.

Executable backup files matching `/etc/init.d/S??*` must not be left in `/etc/init.d`, because `rcS` will execute them. The tested backup was moved to `/root/nacre-init-backups/`.

## Hardware validation summary

Tested on one physical Nintendo 3DS running Nacre Buildroot and Linux `7.1.0-g8e608591ec20-dirty` (`armv6l`):

- Real console `wifi_fw.app` extraction succeeded. The output container was 4,961 bytes and began with `AR6014FW`; `database.bin` was exactly 488 bytes.
- Extracted firmware was copied to the persistent source directory and staged to both runtime paths at boot. Source/runtime hashes matched after reboot.
- SDIO device `mmc1:0001` was detected; SDIO ID `0271:0201` was reported.
- `ath6kl_sdio` bound to the device; `ath6kl_core` and `ath6kl_sdio` were loaded.
- Kernel logs reported AR6014 EEPROM readiness and firmware version `2.3.0.179`, API `1`.
- `wlan0` and `phy0` registered. `wlan0` associated with a 2.4 GHz AP (2462 MHz / channel 11).
- `wpa_supplicant` and BusyBox `udhcpc` were running after reboot; IPv4/IPv6 address configuration, default route, and DNS were present.
- Gateway, public IP (`1.1.1.1`), and DNS hostname (`example.com`) ping tests each returned 3/3 replies with 0% packet loss.
- A subsequent clean reboot retained the same firmware hashes and passed public IP and DNS ping tests again.
- RX/TX packet counters showed traffic with zero reported RX/TX errors in the captured sample.

Local extraction checksums and the detailed test caveats are recorded in `nintendo3ds/wifi/README.md`. Firmware binaries and credentials are not included.

## Outstanding issues and limitations

- `iw dev wlan0 link` reports the associated AP and frequency but then intermittently returns `Connection timed out (-110)`. Data traffic continued to work; this control-path issue remains unresolved.
- The image logs `Direct firmware load for regulatory.db failed with error -2` and `cfg80211: failed to load regulatory.db`. The tested 2.4 GHz connection worked, but regulatory database packaging/configuration remains unresolved.
- The captured kernel log does not explicitly trace the success return for each individual `request_firmware()` call. The source/runtime file hashes and boot order were verified, and Wi-Fi worked after reboot, but dedicated request instrumentation would make this proof stronger.
- `wpa_cli` was not installed in the tested image, so `wpa_state=COMPLETED` was not captured. Association and data-plane functionality were established by `iw` output and end-to-end traffic.
- A complete scan-results capture and broader model/access-point regression matrix are still outstanding.

## Review focus

Please pay particular attention to:

- CTR SDHC interrupt handling and lock ordering.
- DMA configuration and error paths.
- SD-card and SDIO transfer interaction.
- AR6014 firmware upload and the separate database request.
- Nacre Buildroot boot staging and the timing relationship between `S09firmware` and `S40wifi`.
- Rebuild and hardware regression testing on both storage and Wi-Fi paths.

No proprietary firmware, Wi-Fi credentials, root filesystem images, or local backup files are included.
