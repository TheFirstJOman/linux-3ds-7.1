# Nintendo 3DS Wi-Fi

`wpa_supplicant.conf.example` is a credential-free WPA-PSK configuration template. Copy it into the target root filesystem as `/etc/wpa_supplicant/wpa_supplicant.conf` and replace the SSID and password locally. Keep the populated configuration out of version control. For a hidden network, uncomment `scan_ssid=1`.

The AR6014 boot path requests a firmware file named `database.bin` and requires it to be exactly 488 bytes. The extracted platform data is not included in this repository. Supply the appropriate file separately in the target root filesystem at `/lib/firmware/database.bin` using firmware data you are authorized to use.
