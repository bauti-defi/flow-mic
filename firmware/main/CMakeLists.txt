idf_component_register(SRCS "main.c" "identity.c" "wakeword.c" INCLUDE_DIRS ".")
# main depends on every component implicitly; just add mbedtls (built into ESP-IDF).
target_link_libraries(${COMPONENT_LIB} PRIVATE mbedtls)

# Wi-Fi credentials live outside the repo (default ~/.config/flowmic/wifi_secrets.h, mode 0600).
if(DEFINED ENV{FLOWMIC_SECRETS_DIR})
    set(FLOWMIC_SECRETS_DIR "$ENV{FLOWMIC_SECRETS_DIR}")
else()
    set(FLOWMIC_SECRETS_DIR "$ENV{HOME}/.config/flowmic")
endif()
if(NOT EXISTS "${FLOWMIC_SECRETS_DIR}/wifi_secrets.h")
    message(FATAL_ERROR "Missing ${FLOWMIC_SECRETS_DIR}/wifi_secrets.h (defines FLOWMIC_PSK)")
endif()
target_include_directories(${COMPONENT_LIB} PRIVATE "${FLOWMIC_SECRETS_DIR}")

# Bench builds only: `idf.py -DFLOWMIC_SELFTEST=1 build` simulates push-to-talk on a timer.
if(FLOWMIC_SELFTEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE FLOWMIC_SELFTEST=1)
endif()
