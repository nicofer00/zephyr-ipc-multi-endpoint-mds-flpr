#ifndef IPC_CHANNEL_H_
#define IPC_CHANNEL_H_

/* Public API of the ipc_channel driver.
 *
 * Devicetree IPC channels: each "app,ipc-channel" node is one ipc_service
 * endpoint, opened and registered by the kernel at boot. App code only
 * attaches a receive handler (IPC_CHANNEL_RX_DEFINE), sends with
 * ipc_channel_send() and checks the link with ipc_channel_is_bound().
 */

#include <stdbool.h>
#include <stddef.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/sys/iterable_sections.h>

typedef void (*ipc_channel_rx_t)(const void *data, size_t len);

struct ipc_channel_rx {
	const struct device *dev;
	ipc_channel_rx_t fn;
};

/* Attach handler as the receive handler of the channel node with this label.
 * Runs on the IPC backend workqueue: keep it short and never block.
 * Not static on purpose: a second handler for the same label is a link error.
 */
#define IPC_CHANNEL_RX_DEFINE(node_label, handler)                                                 \
	const STRUCT_SECTION_ITERABLE(ipc_channel_rx, _ipc_channel_rx_##node_label) = {            \
		.dev = DEVICE_DT_GET(DT_NODELABEL(node_label)),                                    \
		.fn = handler,                                                                     \
	}

/* -ENOTCONN until the endpoint is bound; otherwise the ipc_service_send() result. */
int ipc_channel_send(const struct device *dev, const void *data, size_t len);

bool ipc_channel_is_bound(const struct device *dev);

#endif /* IPC_CHANNEL_H_ */
