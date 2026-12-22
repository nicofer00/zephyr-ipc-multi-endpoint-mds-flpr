zephyr_include_directories(include)

if(CONFIG_IPC_CHANNEL)
  zephyr_library()
  zephyr_library_sources(ipc_channel.c)
  zephyr_linker_sources(SECTIONS ipc_channel.ld)
endif()
