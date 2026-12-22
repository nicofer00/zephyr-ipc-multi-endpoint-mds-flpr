/*
 * ipc_channel driver: one Zephyr device per "app,ipc-channel" devicetree node.
 *
 * - Device init (POST_KERNEL) attaches the handler the app registered with
 *   IPC_CHANNEL_RX_DEFINE(); it does not touch the IPC link.
 * - A short-lived thread then opens each node's ipc_service instance and
 *   registers its endpoint, so the app never calls ipc_service itself.
 * - The bound callback sets the channel's bound flag and, with the
 *   log-bound property, prints "IPC: <ept-name> bound".
 * - ipc_channel_send() and ipc_channel_is_bound() are the runtime API.
 */
#define DT_DRV_COMPAT app_ipc_channel

#include <ipc_channel/ipc_channel.h>

#include <zephyr/ipc/ipc_service.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/printk.h>

LOG_MODULE_REGISTER(ipc_channel, CONFIG_IPC_CHANNEL_LOG_LEVEL);

struct ipc_channel_config {
	const struct device *ipc;
	const char *ept_name;
	bool log_bound;
};

struct ipc_channel_data {
	struct ipc_ept ept;
	struct ipc_ept_cfg ept_cfg;
	ipc_channel_rx_t rx;
	atomic_t bound;
};

static void ch_bound(void *priv)
{
	const struct device *dev = priv;
	const struct ipc_channel_config *cfg = dev->config;
	struct ipc_channel_data *data = dev->data;

	atomic_set(&data->bound, 1);
	if (cfg->log_bound) {
		printk("IPC: %s bound\n", cfg->ept_name);
	}
}

static void ch_received(const void *buf, size_t len, void *priv)
{
	const struct device *dev = priv;
	struct ipc_channel_data *data = dev->data;

	if (data->rx != NULL && buf != NULL && len > 0) {
		data->rx(buf, len);
	}
}

static void ch_error(const char *message, void *priv)
{
	const struct device *dev = priv;
	const struct ipc_channel_config *cfg = dev->config;

	LOG_ERR("%s: %s", cfg->ept_name, message);
}

int ipc_channel_send(const struct device *dev, const void *buf, size_t len)
{
	struct ipc_channel_data *data = dev->data;

	if (!atomic_get(&data->bound)) {
		return -ENOTCONN;
	}
	return ipc_service_send(&data->ept, buf, len);
}

bool ipc_channel_is_bound(const struct device *dev)
{
	struct ipc_channel_data *data = dev->data;

	return atomic_get(&data->bound) != 0;
}

/* Device init only attaches the link-time handler; it must not touch the IPC
 * link. On the icmsg-me initiator, ipc_service_register_endpoint() blocks
 * until the link handshake completes, which never happens inside POST_KERNEL
 * init (boot hangs before main). Open/register run in ipc_channel_thread.
 */
static int ipc_channel_init(const struct device *dev)
{
	struct ipc_channel_data *data = dev->data;

	STRUCT_SECTION_FOREACH(ipc_channel_rx, h) {
		if (h->dev == dev) {
			data->rx = h->fn;
		}
	}

	return 0;
}

static int ipc_channel_open(const struct device *dev)
{
	const struct ipc_channel_config *cfg = dev->config;
	struct ipc_channel_data *data = dev->data;
	int err;

	if (!device_is_ready(cfg->ipc)) {
		LOG_ERR("%s: IPC instance not ready", cfg->ept_name);
		return -ENODEV;
	}

	err = ipc_service_open_instance(cfg->ipc);
	if (err < 0 && err != -EALREADY) {
		LOG_ERR("%s: open instance failed (%d)", cfg->ept_name, err);
		return err;
	}

	data->ept_cfg.name = cfg->ept_name;
	data->ept_cfg.priv = (void *)dev;
	data->ept_cfg.cb.bound = ch_bound;
	data->ept_cfg.cb.received = ch_received;
	data->ept_cfg.cb.error = ch_error;

	/* May block until the link is up (initiator); bound arrives later. */
	err = ipc_service_register_endpoint(cfg->ipc, &data->ept, &data->ept_cfg);
	if (err < 0) {
		LOG_ERR("%s: register endpoint failed (%d)", cfg->ept_name, err);
		return err;
	}

	return 0;
}

#define IPC_CHANNEL_DEV_PTR(i) DEVICE_DT_INST_GET(i),

static const struct device *const ipc_channels[] = {
	DT_INST_FOREACH_STATUS_OKAY(IPC_CHANNEL_DEV_PTR)
};

static void ipc_channel_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (size_t i = 0; i < ARRAY_SIZE(ipc_channels); i++) {
		(void)ipc_channel_open(ipc_channels[i]);
	}
}

/* Starts after boot; exits once every channel is registered. */
K_THREAD_DEFINE(ipc_channel_tid, CONFIG_IPC_CHANNEL_THREAD_STACK_SIZE, ipc_channel_thread, NULL,
		NULL, NULL, CONFIG_IPC_CHANNEL_THREAD_PRIORITY, 0, 0);

#define IPC_CHANNEL_DEFINE(i)                                                                      \
	static struct ipc_channel_data ipc_channel_data_##i;                                       \
	static const struct ipc_channel_config ipc_channel_config_##i = {                          \
		.ipc = DEVICE_DT_GET(DT_INST_PHANDLE(i, ipc)),                                     \
		.ept_name = DT_INST_PROP(i, ept_name),                                             \
		.log_bound = DT_INST_PROP(i, log_bound),                                           \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(i, ipc_channel_init, NULL, &ipc_channel_data_##i,                    \
			      &ipc_channel_config_##i, POST_KERNEL,                                \
			      CONFIG_IPC_CHANNEL_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(IPC_CHANNEL_DEFINE)
