# devwall module build: compiles the NUS shell binding and wall only when
# CONFIG_DEVWALL is on.
if(CONFIG_DEVWALL)
  zephyr_library()
  zephyr_library_sources(devwall.c)
endif()
