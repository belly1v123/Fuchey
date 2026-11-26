# Fuchey — blelink IDF component: "Fuchey Link" BLE GATT service for the
# companion app (Bluedroid). Carries the same @@{json}*crc32 lines as USB.
idf_component_register(SRCS "blelink.c"
                    INCLUDE_DIRS "."
                    PRIV_REQUIRES bt nvs_flash esp_timer)
