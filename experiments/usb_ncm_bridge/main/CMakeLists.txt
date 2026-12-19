idf_component_register(
    SRCS "ava_usb_ncm_bridge.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES esp_wifi esp_netif nvs_flash
)
