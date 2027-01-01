#include "Ava_USB_NCM.h"

#if defined(AVA_USB_NCM_ENABLED) && AVA_USB_NCM_ENABLED

#include <Arduino.h>
#include <WiFi.h>
#include <USB.h>
#include <esp32-hal-tinyusb.h>
#include <esp_err.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <lwip/ip4_addr.h>
#include <dhcpserver/dhcpserver.h>
#include <class/net/ncm.h>
#include <class/net/net_device.h>

#include <stdlib.h>
#include <string.h>

namespace {
constexpr char TAG[] = "AVA_NCM";
constexpr uint8_t HOST_MAC[6] = {0x02, 0x41, 0x56, 0x41, 0x00, 0x01};
constexpr uint8_t NETIF_MAC[6] = {0x02, 0x41, 0x56, 0x41, 0x00, 0x02};

esp_netif_t *s_usb_netif = nullptr;
esp_netif_driver_base_t s_usb_driver_base = {};
esp_netif_ip_info_t s_usb_ip = {};

bool s_started = false;
bool s_dhcp_running = false;
bool s_wifi_connected = false;
bool s_napt_enabled = false;
bool s_dns_configured = false;
uint32_t s_last_napt_attempt = 0;
uint32_t s_last_dns_attempt = 0;

uint8_t s_string_interface = 0;
uint8_t s_string_mac = 0;
uint8_t s_ep_out = 0;
uint8_t s_ep_in = 0;
uint8_t s_ep_notify = 0;

uint16_t ncm_descriptor(uint8_t *dst, uint8_t *itf)
{
    if (dst == nullptr || itf == nullptr ||
        s_string_interface == 0 || s_string_mac == 0 ||
        s_ep_out == 0 || s_ep_in == 0 || s_ep_notify == 0) {
        return 0;
    }

    TUD_CDC_NCM_DESCRIPTOR(
        *itf,
        s_string_interface,
        s_string_mac,
        s_ep_notify,
        8,
        s_ep_out,
        s_ep_in,
        64,
        1514,
        8,
        0
    );

    *itf = static_cast<uint8_t>(*itf + 2);
    return TUD_CDC_NCM_DESC_LEN;
}

esp_err_t usb_netif_transmit(void *, void *buffer, size_t len)
{
    if (buffer == nullptr || len == 0 || len > UINT16_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    const uint16_t packet_size = static_cast<uint16_t>(len);
    if (!tud_network_can_xmit(packet_size)) {
        return ESP_ERR_NO_MEM;
    }

    // TinyUSB may consume the frame after this callback returns.
    // Keep a private copy instead of retaining an lwIP-owned pbuf.
    void *owned = malloc(len);
    if (owned == nullptr) {
        return ESP_ERR_NO_MEM;
    }

    memcpy(owned, buffer, len);
    tud_network_xmit(owned, packet_size);
    return ESP_OK;
}

void usb_netif_free_rx(void *, void *buffer)
{
    free(buffer);
}

esp_err_t usb_netif_post_attach(
    esp_netif_t *netif,
    esp_netif_iodriver_handle handle)
{
    auto *base = static_cast<esp_netif_driver_base_t *>(handle);
    base->netif = netif;

    esp_netif_driver_ifconfig_t driver_cfg = {};
    driver_cfg.handle = nullptr;
    driver_cfg.transmit = usb_netif_transmit;
    driver_cfg.transmit_wrap = nullptr;
    driver_cfg.driver_free_rx_buffer = usb_netif_free_rx;
    driver_cfg.driver_set_mac_filter = nullptr;

    return esp_netif_set_driver_config(netif, &driver_cfg);
}

bool stop_usb_dhcp()
{
    if (!s_dhcp_running) {
        return true;
    }

    const esp_err_t err = esp_netif_dhcps_stop(s_usb_netif);
    if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        ESP_LOGE(TAG, "DHCP stop failed: %s", esp_err_to_name(err));
        return false;
    }

    s_dhcp_running = false;
    return true;
}

bool start_usb_dhcp()
{
    if (s_dhcp_running) {
        return true;
    }

    const esp_err_t err = esp_netif_dhcps_start(s_usb_netif);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "DHCP start failed: %s", esp_err_to_name(err));
        return false;
    }

    s_dhcp_running = true;
    return true;
}

