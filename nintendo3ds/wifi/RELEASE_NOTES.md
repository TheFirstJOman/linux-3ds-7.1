# Nintendo 3DS Linux 7.1: Wi-Fi + SD Card

**Status: Experimental hardware bring-up snapshot**

This branch records the current Nintendo 3DS Linux 7.1 Wi-Fi and SD-card work. The project maintainer reports that the implementation has been exercised on local 3DS hardware; independent review and regression testing are still requested.

## Included

- AR6014 initialization changes in the ath6kl driver.
- ath6kl SDIO handling updates for the AR6014 device.
- CTR SDHC controller changes covering SD-card command/data handling and in-band SDIO interrupt delivery.
- A credential-free WPA-PSK configuration example under `nintendo3ds/wifi/`.

## Firmware and configuration

The AR6014 initialization path requests `/lib/firmware/database.bin`. The file must be exactly 488 bytes and is not included in this repository. Supply only firmware/platform data you are authorized to use.

Copy `nintendo3ds/wifi/wpa_supplicant.conf.example` into the target root filesystem as `/etc/wpa_supplicant/wpa_supplicant.conf`, then replace the placeholder SSID and password locally. Do not commit populated credentials. For hidden networks, enable `scan_ssid=1`.

## Review focus

Please pay particular attention to the CTR SDHC interrupt and locking paths, DMA configuration/error handling, and the interaction between SD-card and SDIO transfers.

No proprietary firmware, Wi-Fi credentials, root filesystem images, or local backup files are included.
