# AVA USB NCM bridge experiment

This is a standalone ESP-IDF proof-of-concept for the ESP32-S3 native USB port.

- Reads Wi-Fi credentials from the existing AVA NVS namespace: `ava_wifi`.
- Uses the official Espressif TinyUSB NCM network class.
- Bridges USB host packets to Wi-Fi STA and Wi-Fi RX packets to USB NCM.
- Does not include the AVA Arduino application, OLED, Bluetooth, or OTA3.

## Safety

**Build-only experiment. Do not flash this project as AVA firmware.**

The project intentionally refuses to erase NVS if initialization reports a version/page error. It does not contain Wi-Fi credentials. The existing production application and signed OTA3 path are not modified.

## Build

GitHub Actions workflow: `.github/workflows/usb-ncm-poc.yml`.

The isolated target uses ESP-IDF 5.5.2 and target `esp32s3`. Successful compilation is only a software proof-of-concept; actual USB enumeration, Windows NCM driver binding, DHCP/IP configuration, and throughput still require a later hardware test.

## Next integration gate

Before combining this with AVA, prove the separate UART COM port can carry all AVA logs and commands while native USB is assigned to NCM. Keep the current Arduino firmware unchanged until that gate passes.
