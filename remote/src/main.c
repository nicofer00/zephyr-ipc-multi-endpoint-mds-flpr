#include "flpr_ipc_proto.h"

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

#include <ipc_channel/ipc_channel.h>
#include <zephyr/shell/shell.h>

#define STACKSIZE 2048
#define PRIORITY  K_PRIO_PREEMPT(2)

/* Endpoints come from devicetree ("app,ipc-channel"), opened at boot. */
static const struct device *const ch_log = DEVICE_DT_GET(DT_NODELABEL(flpr_log));
static const struct device *const ch_ctrl = DEVICE_DT_GET(DT_NODELABEL(flpr_ctrl));

static uint32_t heartbeat;

int flpr_remote_send_log(const char *text, size_t len)
{
	if (text == NULL || len == 0) {
		return -EINVAL;
	}

	if (len > FLPR_LOG_MAX_LEN) {
		len = FLPR_LOG_MAX_LEN;
	}

	return ipc_channel_send(ch_log, text, len);
}

static int send_ctrl(uint8_t opcode, uint8_t seq, const void *payload, uint16_t payload_len)
{
	uint8_t buf[sizeof(struct flpr_ctrl_hdr) + sizeof(struct flpr_stats) + FLPR_LOG_MAX_LEN];
	struct flpr_ctrl_hdr *hdr = (struct flpr_ctrl_hdr *)buf;

	if (payload_len > (sizeof(buf) - sizeof(*hdr))) {
		return -EINVAL;
	}

	hdr->opcode = opcode;
	hdr->seq = seq;
	hdr->len = payload_len;
	if (payload_len && payload != NULL) {
		memcpy(buf + sizeof(*hdr), payload, payload_len);
	}

	return ipc_channel_send(ch_ctrl, buf, sizeof(*hdr) + payload_len);
}

static int send_log_line(const char *text)
{
	return flpr_remote_send_log(text, text ? strlen(text) : 0);
}

static void send_stats(void)
{
	struct flpr_stats stats = {
		.uptime_ms = k_uptime_get_32(),
		.heartbeat = ++heartbeat,
		.free_stack = 0,
	};

	(void)send_ctrl(FLPR_CTRL_OPCODE_STATS, 0, &stats, sizeof(stats));
}

static void ctrl_rx(const void *data, size_t len)
{
	if (len < sizeof(struct flpr_ctrl_hdr)) {
		return;
	}

	const struct flpr_ctrl_hdr *hdr = data;
	const uint8_t *payload = (const uint8_t *)data + sizeof(*hdr);

	switch (hdr->opcode) {
	case FLPR_CTRL_OPCODE_PING:
		(void)send_ctrl(FLPR_CTRL_OPCODE_PONG, hdr->seq, NULL, 0);
		break;
	case FLPR_CTRL_OPCODE_STATS_REQ:
		send_stats();
		break;
	case FLPR_CTRL_OPCODE_LOG_REQ: {
		char line[FLPR_LOG_MAX_LEN + 1];
		uint16_t n = hdr->len;

		if (n > FLPR_LOG_MAX_LEN) {
			n = FLPR_LOG_MAX_LEN;
		}
		if (n > 0) {
			memcpy(line, payload, n);
		}
		line[n] = '\0';
		printk("REMOTE log-req: %s\n", line);
		(void)send_log_line(line);
		break;
	}
	default:
		break;
	}
}

IPC_CHANNEL_RX_DEFINE(flpr_ctrl, ctrl_rx);

static void heartbeat_entry(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	while (1) {
		if (ipc_channel_is_bound(ch_ctrl)) {
			send_stats();
		}
		if (ipc_channel_is_bound(ch_log)) {
			char msg[48];

			snprintk(msg, sizeof(msg), "FLPR heartbeat %u", heartbeat);
			(void)send_log_line(msg);
			printk("%s\n", msg);
		}
		k_sleep(K_SECONDS(5));
	}
}

K_THREAD_DEFINE(hb_tid, STACKSIZE, heartbeat_entry, NULL, NULL, NULL, PRIORITY, 0, 0);

int main(void)
{
	printk("FLPR remote IPC stub starting\n");
	return 0;
}

/* SPIKE: a command registered on the FLPR, run from the app's CDC1 port. */
static int cmd_hb(const struct shell *sh, size_t argc, char **argv)
{
	shell_print(sh, "heartbeat=%u uptime=%u ms", heartbeat, k_uptime_get_32());
	return 0;
}
SHELL_CMD_REGISTER(hb, NULL, "FLPR heartbeat count", cmd_hb);
