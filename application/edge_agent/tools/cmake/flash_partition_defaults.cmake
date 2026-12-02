set(EDGE_AGENT_PROJECT_LOG_PREFIX "[edge_agent]")
set(EDGE_AGENT_FLASH_SIZE "")
set(EDGE_AGENT_BOARD_MANAGER_DEFAULTS "${CMAKE_SOURCE_DIR}/components/gen_bmgr_codes/board_manager.defaults")
if(EXISTS "${EDGE_AGENT_BOARD_MANAGER_DEFAULTS}")
    file(STRINGS "${EDGE_AGENT_BOARD_MANAGER_DEFAULTS}" _flash_line REGEX "^CONFIG_ESPTOOLPY_FLASHSIZE_(4|8|16|32)MB=y$")
    if(_flash_line)
        list(GET _flash_line 0 _flash_line)
        string(REGEX REPLACE "^CONFIG_ESPTOOLPY_FLASHSIZE_((4|8|16|32)MB)=y$" "\\1" EDGE_AGENT_FLASH_SIZE "${_flash_line}")
    endif()
endif()

if(EDGE_AGENT_LINGTTS_SDK)
    set(EDGE_AGENT_PARTITION_FILE "partitions_lingtts_16MB.csv")
    set(EDGE_AGENT_FLASH_OVERRIDE "CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y\n")
elseif(EDGE_AGENT_FLASH_SIZE)
    set(EDGE_AGENT_PARTITION_FILE "partitions_${EDGE_AGENT_FLASH_SIZE}.csv")
    set(EDGE_AGENT_FLASH_OVERRIDE "CONFIG_ESPTOOLPY_FLASHSIZE_${EDGE_AGENT_FLASH_SIZE}=y\n")
endif()

if(EDGE_AGENT_PARTITION_FILE)
    set(EDGE_AGENT_SDKCONFIG_FILE "${CMAKE_SOURCE_DIR}/sdkconfig")
    if(SDKCONFIG)
        get_filename_component(EDGE_AGENT_SDKCONFIG_FILE "${SDKCONFIG}" ABSOLUTE BASE_DIR "${CMAKE_SOURCE_DIR}")
    endif()
    if(EDGE_AGENT_LINGTTS_SDK AND NOT EXISTS "${EDGE_AGENT_SDKCONFIG_FILE}" AND
       EXISTS "${CMAKE_SOURCE_DIR}/sdkconfig")
        configure_file("${CMAKE_SOURCE_DIR}/sdkconfig" "${EDGE_AGENT_SDKCONFIG_FILE}" COPYONLY)
    endif()
    if(EXISTS "${EDGE_AGENT_SDKCONFIG_FILE}")
        file(READ "${EDGE_AGENT_SDKCONFIG_FILE}" _original_config)
        string(REGEX REPLACE "(^|\n)(# )?CONFIG_PARTITION_TABLE_(FILENAME|CUSTOM(_FILENAME)?|SINGLE_APP[^ =\n]*|TWO_OTA[^ =\n]*)[ =][^\n]*"
            "\\1" _config "${_original_config}")
        string(REGEX MATCH "(^|\n)CONFIG_ESPTOOLPY_FLASHSIZE_([0-9]+)MB=y(\n|$)" _saved_flash "${_original_config}")
        set(_saved_flash_mb "${CMAKE_MATCH_2}")
        string(REGEX REPLACE "MB$" "" _board_flash_mb "${EDGE_AGENT_FLASH_SIZE}")
        set(_config_flash "${EDGE_AGENT_FLASH_OVERRIDE}")
        if(NOT EDGE_AGENT_LINGTTS_SDK AND _saved_flash AND NOT _saved_flash_mb LESS _board_flash_mb)
            set(_config_flash "CONFIG_ESPTOOLPY_FLASHSIZE_${_saved_flash_mb}MB=y\n")
        endif()
        string(REGEX REPLACE "(^|\n)(# )?CONFIG_ESPTOOLPY_FLASHSIZE(_[0-9]+MB)?[ =][^\n]*" "\\1" _config "${_config}")
        string(REGEX REPLACE "\n\n\n+" "\n\n" _config "${_config}")
        string(STRIP "${_config}" _config)
        string(APPEND _config "\n\n${_config_flash}"
            "CONFIG_PARTITION_TABLE_CUSTOM=y\n"
            "CONFIG_PARTITION_TABLE_CUSTOM_FILENAME=\"${EDGE_AGENT_PARTITION_FILE}\"\n")
        if(NOT _config STREQUAL _original_config)
            file(WRITE "${EDGE_AGENT_SDKCONFIG_FILE}" "${_config}")
        endif()
    endif()

    set(EDGE_AGENT_PARTITION_DEFAULTS "${CMAKE_BINARY_DIR}/edge_agent_partition_auto.defaults")
    file(WRITE "${EDGE_AGENT_PARTITION_DEFAULTS}"
        "# Auto-generated from flash size selection. Do not edit.\n"
        "CONFIG_PARTITION_TABLE_CUSTOM=y\n"
        "CONFIG_PARTITION_TABLE_CUSTOM_FILENAME=\"${EDGE_AGENT_PARTITION_FILE}\"\n"
        "${EDGE_AGENT_FLASH_OVERRIDE}")

    if(SDKCONFIG_DEFAULTS)
        set(SDKCONFIG_DEFAULTS "${SDKCONFIG_DEFAULTS};${EDGE_AGENT_PARTITION_DEFAULTS}")
    elseif(NOT "$ENV{SDKCONFIG_DEFAULTS}" STREQUAL "")
        set(SDKCONFIG_DEFAULTS "$ENV{SDKCONFIG_DEFAULTS};${EDGE_AGENT_PARTITION_DEFAULTS}")
    else()
        set(SDKCONFIG_DEFAULTS "${CMAKE_SOURCE_DIR}/sdkconfig.defaults;${EDGE_AGENT_PARTITION_DEFAULTS}")
    endif()

    message(STATUS "${EDGE_AGENT_PROJECT_LOG_PREFIX} Partition table auto-selected: ${EDGE_AGENT_PARTITION_FILE}")
endif()