bool set_usb_dhcp_dns(bool enabled)
{
    if (s_usb_netif == nullptr) {
        return false;
    }

    dhcps_offer_t offer_dns = static_cast<dhcps_offer_t>(0);
    IPAddress upstream_dns(0, 0, 0, 0);

    // Resolve the upstream DNS before touching DHCP. During Wi-Fi
    // association the DNS address can briefly be unavailable; in that
    // case keep the existing DHCP server running and retry later.
    if (enabled) {
        upstream_dns = WiFi.dnsIP(0);
        if (upstream_dns == IPAddress(0, 0, 0, 0)) {
            upstream_dns = WiFi.gatewayIP();
        }

        if (upstream_dns == IPAddress(0, 0, 0, 0)) {
            ESP_LOGW(TAG, "Upstream DNS not ready; keeping USB DHCP unchanged");
            return false;
        }
    } else {
        ESP_LOGI(TAG, "USB DHCP DNS disabled while Wi-Fi is offline");
    }

    if (!stop_usb_dhcp()) {
        return false;
    }

    if (enabled) {
        esp_netif_dns_info_t dns = {};
        dns.ip.type = IPADDR_TYPE_V4;
        IP4_ADDR(
            &dns.ip.u_addr.ip4,
            upstream_dns[0],
            upstream_dns[1],
            upstream_dns[2],
            upstream_dns[3]
        );

        const esp_err_t dns_err =
            esp_netif_set_dns_info(s_usb_netif, ESP_NETIF_DNS_MAIN, &dns);

        if (dns_err != ESP_OK) {
            ESP_LOGE(TAG, "Setting DHCP DNS failed: %s",
                     esp_err_to_name(dns_err));
            start_usb_dhcp();
            return false;
        }

        offer_dns = OFFER_DNS;
        ESP_LOGI(
            TAG,
            "USB DHCP DNS: %u.%u.%u.%u",
            upstream_dns[0],
            upstream_dns[1],
            upstream_dns[2],
            upstream_dns[3]
        );
    }

    const esp_err_t option_err = esp_netif_dhcps_option(
        s_usb_netif,
        ESP_NETIF_OP_SET,
        ESP_NETIF_DOMAIN_NAME_SERVER,
        &offer_dns,
        sizeof(offer_dns)
    );

    if (option_err != ESP_OK) {
        ESP_LOGE(TAG, "Setting DHCP DNS option failed: %s",
                 esp_err_to_name(option_err));
        start_usb_dhcp();
        return false;
    }

    return start_usb_dhcp();
}

bool start_usb_netif()
{
    IP4_ADDR(
        reinterpret_cast<ip4_addr_t *>(&s_usb_ip.ip),
        192, 168, 7, 1
    );
    IP4_ADDR(
        reinterpret_cast<ip4_addr_t *>(&s_usb_ip.gw),
        192, 168, 7, 1
    );
    IP4_ADDR(
        reinterpret_cast<ip4_addr_t *>(&s_usb_ip.netmask),
        255, 255, 255, 0
    );

    static const esp_netif_inherent_config_t base_cfg = {
        .flags = static_cast<esp_netif_flags_t>(
            ESP_NETIF_DHCP_SERVER | ESP_NETIF_FLAG_AUTOUP
        ),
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

    esp_err_t err = esp_netif_attach(s_usb_netif, &s_usb_driver_base);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "USB netif attach failed: %s", esp_err_to_name(err));
        return false;
    }

    err = esp_netif_set_mac(
        s_usb_netif,
        const_cast<uint8_t *>(NETIF_MAC)
    );
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "USB netif MAC setup failed: %s", esp_err_to_name(err));
        return false;
    }

    err = esp_netif_set_ip_info(s_usb_netif, &s_usb_ip);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "USB netif IP setup failed: %s", esp_err_to_name(err));
        return false;
    }

    // DHCP is always available, even before Wi-Fi connects.
    dhcps_offer_t no_dns = static_cast<dhcps_offer_t>(0);
    err = esp_netif_dhcps_option(
        s_usb_netif,
        ESP_NETIF_OP_SET,
        ESP_NETIF_DOMAIN_NAME_SERVER,
        &no_dns,
        sizeof(no_dns)
    );
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "USB DHCP initialization failed: %s", esp_err_to_name(err));
        return false;
    }

    if (!start_usb_dhcp()) {
        return false;
    }

    ESP_LOGI(TAG, "USB LAN ready at 192.168.7.1/24; DHCP active");
    return true;
}

