idf_component_register(SRCS "app_market.c" INCLUDE_DIRS "include"
    REQUIRES app_hello PRIV_REQUIRES app_config esp_http_client esp_wifi esp_event esp_netif mbedtls nvs_flash)