idf_component_register(SRCS "main.c"
                    INCLUDE_DIRS "."
                    REQUIRES esp_adc esp_http_client esp_wifi
                             esp_event esp_netif nvs_flash cjson mbedtls
                             esp-idf-lib__dht)