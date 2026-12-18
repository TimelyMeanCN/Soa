set(soa_sources
    "soa.c"
    "soa_router.c"
    "esp32_can/canard/canard.c"
    "tp_esp32_freertos/soa_onipc.c"
    "tp_esp32_freertos/soa_oncan.c"
    "tp_esp32_freertos/soa_onuart.c")
idf_component_register(SRCS ${soa_sources}
    INCLUDE_DIRS "." "tp_esp32_freertos" "esp32_can/canard"
    PRIV_REQUIRES freertos esp_timer hw esp_wifi esp_netif esp_event)

# Build wireless transport only when explicitly enabled.
if(CONFIG_SOA_ESPNOW_ENABLED)
    target_sources(${COMPONENT_LIB} PRIVATE "tp_esp32_freertos/soa_onespnow.c")
endif()
