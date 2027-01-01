/*
 * AVA USB NCM router harness.
 *
 * This isolated ESP-IDF + Arduino target validates the NCM network interface
 * before the full AVA application is migrated. It is not a production image.
 *
 * USB NCM / DHCP remain available without Wi-Fi. IPv4 NAPT and the upstream
 * DNS lease option are enabled only after the existing Arduino Wi-Fi STA gets
 * an IP address. Wi-Fi event callbacks only publish state; network changes
 * are applied from app_main's task.
 */

#include <Arduino.h>
#include <string.h>
#include <stdlib.h>
#include <Preferences.h>
#include <WiFi.h>

#include <esp_err.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <lwip/ip4_addr.h>
#include <dhcpserver/dhcpserver.h>

#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tinyusb_net.h"

namespace {
constexpr char TAG[] = "AVA_USB_NCM";
constexpr uint8_t NCM_HOST_MAC[6] = {0x02, 0x41, 0x56, 0x41, 0x00, 0x01};
// The ESP32-side netif must not share the host-facing NCM MAC address.
constexpr uint8_t USB_NETIF_MAC[6] = {0x02, 0x41, 0x56, 0x41, 0x00, 0x02};

esp_netif_t *s_usb_netif = nullptr;
esp_netif_driver_base_t s_usb_driver_base = {};
esp_netif_ip_info_t s_usb_ip = {};
bool s_napt_enabled = false;
bool s_usb_dhcp_running = false;

portMUX_TYPE s_wifi_event_mux = portMUX_INITIALIZER_UNLOCKED;
bool s_wifi_state_changed = false;

esp_err_t usb_netif_transmit(void *, void *buffer, size_t len)
{
    if (buffer == nullptr || len == 0 || len > UINT16_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    // tinyusb_net_send_async owns this copy until free_tx_buffer is called.
    // Never pass an lwIP-owned buffer to an asynchronous USB transfer.
    void *owned = malloc(len);
    if (owned == nullptr) {
        return ESP_ERR_NO_MEM;
    }
    memcpy(owned, buffer, len);

    const esp_err_t err = tinyusb_net_send_async(
        owned, static_cast<uint16_t>(len), owned);
    if (err != ESP_OK) {
        free(owned);
    }
    return err;
}

void usb_netif_free_rx(void *, void *buffer)
{
    // esp_netif's Ethernet input path wraps this in a custom pbuf.
    // The buffer is released when lwIP finishes processing the packet.
    free(buffer);
}

esp_err_t usb_netif_post_attach(esp_netif_t *netif, esp_netif_iodriver_handle handle)
{
    auto *base = static_cast<esp_netif_driver_base_t *>(handle);
    base->netif = netif;

    const esp_netif_driver_ifconfig_t driver_cfg = {
        .handle = nullptr,
        .transmit = usb_netif_transmit,
        .transmit_wrap = nullptr,
        .driver_free_rx_buffer = usb_netif_free_rx,
        .driver_set_mac_filter = nullptr,
    };
    return esp_netif_set_driver_config(netif, &driver_cfg);
}

esp_err_t usb_to_lwip(void *buffer, uint16_t len, void *)
{
    if (s_usb_netif == nullptr || buffer == nullptr || len == 0) {
        return ESP_ERR_INVALID_STATE;
    }

    // NCM may reuse its OUT buffer as soon as this callback returns.
    // Give lwIP an owned copy and release it through driver_free_rx_buffer.
    void *owned = malloc(len);
    if (owned == nullptr) {
        return ESP_ERR_NO_MEM;
    }
    memcpy(owned, buffer, len);

    // esp_netif_receive transfers ownership to the Ethernet input path;
    // driver_free_rx_buffer releases the copy on both accepted and error paths.
    return esp_netif_receive(s_usb_netif, owned, len, nullptr);
}

void tinyusb_tx_buffer_free(void *token, void *)
{
    // Called when the async NCM sender no longer needs its queued frame copy.
    free(token);
}

bool stop_usb_dhcp()
{
    if (!s_usb_dhcp_running) {
        return true;
    }

    const esp_err_t err = esp_netif_dhcps_stop(s_usb_netif);
    if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        ESP_LOGE(TAG, "DHCP stop failed: %s", esp_err_to_name(err));
        return false;
    }
    s_usb_dhcp_running = false;
    return true;
}

bool start_usb_dhcp()
{
    if (s_usb_dhcp_running) {
        return true;
    }

    const esp_err_t err = esp_netif_dhcps_start(s_usb_netif);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "DHCP start failed: %s", esp_err_to_name(err));
        return false;
    }
    s_usb_dhcp_running = true;
    return true;
}

