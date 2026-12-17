# ps4wlan - PS4 Wi-Fi (Marvell 88W8897) WiFiCx driver

Binds to `PS4SDIO\WLAN`, the child that `ps4sdio.sys` creates once the
SD8897 firmware runs; talks to the firmware through ps4sdio's interface
(`../ps4sdio/ps4sdio_if.h`: host commands, Ethernet II TX, RX/event callbacks).

- WiFiCx plumbing after Microsoft's WiFiCx sample (MS-PL).
- Firmware commands after Linux mwifiex (ideas only): FUNC_INIT, MAC_CONTROL,
  802_11_SCAN (4 channels per command), 802_11_ASSOCIATE (SSID, DS, CF,
  rates, auth, channel, RSN TLVs; legacy rates only for now),
  DEAUTHENTICATE, KEY_MATERIAL v2 (AES-CCMP).
- WPA2-PSK: the OS runs the 4-way handshake over the data path and plumbs
  the keys with WDI_SET_ADD_CIPHER_KEYS.
- Build: `./fixcase.sh` once (case-fixed header links), then `./build.sh`.
  lld specifics are documented in build.sh / ps4wlan.cpp (/tsaware:no,
  own load config, CFG dispatch thunk, own mem* routines).
- Trace: debug builds only (`PS4WLAN_DEBUG=1 ./build.sh`): registry value `Trace`
  under the device's `Device Parameters`.  Release builds trace nothing and
  delete a leftover `Trace` value.

Status (2026-12-03): adapter "Wi-Fi" up in Windows, OS scans return the
BSS list (7-8 BSS, ~4.3 s per full 2.4+5 GHz scan). Connect/keys written,
not yet tested on a real network (needs the user to enter the key).