void service_upstream_wifi()
{
    if (s_usb_netif == nullptr) {
        return;
    }

    const bool connected = WiFi.status() == WL_CONNECTED;
    const uint32_t now = millis();

    if (connected != s_wifi_connected) {
        s_wifi_connected = connected;
        s_dns_configured = false;

        if (connected) {
            ESP_LOGI(TAG, "Wi-Fi upstream connected; enabling USB routing");
        } else {
            ESP_LOGW(TAG, "Wi-Fi upstream disconnected; USB LAN remains active");

        }
    }

    if (!connected) {
        if (s_napt_enabled && now - s_last_napt_attempt >= 5000) {
            s_last_napt_attempt = now;
            const esp_err_t err = esp_netif_napt_disable(s_usb_netif);
            if (err == ESP_OK) {
                s_napt_enabled = false;
                ESP_LOGI(TAG, "USB IPv4 NAPT disabled");
            } else {
                ESP_LOGE(TAG, "NAPT disable failed: %s", esp_err_to_name(err));
            }
        }

        if (!s_dns_configured && now - s_last_dns_attempt >= 5000) {
            s_last_dns_attempt = now;
            s_dns_configured = set_usb_dhcp_dns(false);
        }
        return;
    }

    if (!s_napt_enabled && now - s_last_napt_attempt >= 5000) {
        s_last_napt_attempt = now;
        const esp_err_t err = esp_netif_napt_enable(s_usb_netif);
        if (err == ESP_OK) {
            s_napt_enabled = true;
            ESP_LOGI(TAG, "USB IPv4 NAPT enabled");
        } else {
            ESP_LOGE(TAG, "NAPT enable failed: %s", esp_err_to_name(err));
        }
    }

    if (!s_dns_configured && now - s_last_dns_attempt >= 5000) {
        s_last_dns_attempt = now;
        s_dns_configured = set_usb_dhcp_dns(true);
    }
}
} // namespace

extern "C" bool tud_network_recv_cb(const uint8_t *src, uint16_t size)
{
    if (src == nullptr || size == 0 || s_usb_netif == nullptr) {
        return false;
    }

    // TinyUSB owns/reuses its OUT buffer. Hand lwIP a separate allocation.
    void *owned = malloc(size);
    if (owned == nullptr) {
        ESP_LOGW(TAG, "Dropping USB RX frame: no memory");
        tud_network_recv_renew();
        return true;
    }

    memcpy(owned, src, size);
    const esp_err_t err = esp_netif_receive(s_usb_netif, owned, size, nullptr);

    if (err != ESP_OK) {
        // esp_netif_receive() releases the supplied buffer through
        // driver_free_rx_buffer on its error path as well.
        ESP_LOGW(TAG, "USB RX delivery failed: %s", esp_err_to_name(err));
    }

    // The original TinyUSB buffer is no longer referenced after the copy.
    tud_network_recv_renew();
    return true;
}

extern "C" uint16_t tud_network_xmit_cb(
    uint8_t *dst,
    void *ref,
    uint16_t arg)
{
    if (dst == nullptr || ref == nullptr || arg == 0) {
        free(ref);
        return 0;
    }

    memcpy(dst, ref, arg);
    free(ref);
    return arg;
}

extern "C" bool tud_network_default_link_state_cb(void)
{
    return true;
}

bool avaNcmBegin()
{
    if (s_started) {
        return true;
    }

    // Reserve one duplex endpoint for bulk traffic and one IN endpoint
    // for NCM notifications before TinyUSB builds the configuration.
    s_ep_out = tinyusb_get_free_duplex_endpoint();
    const uint8_t ep_notify = tinyusb_get_free_in_endpoint();

    if (s_ep_out == 0 || ep_notify == 0) {
        ESP_LOGE(TAG, "Unable to reserve NCM endpoints");
        return false;
    }

    s_ep_in = static_cast<uint8_t>(s_ep_out | 0x80);
    s_ep_notify = static_cast<uint8_t>(ep_notify | 0x80);

    s_string_interface = tinyusb_add_string_descriptor("AVA USB NCM");
    s_string_mac = tinyusb_add_string_descriptor("024156410001");

    if (s_string_interface == 0 || s_string_mac == 0) {
        ESP_LOGE(TAG, "Unable to register NCM string descriptors");
        return false;
    }

    memcpy(tud_network_mac_address, HOST_MAC, sizeof(HOST_MAC));

    const esp_err_t descriptor_err = tinyusb_enable_interface(
        USB_INTERFACE_CUSTOM,
        TUD_CDC_NCM_DESC_LEN,
        ncm_descriptor
    );

    if (descriptor_err != ESP_OK) {
        ESP_LOGE(TAG, "NCM descriptor registration failed: %s",
                 esp_err_to_name(descriptor_err));
        return false;
    }

    // WiFi.mode() in avaWiFiBegin() already initialized ESP-NETIF and
    // the default event loop. Do not initialize either subsystem again.
    if (!start_usb_netif()) {
        return false;
    }

    if (!USB.begin()) {
        ESP_LOGE(TAG, "Native USB/TinyUSB startup failed");
        return false;
    }

    tud_network_link_state(0, true);
    s_started = true;
    s_wifi_connected = false;

    ESP_LOGI(TAG, "USB NCM device started; host LAN is 192.168.7.1/24");
    return true;
}

void avaNcmUpdate()
{
    if (!s_started) {
        return;
    }

    service_upstream_wifi();
}

#else

// The normal AVA environment uses USB Serial/JTAG (ARDUINO_USB_MODE=1).
// Keep its existing USB console untouched; NCM is enabled only in ava_ncm.
bool avaNcmBegin()
{
    return true;
}

void avaNcmUpdate()
{
}

#endif
