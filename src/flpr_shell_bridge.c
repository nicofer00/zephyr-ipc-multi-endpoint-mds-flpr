/*
 * SPIKE: bridges USB CDC1 to the FLPR's Zephyr shell. Bytes typed on CDC1 go
 * to the "remote shell" IPC endpoint (flpr_shell channel); shell output from
 * the FLPR is written back to CDC1.
 */
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>

#include <ipc_channel/ipc_channel.h>

static const struct device *const ch_shell = DEVICE_DT_GET(DT_NODELABEL(flpr_shell));
static const struct device *const cdc1 = DEVICE_DT_GET(DT_NODELABEL(cdc_acm_uart1));

static void shell_rx(const void *data, size_t len)
{
	const uint8_t *p = data;

	for (size_t i = 0; i < len; i++) {
		uart_poll_out(cdc1, p[i]);
	}
}
IPC_CHANNEL_RX_DEFINE(flpr_shell, shell_rx);

/* CDC RX callback runs on the CDC ACM workqueue, not in an ISR, so it may
 * call ipc_service_send() directly.
 */
static void cdc1_irq(const struct device *dev, void *user_data)
{
	uint8_t buf[32];
	int n;

	ARG_UNUSED(user_data);

	while (uart_irq_update(dev) && uart_irq_rx_ready(dev)) {
		n = uart_fifo_read(dev, buf, sizeof(buf));
		if (n <= 0) {
			break;
		}
		(void)ipc_channel_send(ch_shell, buf, n);
	}
}

static int flpr_shell_bridge_init(void)
{
	if (!device_is_ready(cdc1)) {
		return -ENODEV;
	}
	uart_irq_callback_set(cdc1, cdc1_irq);
	uart_irq_rx_enable(cdc1);
	return 0;
}
SYS_INIT(flpr_shell_bridge_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
