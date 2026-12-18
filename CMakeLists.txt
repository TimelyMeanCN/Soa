set(soa_sources
    "soa.c"
    "soa_router.c"
    "soa_onipc.c"
    "soa_oncan.c"
    "soa_onuart.c")
idf_component_register(SRCS ${soa_sources}
    INCLUDE_DIRS "."
    PRIV_REQUIRES canard freertos esp_timer hw esp_wifi esp_netif esp_event)

# Build wireless transport only when explicitly enabled.
if(CONFIG_SOA_ESPNOW_ENABLED)
    target_sources(${COMPONENT_LIB} PRIVATE "soa_onespnow.c")
endif()
