idf_component_register(
    SRCS "app_chat_help.c" "device_status.c" "token_usage.c"
         "app_cloud_media.c" "cloud_media_store.c" "cloud_media_http.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "."
    REQUIRES claw_event_router
    PRIV_REQUIRES app_claw claw_cap claw_core esp_http_client esp_partition esp_system esp_timer heap mbedtls nvs_flash
)

if(EDGE_AGENT_LINGTTS_SDK)
    set(lingtts_component "${EDGE_AGENT_LINGTTS_SDK}/components/lingtts")
    set(lingtts_library "${lingtts_component}/lib/esp32s3/liblingtts.a")
    if(NOT EXISTS "${lingtts_library}" OR NOT EXISTS "${lingtts_component}/include/lingtts_engine.h")
        message(FATAL_ERROR "EDGE_AGENT_LINGTTS_SDK must point to the extracted LingTTS 0.2.0-rc2 community SDK")
    endif()
    target_sources(${COMPONENT_LIB} PRIVATE "app_lingtts.c")
    target_include_directories(${COMPONENT_LIB} PRIVATE "${lingtts_component}/include")
    target_compile_definitions(${COMPONENT_LIB} PUBLIC EDGE_AGENT_LINGTTS=1)
    add_prebuilt_library(edge_lingtts "${lingtts_library}" PRIV_REQUIRES esp_timer heap esp_partition spi_flash efuse esp_hw_support)
    target_link_libraries(${COMPONENT_LIB} PRIVATE edge_lingtts idf::esp_wifi)
endif()
