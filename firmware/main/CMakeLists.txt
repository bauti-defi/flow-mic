idf_component_register(SRCS "main.c" "identity.c" "wakeword.c" INCLUDE_DIRS ".")
# main depends on every component implicitly; just add mbedtls (built into ESP-IDF).
target_link_libraries(${COMPONENT_LIB} PRIVATE mbedtls)

# Wi-Fi credentials live outside the repo (default ~/.config/espmic/wifi_secrets.h, mode 0600).
if(DEFINED ENV{ESPMIC_SECRETS_DIR})
    set(ESPMIC_SECRETS_DIR "$ENV{ESPMIC_SECRETS_DIR}")
else()
    set(ESPMIC_SECRETS_DIR "$ENV{HOME}/.config/espmic")
endif()
if(NOT EXISTS "${ESPMIC_SECRETS_DIR}/wifi_secrets.h")
    message(FATAL_ERROR "Missing ${ESPMIC_SECRETS_DIR}/wifi_secrets.h (defines WIFI_SSID and WIFI_PASS)")
endif()
target_include_directories(${COMPONENT_LIB} PRIVATE "${ESPMIC_SECRETS_DIR}")

# Bench builds only: `idf.py -DESPMIC_SELFTEST=1 build` simulates push-to-talk on a timer.
if(ESPMIC_SELFTEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE ESPMIC_SELFTEST=1)
endif()
