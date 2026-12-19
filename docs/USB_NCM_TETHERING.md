# AVA USB NCM Tethering — implementation notes

Status: isolated UART-console build target added; NCM bridge remains a standalone build-only proof of concept. No hardware firmware has been flashed.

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

## Remaining integration work

1. Build `ava_uart_console_test` in CI and confirm the Arduino core's UART0 mapping for this board definition.
2. Integrate `esp_tinyusb` NCM with the existing Arduino application, or create a separate Arduino-as-an-ESP-IDF-component experiment if PlatformIO's current Arduino environment cannot host the NCM component safely.
3. Preserve the existing `ava_wifi` NVS credentials and Wi-Fi reconnect behavior.
4. Ensure Wi-Fi packet forwarding does not interfere with OTA3 HTTP/TLS traffic, Bluetooth, or weather requests.
5. Add Windows 11 host checks for NCM enumeration, DHCP/IP assignment, DNS, and internet reachability.
6. Verify the exact board schematic's two VBUS power paths before instructing the owner to keep both cables connected simultaneously.

## Safety gates

- No Wi-Fi credentials in source or CI.
- No NVS erase or flash erase.
- No OTA install or production release.
- No merge to `main`.
- No hardware flash until build, static review, and explicit owner approval.

## Arduino + TinyUSB integration experiment

An additional isolated ESP-IDF project now exists at `experiments/ava_arduino_ncm`.

It pulls in Arduino-ESP32 as an ESP-IDF component alongside `esp_tinyusb`, calls `initArduino()`, uses Arduino `Preferences` to read the existing `ava_wifi` namespace, starts Wi-Fi through Arduino `WiFi`, and exposes the native USB interface as NCM. Its purpose is to validate coexistence of the two runtimes before moving the full AVA source tree.

The experiment intentionally does not yet compile or replace `src/main.cpp`; it is a framework-integration harness, not a complete AVA firmware image. The separate `ava_uart_console_test` PlatformIO environment remains the candidate for moving `Serial` to CH343/UART0.

CI now includes a dedicated ESP-IDF 5.5.2 / ESP32-S3 build job for this harness. A successful build will prove component/runtime compatibility only; hardware enumeration, Wi-Fi-to-USB packet forwarding, Windows DHCP, and full AVA coexistence still require separate validation.

Important follow-up before integrating the full application: validate that the Wi-Fi RX callback used by the NCM bridge does not starve the existing Arduino/LwIP sockets used by weather and OTA3. OTA3's signed update code and network lock must remain unchanged.
