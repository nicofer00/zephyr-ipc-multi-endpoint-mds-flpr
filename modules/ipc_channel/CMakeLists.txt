# ipc_channel module build: exports include/ to every image that pulls in the
# module, and compiles the driver plus its linker snippet only when
# CONFIG_IPC_CHANNEL is on (i.e. the image has an "app,ipc-channel" node).
zephyr_include_directories(include)

if(CONFIG_IPC_CHANNEL)
  zephyr_library()
  zephyr_library_sources(ipc_channel.c)
  zephyr_linker_sources(SECTIONS ipc_channel.ld)
endif()
