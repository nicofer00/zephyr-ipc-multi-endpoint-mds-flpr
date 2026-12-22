/*
 * Linker snippet (added by CMakeLists.txt): collects every
 * IPC_CHANNEL_RX_DEFINE() entry into one ROM array that the driver walks
 * at init to find each channel's receive handler.
 */
#include <zephyr/linker/iterable_sections.h>

ITERABLE_SECTION_ROM(ipc_channel_rx, Z_LINK_ITERABLE_SUBALIGN)