bool set_usb_dhcp_dns(bool enabled)
{
    if (s_usb_netif == nullptr || !stop_usb_dhcp()) {
        return false;
    }

    dhcps_offer_t offer_dns = static_cast<dhcps_offer_t>(0);

    if (enabled) {
        IPAddress upstream_dns = WiFi.dnsIP(0);
        if (upstream_dns == IPAddress(0, 0, 0, 0)) {
            upstream_dns = WiFi.gatewayIP();
        }

        if (upstream_dns != IPAddress(0, 0, 0, 0)) {
            esp_netif_dns_info_t dns = {};
            dns.ip.type = IPADDR_TYPE_V4;
            IP4_ADDR(&dns.ip.u_addr.ip4, upstream_dns[0], upstream_dns[1],
                     upstream_dns[2], upstream_dns[3]);

            const esp_err_t dns_err =
                esp_netif_set_dns_info(s_usb_netif, ESP_NETIF_DNS_MAIN, &dns);
            if (dns_err == ESP_OK) {
                offer_dns = OFFER_DNS;
                ESP_LOGI(TAG, "USB DHCP DNS: %u.%u.%u.%u",
                         upstream_dns[0], upstream_dns[1],
                         upstream_dns[2], upstream_dns[3]);
            } else {
                ESP_LOGE(TAG, "Setting USB DHCP DNS failed: %s",
                         esp_err_to_name(dns_err));
            }
        } else {
            ESP_LOGW(TAG, "No upstream DNS or gateway; USB DHCP will omit DNS");
        }
    } else {
        ESP_LOGI(TAG, "USB DHCP DNS option disabled until Wi-Fi reconnects");
    }

    const esp_err_t option_err = esp_netif_dhcps_option(
        s_usb_netif, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER,
        &offer_dns, sizeof(offer_dns));
    if (option_err != ESP_OK) {
        ESP_LOGE(TAG, "Setting USB DHCP DNS option failed: %s",
                 esp_err_to_name(option_err));
        start_usb_dhcp();
        return false;
    }

    return start_usb_dhcp();
}

bool start_usb_netif()
{
    IP4_ADDR(reinterpret_cast<ip4_addr_t *>(&s_usb_ip.ip), 192, 168, 7, 1);
    IP4_ADDR(reinterpret_cast<ip4_addr_t *>(&s_usb_ip.gw), 192, 168, 7, 1);
    IP4_ADDR(reinterpret_cast<ip4_addr_t *>(&s_usb_ip.netmask), 255, 255, 255, 0);

    static const esp_netif_inherent_config_t base_cfg = {
        .flags = static_cast<esp_netif_flags_t>(
            ESP_NETIF_DHCP_SERVER | ESP_NETIF_FLAG_AUTOUP),
        .mac = {0x02, 0x41, 0x56, 0x41, 0x00, 0x02},
        .ip_info = &s_usb_ip,
        .get_ip_event = 0,
        .lost_ip_event = 0,
        .if_key = "AVA_USB_NCM",
        .if_desc = "ava-usb",
        .route_prio = 10,
        .bridge_info = nullptr,
    };
    const esp_netif_config_t netif_cfg = {
        .base = &base_cfg,
        .driver = nullptr,
        .stack = ESP_NETIF_NETSTACK_DEFAULT_ETH,
    };

    s_usb_driver_base.post_attach = usb_netif_post_attach;
    s_usb_driver_base.netif = nullptr;

    s_usb_netif = esp_netif_new(&netif_cfg);
    if (s_usb_netif == nullptr) {
        ESP_LOGE(TAG, "esp_netif_new failed");
        return false;
    }

    ESP_ERROR_CHECK(esp_netif_attach(s_usb_netif, &s_usb_driver_base));
    ESP_ERROR_CHECK(esp_netif_set_mac(s_usb_netif, const_cast<uint8_t *>(USB_NETIF_MAC)));
    ESP_ERROR_CHECK(esp_netif_set_ip_info(s_usb_netif, &s_usb_ip));

    // Start the host LAN immediately. It must not depend on Wi-Fi association.
    dhcps_offer_t no_dns = static_cast<dhcps_offer_t>(0);
    ESP_ERROR_CHECK(esp_netif_dhcps_option(
        s_usb_netif, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER,
        &no_dns, sizeof(no_dns)));

    if (!start_usb_dhcp()) {
        return false;
    }

    ESP_LOGI(TAG, "USB LAN ready: 192.168.7.1/24; DHCP active; NAPT waits for Wi-Fi");
    return true;
}

