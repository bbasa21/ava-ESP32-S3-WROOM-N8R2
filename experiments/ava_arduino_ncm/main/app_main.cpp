/*
 * AVA Arduino + USB NCM integration harness.
 *
 * This experiment validates that the Arduino-ESP32 runtime, Arduino Wi-Fi
 * manager APIs, and Espressif TinyUSB NCM can coexist in one ESP-IDF app.
 * It deliberately does not compile or replace the full AVA application yet.
 */

#include <Arduino.h>
#include <Preferences.h>
#include <WiFi.h>

#include <esp_err.h>
#include <esp_mac.h>
#include <esp_event.h>
#include <esp_log.h>
#include <esp_private/wifi.h>
#include <esp_wifi.h>

#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tinyusb_net.h"

namespace {
constexpr char TAG[] = "AVA_ARDUINO_NCM";
bool s_wifi_connected = false;

esp_err_t usb_to_wifi(void *buffer, uint16_t len, void *ctx)
{
    if (!s_wifi_connected) {
        return ESP_ERR_INVALID_STATE;
    }
    return esp_wifi_internal_tx(WIFI_IF_STA, buffer, len);
}

void wifi_rx_buffer_free(void *buffer, void *ctx)
{
    esp_wifi_internal_free_rx_buffer(buffer);
}

esp_err_t wifi_to_usb(void *buffer, uint16_t len, void *eb)
{
    const esp_err_t err = tinyusb_net_send_sync(buffer, len, eb, portMAX_DELAY);
    if (err != ESP_OK) {
        esp_wifi_internal_free_rx_buffer(eb);
    }
    return err;
}

void set_ncm_link(bool up)
{
    tud_network_link_state(0, up);
}

void on_wifi_event(arduino_event_t *event)
{
    if (event == nullptr) {
        return;
    }

    switch (event->event_id) {
    case ARDUINO_EVENT_WIFI_STA_CONNECTED:
        ESP_LOGI(TAG, "Wi-Fi STA connected; enabling NCM link");
        s_wifi_connected = true;
        ESP_ERROR_CHECK(esp_wifi_internal_reg_rxcb(WIFI_IF_STA, wifi_to_usb));
        set_ncm_link(true);
        break;

    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
        ESP_LOGW(TAG, "Wi-Fi STA disconnected; disabling NCM link");
        s_wifi_connected = false;
        (void)esp_wifi_internal_reg_rxcb(WIFI_IF_STA, nullptr);
        set_ncm_link(false);
        break;

    default:
        break;
    }
}

bool load_saved_wifi(char *ssid, size_t ssid_size,
                     char *password, size_t password_size)
{
    Preferences prefs;
    if (!prefs.begin("ava_wifi", true)) {
        ESP_LOGE(TAG, "Cannot open existing ava_wifi NVS namespace");
        return false;
    }

    const String saved_ssid = prefs.getString("ssid", "");
    const String saved_password = prefs.getString("password", "");
    prefs.end();

    if (saved_ssid.isEmpty() || saved_ssid.length() >= ssid_size ||
        saved_password.length() >= password_size) {
        ESP_LOGE(TAG, "Saved Wi-Fi credentials missing or exceed bounds");
        return false;
    }

    strlcpy(ssid, saved_ssid.c_str(), ssid_size);
    strlcpy(password, saved_password.c_str(), password_size);
    return true;
}
} // namespace

extern "C" void app_main(void)
{
    // Arduino is an ESP-IDF component here; do not let it auto-create app_main.
    initArduino();

    ESP_LOGI(TAG, "Installing native USB NCM device");
    const tinyusb_config_t tusb_cfg = TINYUSB_DEFAULT_CONFIG();
    ESP_ERROR_CHECK(tinyusb_driver_install(&tusb_cfg));

    tinyusb_net_config_t net_cfg = {
        .on_recv_callback = usb_to_wifi,
        .free_tx_buffer = wifi_rx_buffer_free,
        .user_context = nullptr,
    };

    // Use a locally administered unicast MAC distinct from the Wi-Fi STA MAC.
    uint8_t sta_mac[6] = {};
    ESP_ERROR_CHECK(esp_read_mac(sta_mac, ESP_MAC_WIFI_STA));
    memcpy(net_cfg.mac_addr, sta_mac, sizeof(sta_mac));
    net_cfg.mac_addr[0] = static_cast<uint8_t>((net_cfg.mac_addr[0] | 0x02) & 0xFE);
    net_cfg.mac_addr[5] ^= 0x01;

    ESP_ERROR_CHECK(tinyusb_net_init(&net_cfg));
    set_ncm_link(false);

    char ssid[33] = {};
    char password[65] = {};
    if (!load_saved_wifi(ssid, sizeof(ssid), password, sizeof(password))) {
        ESP_LOGE(TAG, "NCM enumerates, but Wi-Fi is not started without saved credentials");
        return;
    }

    WiFi.onEvent(on_wifi_event);
    WiFi.mode(WIFI_STA);
    WiFi.setHostname("AVA");
    WiFi.setAutoReconnect(true);
    WiFi.persistent(false);
    WiFi.begin(ssid, password);

    ESP_LOGI(TAG, "Arduino Wi-Fi STA started; waiting for connection");
    for (;;) {
        delay(1000);
    }
}
