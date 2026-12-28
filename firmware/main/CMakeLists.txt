set(srcs "main.c" "identity.c" "epaper.c")
if(CONFIG_FLOWMIC_WAKE_WORD)
    list(APPEND srcs "wakeword.c")
endif()

idf_component_register(SRCS ${srcs} INCLUDE_DIRS "."
                    PRIV_REQUIRES
                        esp_driver_gpio esp_driver_i2c esp_driver_i2s esp_driver_spi
                        esp_driver_usb_serial_jtag
                        esp_adc esp_lcd esp_wifi esp_netif esp_event esp_timer
                        nvs_flash mbedtls mdns lwip espressif__esp_codec_dev
                        esp_system esp_hw_support heap log)

# No build-time secrets: Wi-Fi credentials and the paired computer public key are provisioned
# over USB serial (FLOWMIC_WIFI / FLOWMIC_PAIR) and stored in device NVS.

# Bench builds only: `idf.py -DFLOWMIC_SELFTEST=1 build` simulates push-to-talk on a timer.
if(FLOWMIC_SELFTEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE FLOWMIC_SELFTEST=1)
endif()
