/*
 * AVA USB NCM router harness.
 *
 * USB NCM is exposed as a real esp-netif/LwIP interface. Windows receives
 * DHCP configuration from AVA; LwIP forwards and NAPT-translates USB-host
 * traffic through AVA's existing Wi-Fi STA connection.
 *
 * This remains an isolated IDF+Arduino integration target. It does not yet
 * replace the production PlatformIO application or touch stored credentials.
 */

#include <Arduino.h>
#include <string.h>
#include <stdlib.h>
#include <Preferences.h>
#include <WiFi.h>

#include <esp_err.h>
#include <esp_event.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_wifi.h>
#include <lwip/ip4_addr.h>
#include <dhcpserver/dhcpserver.h>

#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tinyusb_net.h"

namespace {
constexpr char TAG[] = "AVA_USB_NCM";
constexpr uint8_t NCM_MAC[6] = {0x02, 0x41, 0x56, 0x41, 0x00, 0x01};

esp_netif_t *s_usb_netif = nullptr;
esp_netif_driver_base_t s_usb_driver_base = {};
esp_netif_ip_info_t s_usb_ip = {};

esp_err_t usb_netif_transmit(void *, void *buffer, size_t len)
{
    if (buffer == nullptr || len == 0 || len > UINT16_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    // TinyUSB's "sync" API only queues tud_network_xmit(); the USB host
    // may request the payload later. Never hand it an lwIP-owned buffer.
    // Give TinyUSB a private copy and release it from free_tx_buffer after
    // tud_network_xmit_cb() has copied the frame into its USB transfer buffer.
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
    // ethernetif_input() wraps this buffer in a custom pbuf. It is released
    // only when lwIP finishes processing the packet.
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

    // TinyUSB renews/reuses its USB OUT packet buffer immediately after this
    // callback returns. ESP-IDF ethernetif_input() wraps the supplied buffer
    // in a custom pbuf without copying it, so pass lwIP an owned copy.
    void *owned = malloc(len);
    if (owned == nullptr) {
        return ESP_ERR_NO_MEM;
    }
    memcpy(owned, buffer, len);

    // driver_free_rx_buffer releases this copy when lwIP frees its custom pbuf,
    // including the error paths inside ethernetif_input().
    return esp_netif_receive(s_usb_netif, owned, len, nullptr);
}

void tinyusb_tx_buffer_free(void *token, void *)
{
    // Called after TinyUSB has copied the queued frame into its USB TX buffer,
    // or when an asynchronous send is dropped before transmission.
    free(token);
}

bool start_usb_netif()
{
    IP4_ADDR(reinterpret_cast<ip4_addr_t *>(&s_usb_ip.ip), 192, 168, 7, 1);
    IP4_ADDR(reinterpret_cast<ip4_addr_t *>(&s_usb_ip.gw), 192, 168, 7, 1);
    IP4_ADDR(reinterpret_cast<ip4_addr_t *>(&s_usb_ip.netmask), 255, 255, 255, 0);

    static const esp_netif_inherent_config_t base_cfg = {
        .flags = static_cast<esp_netif_flags_t>(ESP_NETIF_DHCP_SERVER | ESP_NETIF_FLAG_AUTOUP),
        .mac = {0x02, 0x41, 0x56, 0x41, 0x00, 0x01},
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
    ESP_ERROR_CHECK(esp_netif_set_mac(s_usb_netif, const_cast<uint8_t *>(NCM_MAC)));
    ESP_ERROR_CHECK(esp_netif_set_ip_info(s_usb_netif, &s_usb_ip));
    // ESP_NETIF_FLAG_AUTOUP starts the interface when attached; IDF 5.5 has no set_up API.
    // DHCP starts after Wi-Fi STA gets an upstream lease, so the first
    // Windows lease already contains a usable upstream DNS server.

    // NAPT is enabled on the downstream USB interface (not the Wi-Fi STA).
    const esp_err_t napt_err = esp_netif_napt_enable(s_usb_netif);
    if (napt_err != ESP_OK) {
        ESP_LOGE(TAG, "NAPT enable failed: %s", esp_err_to_name(napt_err));
        return false;
    }

    ESP_LOGI(TAG, "USB NCM interface ready; DHCP will start after upstream Wi-Fi connects");
    return true;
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

bool refresh_usb_dhcp_dns()
{
    if (s_usb_netif == nullptr) {
        return false;
    }

    // Use the DNS server learned by the Wi-Fi STA. If the upstream DHCP lease
    // did not provide one, use the upstream gateway as its usual DNS forwarder.
    IPAddress upstream_dns = WiFi.dnsIP(0);
    if (upstream_dns == IPAddress(0, 0, 0, 0)) {
        upstream_dns = WiFi.gatewayIP();
    }
    if (upstream_dns == IPAddress(0, 0, 0, 0)) {
        ESP_LOGW(TAG, "No upstream DNS address yet; keeping current USB DHCP DNS");
        return false;
    }

    esp_err_t err = esp_netif_dhcps_stop(s_usb_netif);
    if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        ESP_LOGE(TAG, "Cannot stop USB DHCP server for DNS update: %s", esp_err_to_name(err));
        return false;
    }

    esp_netif_dns_info_t dns = {};
    dns.ip.type = IPADDR_TYPE_V4;
    IP4_ADDR(&dns.ip.u_addr.ip4, upstream_dns[0], upstream_dns[1],
             upstream_dns[2], upstream_dns[3]);

    err = esp_netif_set_dns_info(s_usb_netif, ESP_NETIF_DNS_MAIN, &dns);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Cannot set USB DHCP upstream DNS: %s", esp_err_to_name(err));
        esp_netif_dhcps_start(s_usb_netif);
        return false;
    }

    dhcps_offer_t offer_dns = OFFER_DNS;
    err = esp_netif_dhcps_option(s_usb_netif, ESP_NETIF_OP_SET,
                                 ESP_NETIF_DOMAIN_NAME_SERVER,
                                 &offer_dns, sizeof(offer_dns));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Cannot enable DNS option in USB DHCP: %s", esp_err_to_name(err));
        esp_netif_dhcps_start(s_usb_netif);
        return false;
    }

    err = esp_netif_dhcps_start(s_usb_netif);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Cannot restart USB DHCP server: %s", esp_err_to_name(err));
        return false;
    }

