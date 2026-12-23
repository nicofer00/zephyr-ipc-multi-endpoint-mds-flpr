/*
 * ble_log module: streams log output over a custom GATT notify service.
 *
 * - A non-autostart log backend formats INF+ lines into a ring buffer; the
 *   system workqueue drains it with non-blocking notifies to every
 *   subscribed link, so a slow link drops bytes instead of stalling logging.
 * - With CONFIG_BLE_LOG_DFU_PAUSE the stream pauses while an MCUmgr image
 *   upload runs, so DFU keeps the link.
 * - Starts itself at boot (SYS_INIT); the app calls nothing.
 * - With CONFIG_BLE_LOG_SHELL, "blelog" shell commands show stats and
 *   generate test lines.
 */
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_backend.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/logging/log_output.h>
#if defined(CONFIG_BLE_LOG_DFU_PAUSE)
#include <zephyr/mgmt/mcumgr/mgmt/callbacks.h>
#include <zephyr/mgmt/mcumgr/grp/img_mgmt/img_mgmt_callbacks.h>
#endif
#include <zephyr/shell/shell.h>
#include <zephyr/sys/ring_buffer.h>
#include <zephyr/sys/util.h>
#include <stdlib.h>
#include <string.h>

LOG_MODULE_REGISTER(ble_log, CONFIG_BLE_LOG_LOG_LEVEL);

/* ------------------------------------------------------------------------ */
/* Log stream service                                                        */
/* ------------------------------------------------------------------------ */

/* Own UUIDs: Zephyr's LOG_BACKEND_BLE reuses the NUS UUIDs and would clash
 * with the NUS shell service.
 */
#define BLE_LOG_SVC_UUID_VAL                                                                       \
	BT_UUID_128_ENCODE(0x8e7f1a50, 0x087a, 0x44c9, 0xb292, 0xa2c628fdd9b0)
#define BLE_LOG_TX_UUID_VAL                                                                        \
	BT_UUID_128_ENCODE(0x8e7f1a51, 0x087a, 0x44c9, 0xb292, 0xa2c628fdd9b0)

static atomic_t log_subscribed;

static void log_ccc_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
	ARG_UNUSED(attr);
	atomic_set(&log_subscribed, value == BT_GATT_CCC_NOTIFY);
}

