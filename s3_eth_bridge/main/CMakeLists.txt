idf_component_register(SRCS "main.c" "s3_ota.c" "s3_dbglog.c" "s3_codec.c"
                            "../../lyrat_resend/main/ota_link.c" "../../lyrat_resend/main/ota_sha256.c"
                            "../../lyrat_resend/main/dbg_log.c"
                       PRIV_INCLUDE_DIRS "../../lyrat_resend/main"
                       REQUIRES app_update esp_app_format esp_driver_gpio esp_driver_i2s esp_driver_spi esp_driver_uart
                                esp_eth esp_event esp_wifi esp_netif esp_partition esp_timer log lwip nvs_flash)
# Variant D step 1 (lyrat_resend/docs/U1_STEP1.md): idf.py -B build_d -D S3_BUS_SLOT_BITS=32 listens to U1's 32-bit slots.
if(DEFINED S3_BUS_SLOT_BITS)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE S3_BUS_SLOT_BITS=${S3_BUS_SLOT_BITS})
endif()