    ESP_LOGI(TAG, "USB DHCP DNS updated from upstream: %u.%u.%u.%u",
             upstream_dns[0], upstream_dns[1], upstream_dns[2], upstream_dns[3]);
    return true;
}

void on_wifi_event(arduino_event_t *event)
{
    if (event == nullptr) return;

    if (event->event_id == ARDUINO_EVENT_WIFI_STA_GOT_IP) {
        ESP_LOGI(TAG, "Wi-Fi STA has upstream IP; configuring USB DHCP DNS");
        refresh_usb_dhcp_dns();
    } else if (event->event_id == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "Wi-Fi STA disconnected; USB link remains local, internet pauses");
    }
}
} // namespace

extern "C" void app_main(void)
{
    initArduino();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    ESP_LOGI(TAG, "Installing native USB NCM device");
    const tinyusb_config_t tusb_cfg = TINYUSB_DEFAULT_CONFIG();
    ESP_ERROR_CHECK(tinyusb_driver_install(&tusb_cfg));

    tinyusb_net_config_t net_cfg = {
        .on_recv_callback = usb_to_lwip,
        .free_tx_buffer = tinyusb_tx_buffer_free,
        .user_context = nullptr,
    };
    memcpy(net_cfg.mac_addr, NCM_MAC, sizeof(NCM_MAC));
    ESP_ERROR_CHECK(tinyusb_net_init(&net_cfg));

    if (!start_usb_netif()) {
        ESP_LOGE(TAG, "USB NCM network interface startup failed");
        return;
    }

    char ssid[33] = {};
    char password[65] = {};
    if (!load_saved_wifi(ssid, sizeof(ssid), password, sizeof(password))) {
        ESP_LOGE(TAG, "USB host LAN is up, but upstream Wi-Fi credentials are unavailable");
        return;
    }

    WiFi.onEvent(on_wifi_event);
    WiFi.mode(WIFI_STA);
    WiFi.setHostname("AVA");
    WiFi.setAutoReconnect(true);
    WiFi.persistent(false);
    WiFi.begin(ssid, password);

    ESP_LOGI(TAG, "Router active; waiting for saved Wi-Fi STA connection");
    for (;;) {
        delay(1000);
    }
}
