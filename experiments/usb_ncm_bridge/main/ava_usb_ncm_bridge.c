/*
 * AVA USB NCM bridge proof-of-concept.
 *
 * Standalone ESP-IDF experiment. It reads the existing AVA Wi-Fi credentials
 * from NVS namespace "ava_wifi" (keys "ssid" and "password"), then bridges
 * Wi-Fi STA packets to the native USB NCM interface.
 *
 * This is NOT yet integrated with the Arduino AVA application and must not
 * be flashed to the board as a replacement firmware.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_private/wifi.h"
#include "esp_wifi.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tinyusb_net.h"

static const char *TAG = "AVA_USB_NCM";
static bool s_wifi_connected;

static esp_err_t read_wifi_credentials(char *ssid, size_t ssid_size,
                                       char *password, size_t password_size)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("ava_wifi", NVS_READONLY, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Cannot open AVA Wi-Fi NVS namespace: %s", esp_err_to_name(err));
        return err;
    }

    size_t ssid_len = ssid_size;
    size_t password_len = password_size;
    err = nvs_get_str(handle, "ssid", ssid, &ssid_len);
    if (err == ESP_OK) {
        err = nvs_get_str(handle, "password", password, &password_len);
    }
    nvs_close(handle);

    if (err != ESP_OK || ssid[0] == '\0') {
        ESP_LOGE(TAG, "Saved AVA Wi-Fi credentials are missing or unreadable.");
        return err == ESP_OK ? ESP_ERR_NOT_FOUND : err;
    }
    return ESP_OK;
}

static esp_err_t usb_to_wifi(void *buffer, uint16_t len, void *ctx)
{
    if (s_wifi_connected) {
        return esp_wifi_internal_tx(WIFI_IF_STA, buffer, len);
    }
    return ESP_ERR_INVALID_STATE;
}

static void wifi_rx_buffer_free(void *buffer, void *ctx)
{
    esp_wifi_internal_free_rx_buffer(buffer);
}

static esp_err_t wifi_to_usb(void *buffer, uint16_t len, void *eb)
{
    esp_err_t err = tinyusb_net_send_sync(buffer, len, eb, portMAX_DELAY);
    if (err != ESP_OK) {
        esp_wifi_internal_free_rx_buffer(eb);
    }
    return err;
}

static void set_usb_link(bool up)
{
    tud_network_link_state(0, up);
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (event_base != WIFI_EVENT) {
        return;
    }

    if (event_id == WIFI_EVENT_STA_CONNECTED) {
        ESP_LOGI(TAG, "Wi-Fi connected; USB NCM link enabled.");
        s_wifi_connected = true;
        ESP_ERROR_CHECK(esp_wifi_internal_reg_rxcb(WIFI_IF_STA, wifi_to_usb));
        set_usb_link(true);
    } else if (event_id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "Wi-Fi disconnected; retrying.");
        s_wifi_connected = false;
        esp_wifi_internal_reg_rxcb(WIFI_IF_STA, NULL);
        set_usb_link(false);
        esp_wifi_connect();
    }
}

void app_main(void)
{
    char ssid[33] = {0};
    char password[65] = {0};

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGE(TAG, "NVS requires migration/erase; refusing to erase it in this experiment.");
        return;
    }
    ESP_ERROR_CHECK(err);

    ESP_ERROR_CHECK(read_wifi_credentials(ssid, sizeof(ssid),
                                          password, sizeof(password)));
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t wifi_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wifi_cfg));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

    wifi_config_t wifi_config = {0};
    strlcpy((char *)wifi_config.sta.ssid, ssid, sizeof(wifi_config.sta.ssid));
    strlcpy((char *)wifi_config.sta.password, password, sizeof(wifi_config.sta.password));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                               wifi_event_handler, NULL));

    const tinyusb_config_t tusb_cfg = TINYUSB_DEFAULT_CONFIG();
    ESP_ERROR_CHECK(tinyusb_driver_install(&tusb_cfg));

    tinyusb_net_config_t net_cfg = {
        .on_recv_callback = usb_to_wifi,
        .free_tx_buffer = wifi_rx_buffer_free,
        .user_context = NULL,
    };
    uint8_t mac[6] = {0};
    ESP_ERROR_CHECK(esp_wifi_get_mac(WIFI_IF_STA, mac));
    memcpy(net_cfg.mac_addr, mac, sizeof(mac));
    ESP_ERROR_CHECK(tinyusb_net_init(&net_cfg));
    set_usb_link(false);

    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_LOGI(TAG, "NCM ready; connecting to saved AVA Wi-Fi network.");
    ESP_ERROR_CHECK(esp_wifi_connect());
}
