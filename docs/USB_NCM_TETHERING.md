# AVA USB NCM Tethering — implementation notes

Status: CI workflow run #19 passed all three isolated validation jobs. A native Arduino TinyUSB NCM service has now been added to the AVA source tree and wired into `setup()` / `loop()` on `work/usb-ncm-integration`, with a dedicated `[env:ava_ncm]` PlatformIO environment. The new full-application environment has not yet been compiled, and no hardware firmware has been flashed. CI run #19 validates the isolated UART/NCM harnesses, not this newly integrated AVA firmware.

## Goal

Use the ESP32-S3 native USB connector as a USB Ethernet adapter (NCM), while retaining the board's separate USB-to-UART connector (CH343 / COM6) for AVA logs, commands, and firmware upload. AVA remains a Wi-Fi station on the home router and bridges the Wi-Fi network to the USB host.

## Observed Windows device identities

The owner supplied Windows Plug-and-Play output showing:

- `USB Serial Device (COM3)`, VID:PID `303A:1001`, ESP32-S3 native USB serial/JTAG interface.
- `USB-Enhanced-SERIAL CH343 (COM6)`, VID:PID `1A86:55D3`, external USB-to-UART bridge.

This identifies the two USB interfaces, but does not prove the board's VBUS power-path topology or physical cable-to-port mapping.

## Verified repository baseline

- `platformio.ini` uses `espressif32@8.0.0`, Arduino framework, and native USB CDC enabled in the normal `ava` environment.
- `src/main.cpp` uses `Serial.begin(115200)` and the same `Serial` stream for command input and diagnostics.
- `Ava_WiFi.cpp` configures `WiFi.mode(WIFI_STA)` and loads credentials from NVS namespace `ava_wifi`, keys `ssid` and `password`.
- OTA3 is initialized from `src/main.cpp`; its signed manifest / ECDSA code must remain unchanged.
- The selected PlatformIO board target is `rymcu-esp32-s3-devkitc-1`; module configured as ESP32-S3-WROOM-1-N8R2.

## New isolated build target

`[env:ava_uart_console_test]` was added to `platformio.ini`:

- Keeps the existing Arduino application and dependencies.
- Sets `ARDUINO_USB_CDC_ON_BOOT=0`, so Arduino `Serial` is expected to route to UART0 / CH343 (COM6), instead of native USB CDC.
- Leaves the default `[env:ava]` unchanged.
- Is build-only for now. It has not been flashed or hardware-validated.

Expected validation after an approved test flash: AVA boot logs and commands appear on COM6; COM3 native USB is no longer occupied by Arduino CDC and can be claimed by the NCM device stack.

## Espressif reference implementation

The official ESP-IDF example is:

`examples/peripherals/usb/device/tusb_ncm`

It supports ESP32-S3 and uses `esp_tinyusb` + `tinyusb_net` in NCM mode, Wi-Fi STA, and Espressif's internal Wi-Fi packet TX/RX callbacks.

Reference:
https://github.com/espressif/esp-idf/tree/master/examples/peripherals/usb/device/tusb_ncm

The repository's isolated `experiments/usb_ncm_bridge` project is still a standalone ESP-IDF proof-of-concept. It is not integrated into the Arduino AVA application.

## Integrated AVA implementation

The production integration path uses the Arduino-ESP32 core's built-in TinyUSB NCM class directly. This keeps the existing PlatformIO application and U8g2 display dependency intact; the full AVA project does not need to be migrated to a separate ESP-IDF `app_main`.

- `src/Ava_USB_NCM.cpp` owns the custom NCM descriptor, TinyUSB packet callbacks, USB-side ESP-NETIF, DHCP server, DNS offer, and NAPT state.
- `src/main.cpp` starts NCM after `avaWiFiBegin()` and services it on every main-loop pass, before the OTA busy early return. Existing Wi-Fi STA and `ava_wifi` NVS credentials remain authoritative.
- `[env:ava_ncm]` selects native USB OTG/TinyUSB mode, disables boot CDC so `Serial` uses UART0/CH343, and defines `AVA_USB_NCM_ENABLED=1`.
- The NCM implementation is compiled only when that feature flag is present. Normal AVA/UART/OTA test environments use no-op stubs and do not link NCM symbols.
- USB LAN address: `192.168.7.1/24`; host-facing MAC: `02:41:56:41:00:01`; ESP32-side netif MAC: `02:41:56:41:00:02`.
- DHCP starts independently of Wi-Fi. NAPT and the DHCP DNS offer are enabled after Wi-Fi STA connectivity and disabled/retried when the upstream disconnects.

## Remaining validation work

1. Perform the first full build of `[env:ava_ncm]` after implementation review is complete. This has intentionally not been run yet.
2. Validate the generated USB configuration descriptor and NCM enumeration on Windows 11.
3. Validate DHCP lease (`192.168.7.x`), gateway (`192.168.7.1`), DNS resolution, and end-to-end internet access.
4. Test Wi-Fi disconnect/reconnect while USB remains attached; local AVA access and DHCP must remain available without upstream internet.
5. Verify forwarding does not interfere with OTA3 HTTP/TLS traffic, Bluetooth, weather requests, or the existing network lock.
6. Verify the exact board schematic's two VBUS power paths before instructing the owner to keep both USB cables connected simultaneously.
7. Flash only after the full build, static review, and explicit owner approval.

## Safety gates

- No Wi-Fi credentials in source or CI.
- No NVS erase or flash erase.
- No OTA install or production release.
- No merge to `main`.
- No hardware flash until build, static review, and explicit owner approval.

## Arduino + TinyUSB integration experiment

An additional isolated ESP-IDF project now exists at `experiments/ava_arduino_ncm`.

It pulls in Arduino-ESP32 as an ESP-IDF component alongside `esp_tinyusb`, calls `initArduino()`, uses Arduino `Preferences` to read the existing `ava_wifi` namespace, starts Wi-Fi through Arduino `WiFi`, and exposes the native USB interface as NCM. Arduino `WiFi.mode()` owns ESP-NETIF and the default event-loop initialization; the harness must not initialize those systems a second time. The harness is an integration test target, not the production firmware.

The experiment intentionally does not yet compile or replace `src/main.cpp`; it is a framework-integration harness, not a complete AVA firmware image. The separate `ava_uart_console_test` PlatformIO environment remains the candidate for moving `Serial` to CH343/UART0.

CI run #12 (`7b0f39e`) successfully built all three targets: the isolated UART console, the standalone ESP-IDF NCM bridge, and this Arduino + TinyUSB NCM harness. This proves compile-time component/runtime compatibility only; hardware enumeration, Wi-Fi-to-USB packet forwarding, Windows DHCP, and full AVA coexistence still require separate validation.

The work-branch harness now starts USB DHCP immediately, keeps the USB network link independent of Wi-Fi association, enables NAPT only after the Wi-Fi STA obtains an IP address, and updates the DHCP DNS option from the main service loop rather than inside the Wi-Fi event callback. It disables NAPT and removes the DNS offer when the STA disconnects. The host-facing NCM MAC and ESP32-side lwIP netif MAC are distinct.

Important follow-up before integrating the full application: validate on CI and hardware that DHCP/DNS/NAPT work as intended, and verify that Wi-Fi packet forwarding does not starve the existing Arduino/LwIP sockets used by weather and OTA3. OTA3's signed update code and network lock must remain unchanged. The full application migration must preserve the current PlatformIO `ava` environment and must not be treated as production-ready until it builds and passes hardware tests.