bool load_saved_wifi(char *ssid, size_t ssid_size,
                     char *password, size_t password_size)
{
    Preferences prefs;
    if (!prefs.begin("ava_wifi", true)) {
        ESP_LOGE(TAG, "Cannot open ava_wifi NVS namespace");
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

void on_wifi_event(arduino_event_t *event)
{
    if (event == nullptr) {
        return;
    }

    if (event->event_id == ARDUINO_EVENT_WIFI_STA_GOT_IP ||
        event->event_id == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
        // Do not call DHCP, DNS, NAPT, or esp_netif APIs in the event callback.
        portENTER_CRITICAL(&s_wifi_event_mux);
        s_wifi_state_changed = true;
        portEXIT_CRITICAL(&s_wifi_event_mux);
    }
}

void service_wifi_state()
{
    bool changed = false;

    portENTER_CRITICAL(&s_wifi_event_mux);
    changed = s_wifi_state_changed;
    s_wifi_state_changed = false;
    portEXIT_CRITICAL(&s_wifi_event_mux);

    if (!changed || s_usb_netif == nullptr) {
        return;
    }

    if (WiFi.status() == WL_CONNECTED) {
        if (!s_napt_enabled) {
            const esp_err_t err = esp_netif_napt_enable(s_usb_netif);
            if (err == ESP_OK) {
                s_napt_enabled = true;
                ESP_LOGI(TAG, "Wi-Fi upstream ready; USB IPv4 NAPT enabled");
            } else {
                ESP_LOGE(TAG, "USB NAPT enable failed: %s", esp_err_to_name(err));
            }
        }
        set_usb_dhcp_dns(true);
    } else {
        if (s_napt_enabled) {
            const esp_err_t err = esp_netif_napt_disable(s_usb_netif);
            if (err == ESP_OK) {
                s_napt_enabled = false;
                ESP_LOGW(TAG, "Wi-Fi lost; USB internet forwarding paused");
            } else {
                ESP_LOGE(TAG, "USB NAPT disable failed: %s", esp_err_to_name(err));
            }
        }
        set_usb_dhcp_dns(false);
    }
}
} // namespace

extern "C" void app_main(void)
{
    initArduino();

    // WiFi.mode() initializes Arduino's ESP-NETIF and default event-loop
    // ownership. Do not initialize either subsystem a second time here.
    WiFi.mode(WIFI_STA);
    WiFi.setHostname("AVA");
    WiFi.setAutoReconnect(true);
    WiFi.persistent(false);
    WiFi.onEvent(on_wifi_event);

    ESP_LOGI(TAG, "Installing native USB NCM device");
    const tinyusb_config_t tusb_cfg = TINYUSB_DEFAULT_CONFIG();
    ESP_ERROR_CHECK(tinyusb_driver_install(&tusb_cfg));

    tinyusb_net_config_t net_cfg = {
        .on_recv_callback = usb_to_lwip,
        .free_tx_buffer = tinyusb_tx_buffer_free,
        .user_context = nullptr,
    };
    memcpy(net_cfg.mac_addr, NCM_HOST_MAC, sizeof(NCM_HOST_MAC));
    ESP_ERROR_CHECK(tinyusb_net_init(&net_cfg));
    // Keep the USB Ethernet link available even while Wi-Fi is disconnected.
    tud_network_link_state(0, true);

    if (!start_usb_netif()) {
        ESP_LOGE(TAG, "USB NCM network interface startup failed");
        return;
    }

    char ssid[33] = {};
    char password[65] = {};
    if (load_saved_wifi(ssid, sizeof(ssid), password, sizeof(password))) {
        ESP_LOGI(TAG, "Starting Wi-Fi STA using existing ava_wifi credentials");
        WiFi.begin(ssid, password);
    } else {
        ESP_LOGW(TAG, "No saved Wi-Fi credentials; USB LAN and DHCP remain active");
    }

    ESP_LOGI(TAG, "NCM service loop started");
    for (;;) {
        service_wifi_state();
        delay(20);
    }
}
