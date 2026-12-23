# ble_log module build: compiles the log stream service only when
# CONFIG_BLE_LOG is on.
if(CONFIG_BLE_LOG)
  zephyr_library()
  zephyr_library_sources(ble_log.c)
endif()
