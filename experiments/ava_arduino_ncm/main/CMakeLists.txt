idf_component_register(
    SRCS "app_main.cpp"
    INCLUDE_DIRS "."
    PRIV_REQUIRES arduino-esp32 esp_wifi esp_netif nvs_flash
)