BT_GATT_SERVICE_DEFINE(ble_log_svc,
	BT_GATT_PRIMARY_SERVICE(BT_UUID_DECLARE_128(BLE_LOG_SVC_UUID_VAL)),
	BT_GATT_CHARACTERISTIC(BT_UUID_DECLARE_128(BLE_LOG_TX_UUID_VAL), BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC(log_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE_ENCRYPT),
);

#define LOG_TX_ATTR (&ble_log_svc.attrs[1])

/* The log thread only fills this ring; the system workqueue drains it with
 * non-blocking notifies (ATT allocs from sysworkq use K_NO_WAIT), so a busy
 * link drops log bytes instead of stalling logging or SMP/DFU.
 */
RING_BUF_DECLARE(log_ring, CONFIG_BLE_LOG_RING_SIZE);
static struct k_spinlock log_ring_lock;
static atomic_t log_dropped;
static atomic_t log_sent;
static atomic_t log_msgs;

static void log_drain_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(log_drain_work, log_drain_handler);

struct log_chunk {
	const uint8_t *data;
	uint16_t len;
	bool sent;
};

static void min_mtu_cb(struct bt_conn *conn, void *data)
{
	uint16_t *min = data;
	struct bt_conn_info info;

	if (bt_conn_get_info(conn, &info) || info.state != BT_CONN_STATE_CONNECTED ||
	    !bt_gatt_is_subscribed(conn, LOG_TX_ATTR, BT_GATT_CCC_NOTIFY)) {
		return;
	}
	*min = MIN(*min, bt_gatt_get_mtu(conn) - 3);
}

static void notify_cb(struct bt_conn *conn, void *data)
{
	struct log_chunk *c = data;
	struct bt_conn_info info;

	if (bt_conn_get_info(conn, &info) || info.state != BT_CONN_STATE_CONNECTED ||
	    !bt_gatt_is_subscribed(conn, LOG_TX_ATTR, BT_GATT_CCC_NOTIFY)) {
		return;
	}
	if (bt_gatt_notify(conn, LOG_TX_ATTR, c->data, c->len) == 0) {
		c->sent = true;
		atomic_add(&log_sent, c->len);
	}
}

static void log_drain_handler(struct k_work *work)
{
	uint8_t *data;
	uint16_t mtu = UINT16_MAX;

	bt_conn_foreach(BT_CONN_TYPE_LE, min_mtu_cb, &mtu);
	if (mtu == UINT16_MAX) {
		/* Nobody subscribed any more. */
		K_SPINLOCK(&log_ring_lock) {
			ring_buf_reset(&log_ring);
		}
		return;
	}

	for (;;) {
		struct log_chunk c;

		K_SPINLOCK(&log_ring_lock) {
			c.len = ring_buf_get_claim(&log_ring, &data, mtu);
		}
		if (c.len == 0) {
			return;
		}
		c.data = data;
		c.sent = false;
		bt_conn_foreach(BT_CONN_TYPE_LE, notify_cb, &c);

		K_SPINLOCK(&log_ring_lock) {
			/* Out of ATT buffers on every link: keep bytes, retry shortly. */
			ring_buf_get_finish(&log_ring, c.sent ? c.len : 0);
		}
		if (!c.sent) {
			k_work_reschedule(&log_drain_work, K_MSEC(20));
			return;
		}
	}
}

static int log_line_out(uint8_t *data, size_t length, void *ctx)
{
	uint32_t put;

	ARG_UNUSED(ctx);

	K_SPINLOCK(&log_ring_lock) {
		put = ring_buf_put(&log_ring, data, length);
	}
	if (put < length) {
		atomic_add(&log_dropped, length - put);
	}
	k_work_schedule(&log_drain_work, K_NO_WAIT);

	/* Always report consumed: dropping is the overflow policy. */
	return length;
}

/* ------------------------------------------------------------------------ */
/* Pause during image upload                                                 */
/* ------------------------------------------------------------------------ */

/* Log notifies share the link with SMP: on the phone they cut OTA from
 * 13 kB/s to ~4 kB/s. While an upload runs, log lines are dropped (counted in
 * log_paused) instead of queued. A peer that vanishes mid-upload sends no
 * STOPPED event, so the pause also ends after DFU_IDLE_TIMEOUT without chunks.
 */
static atomic_t dfu_active;
static atomic_t log_paused;

#if defined(CONFIG_BLE_LOG_DFU_PAUSE)
#define DFU_IDLE_TIMEOUT K_MSEC(CONFIG_BLE_LOG_DFU_IDLE_TIMEOUT_MS)

static void dfu_idle_handler(struct k_work *work)
{
	ARG_UNUSED(work);
	if (atomic_cas(&dfu_active, 1, 0)) {
		LOG_INF("log stream resumed (upload idle)");
	}
}
static K_WORK_DELAYABLE_DEFINE(dfu_idle_work, dfu_idle_handler);

static enum mgmt_cb_return dfu_event(uint32_t event, enum mgmt_cb_return prev_status,
				     int32_t *rc, uint16_t *group, bool *abort_more, void *data,
				     size_t data_size)
{
	switch (event) {
	case MGMT_EVT_OP_IMG_MGMT_DFU_STARTED:
		if (atomic_cas(&dfu_active, 0, 1)) {
			/* Drop what is queued too: it would compete with the first chunks. */
			K_SPINLOCK(&log_ring_lock) {
				ring_buf_reset(&log_ring);
			}
		}
		__fallthrough;
	case MGMT_EVT_OP_IMG_MGMT_DFU_CHUNK_WRITE_COMPLETE:
		k_work_reschedule(&dfu_idle_work, DFU_IDLE_TIMEOUT);
		break;
	default: /* PENDING (upload done) or STOPPED (error) */
		k_work_cancel_delayable(&dfu_idle_work);
		if (atomic_cas(&dfu_active, 1, 0)) {
			LOG_INF("log stream resumed (upload %s)",
				event == MGMT_EVT_OP_IMG_MGMT_DFU_PENDING ? "done" : "stopped");
		}
		break;
	}
	return MGMT_CB_OK;
}

static struct mgmt_callback dfu_cb = {
	.callback = dfu_event,
	.event_id = MGMT_EVT_OP_IMG_MGMT_DFU_STARTED | MGMT_EVT_OP_IMG_MGMT_DFU_STOPPED |
		    MGMT_EVT_OP_IMG_MGMT_DFU_PENDING |
		    MGMT_EVT_OP_IMG_MGMT_DFU_CHUNK_WRITE_COMPLETE,
};
#endif /* CONFIG_BLE_LOG_DFU_PAUSE */

static uint8_t log_out_buf[128];
LOG_OUTPUT_DEFINE(ble_log_output, log_line_out, log_out_buf, sizeof(log_out_buf));

static bool log_panic_mode;

static bool source_is_bt(union log_msg_generic *msg)
{
	const void *src = log_msg_get_source(&msg->log);
	const char *name;

	if (src == NULL) {
		return false;
	}
	name = log_source_name_get(log_msg_get_domain(&msg->log), log_source_id(src));

	/* Host/controller logs would feed back on themselves (notify failures log). */
	return name && strncmp(name, "bt_", 3) == 0;
}

static void ble_log_process(const struct log_backend *const backend, union log_msg_generic *msg)
{
	ARG_UNUSED(backend);

	if (log_panic_mode || !atomic_get(&log_subscribed) || source_is_bt(msg)) {
		return;
	}
	if (atomic_get(&dfu_active)) {
		atomic_inc(&log_paused);
		return;
	}

	atomic_inc(&log_msgs);
	log_output_msg_process(&ble_log_output, &msg->log,
			       LOG_OUTPUT_FLAG_CRLF_LFONLY | LOG_OUTPUT_FLAG_TIMESTAMP |
			       LOG_OUTPUT_FLAG_LEVEL);
}

static void ble_log_panic(const struct log_backend *const backend)
{
	ARG_UNUSED(backend);
	log_panic_mode = true;
}

static void ble_log_dropped(const struct log_backend *const backend, uint32_t cnt)
{
	ARG_UNUSED(backend);
	ARG_UNUSED(cnt);
}

static const struct log_backend_api ble_log_api = {
	.process = ble_log_process,
	.panic = ble_log_panic,
	.dropped = ble_log_dropped,
};

/* Not autostart: autostart backends get CONFIG_LOG_RUNTIME_DEFAULT_LEVEL (WRN here). */
LOG_BACKEND_DEFINE(ble_log_backend, ble_log_api, false);

/* Safe before bt_enable(): both calls only link static structures. */
static int ble_log_init(void)
{
#if defined(CONFIG_BLE_LOG_DFU_PAUSE)
	mgmt_callback_register(&dfu_cb);
#endif
	log_backend_enable(&ble_log_backend, NULL, LOG_LEVEL_INF);
	return 0;
}

SYS_INIT(ble_log_init, APPLICATION, CONFIG_BLE_LOG_INIT_PRIORITY);

/* ------------------------------------------------------------------------ */
/* blelog commands                                                           */
/* ------------------------------------------------------------------------ */

#if defined(CONFIG_BLE_LOG_SHELL)

static int cmd_blelog_ping(const struct shell *sh, size_t argc, char **argv)
{
	LOG_INF("blelog ping %u", k_uptime_get_32());
	shell_print(sh, "logged");
	return 0;
}

static int cmd_blelog_status(const struct shell *sh, size_t argc, char **argv)
{
	shell_print(sh, "subscribed:%d msgs:%ld sent_bytes:%ld ring_used:%u dropped_bytes:%ld "
		    "dfu:%d paused_msgs:%ld",
		    (int)atomic_get(&log_subscribed), (long)atomic_get(&log_msgs),
		    (long)atomic_get(&log_sent), ring_buf_size_get(&log_ring),
		    (long)atomic_get(&log_dropped), (int)atomic_get(&dfu_active),
		    (long)atomic_get(&log_paused));
	return 0;
}

/* Stress helper: one INF line every period_ms, count times (period 0 stops). */
static uint32_t flood_period_ms;
static uint32_t flood_left;
static void flood_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(flood_work, flood_handler);

static void flood_handler(struct k_work *work)
{
	if (flood_left == 0 || flood_period_ms == 0) {
		return;
	}
	flood_left--;
	LOG_INF("flood %u left, uptime %u ms, padding to a typical line length", flood_left,
		k_uptime_get_32());
	k_work_reschedule(&flood_work, K_MSEC(flood_period_ms));
}

static int cmd_blelog_flood(const struct shell *sh, size_t argc, char **argv)
{
	flood_period_ms = strtoul(argv[1], NULL, 0);
	flood_left = (argc > 2) ? strtoul(argv[2], NULL, 0) : UINT32_MAX;
	if (flood_period_ms == 0) {
		k_work_cancel_delayable(&flood_work);
		shell_print(sh, "flood stopped");
		return 0;
	}
	k_work_reschedule(&flood_work, K_NO_WAIT);
	shell_print(sh, "flood every %u ms", flood_period_ms);
	return 0;
}

static int cmd_blelog_reset(const struct shell *sh, size_t argc, char **argv)
{
	atomic_clear(&log_msgs);
	atomic_clear(&log_sent);
	atomic_clear(&log_dropped);
	atomic_clear(&log_paused);
	shell_print(sh, "counters reset");
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(blelog_cmds,
	SHELL_CMD(ping, NULL, "Emit one INF log line", cmd_blelog_ping),
	SHELL_CMD_ARG(flood, NULL, "<period_ms> [count]: periodic INF lines (0 stops)",
		      cmd_blelog_flood, 2, 1),
	SHELL_CMD(reset, NULL, "Reset log stream counters", cmd_blelog_reset),
	SHELL_CMD(status, NULL, "Log stream stats", cmd_blelog_status),
	SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(blelog, &blelog_cmds, "BLE log stream", NULL);
#endif /* CONFIG_BLE_LOG_SHELL */
