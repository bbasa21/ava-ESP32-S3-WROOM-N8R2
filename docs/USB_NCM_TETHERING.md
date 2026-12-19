# AVA USB NCM Tethering — implementation notes

Status: research complete; hardware implementation not yet flashed.

## Goal

Use the ESP32-S3 native USB connector as a USB Ethernet adapter (NCM), while retaining the board's separate USB-to-UART connector (COM) for firmware upload and AVA logs/commands. AVA remains a Wi-Fi station on the home router and bridges the Wi-Fi network to the USB host.

## Verified repository baseline (main)

- `platformio.ini` uses `espressif32@8.0.0`, Arduino framework, and `-DARDUINO_USB_CDC_ON_BOOT=1`.
- `src/main.cpp` uses `Serial.begin(115200)` and the same `Serial` stream for command input and diagnostics.
- `Ava_WiFi.cpp` configures `WiFi.mode(WIFI_STA)` and loads credentials from NVS namespace `ava_wifi`, keys `ssid` and `password`.
- OTA3 is initialized from `src/main.cpp`; its signed manifest / ECDSA code must remain unchanged.
- The board target is ESP32-S3-WROOM-1-N8R2, with native USB-OTG and a separate COM connector reported by the owner.

## Espressif reference implementation

The official ESP-IDF example is:

`examples/peripherals/usb/device/tusb_ncm`

It explicitly supports ESP32-S3. It uses `esp_tinyusb` + `tinyusb_net` in NCM mode, Wi-Fi STA, and Espressif's internal Wi-Fi packet TX/RX callbacks to bridge Wi-Fi and USB. Its `sdkconfig.defaults` selects `CONFIG_TINYUSB_NET_MODE_NCM=y`. The component manifest depends on `espressif/esp_tinyusb ~3.0.0`.

Reference:
https://github.com/espressif/esp-idf/tree/master/examples/peripherals/usb/device/tusb_ncm

## Integration constraints

1. The reference is an ESP-IDF application, while AVA currently builds as PlatformIO Arduino. Do not copy its `app_main()` directly into the Arduino project.
2. Current build flag `ARDUINO_USB_CDC_ON_BOOT=1` assigns the native USB CDC path to `Serial`. NCM needs the native USB device controller. The intended split is native USB = NCM and the board's separate USB-UART COM port = serial console/upload, but this must be proven with a compile and descriptor/port test before any flash.
3. Existing application code relies heavily on `Serial`. Any UART rerouting must be centralized and validated; do not mass-replace blindly.
4. Wi-Fi credentials must continue to come from the existing `ava_wifi` NVS namespace. Never add real SSID/password values to source, Kconfig defaults, or GitHub.
5. The bridge must coexist with AVA's existing Wi-Fi reconnect, weather, Bluetooth, and OTA3 network-lock behavior. Packet callbacks must not bypass or corrupt OTA3's HTTP/TLS traffic.
6. No flash erase, NVS erase, OTA install, production release, or merge to `main` is permitted during this work without explicit approval.

## Implementation sequence

- [ ] Create an isolated build target that proves ESP32-S3 NCM and UART console coexistence.
- [ ] Confirm the installed PlatformIO Arduino/ESP-IDF versions and whether `esp_tinyusb` can be consumed without replacing the current build system. If not, prototype Arduino-as-an-ESP-IDF-component in a separate experiment before considering migration.
- [ ] Route AVA logs and command input through the separate UART COM port while native USB is NCM.
- [ ] Bridge Wi-Fi STA packets to USB NCM using the official Espressif data path; preserve NVS credentials and reconnect behavior.
- [ ] Add host-side checks for Windows 11 NCM interface, DHCP/IP assignment, DNS, and internet reachability.
- [ ] Only after build + static review + user approval, flash the isolated test firmware. Keep the existing OTA3 production path untouched.

## Current decision

Do not change `platformio.ini`, `src/main.cpp`, `Ava_WiFi.cpp`, or OTA3 sources until the isolated NCM/UART proof-of-concept is buildable. The current evidence supports the architecture, but not yet a safe drop-in patch to the production Arduino firmware.
