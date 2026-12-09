/*
 * Concurrent BLE services on top of SMP (OTA + shell) and MDS:
 *  - Log stream: custom GATT notify service fed by a log backend.
 *  - NUS shell: bound to exactly one connection; writes from others rejected.
 *  - Developer wall: with CONFIG_APP_DEVWALL the NUS shell stays locked until
 *    "devwall unlock" (e.g. via SMP shell exec) opens a claim window.
 */
#include "ble_multi.h"

#include <zephyr/kernel.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_backend.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/logging/log_output.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/ring_buffer.h>
#include <zephyr/random/random.h>
#include <zephyr/sys/util.h>
#include <stdlib.h>
#include <string.h>

#if defined(CONFIG_APP_DEVWALL_SIGNED)
#include <psa/crypto.h>
#endif

#include <bluetooth/services/nus.h>
#include <shell/shell_bt_nus.h>

LOG_MODULE_REGISTER(ble_multi, LOG_LEVEL_INF);

#define DEVWALL_CLAIM_WINDOW_MS 60000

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
RING_BUF_DECLARE(log_ring, 2048);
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

/* ------------------------------------------------------------------------ */
/* NUS shell binding + developer wall                                        */
/* ------------------------------------------------------------------------ */

static K_MUTEX_DEFINE(nus_lock);
static struct bt_conn *nus_conn;
/* Uptime (ms) until which a NUS claim is accepted; INT64_MAX = always open. */
static int64_t claim_until;

static bool claim_open(void)
{
	return k_uptime_get() < claim_until;
}

static void nus_unbind_locked(void)
{
	if (nus_conn) {
		shell_bt_nus_disable();
		bt_conn_unref(nus_conn);
		nus_conn = NULL;
	}
}

static bool write_authorize(struct bt_conn *conn, const struct bt_gatt_attr *attr)
{
	bool ok;

	if (bt_uuid_cmp(attr->uuid, BT_UUID_NUS_RX) != 0) {
		return true;
	}

	k_mutex_lock(&nus_lock, K_FOREVER);
	if (nus_conn == conn) {
		ok = true;
	} else if (nus_conn == NULL && claim_open() &&
		   (!IS_ENABLED(CONFIG_APP_DEVWALL) || bt_conn_get_security(conn) >= BT_SECURITY_L2)) {
		/* With the wall on, only an encrypted (bonded) link may claim. */
		/* First NUS write while the wall is open claims the shell. */
		nus_conn = bt_conn_ref(conn);
		shell_bt_nus_enable(conn);
		if (IS_ENABLED(CONFIG_APP_DEVWALL)) {
			claim_until = 0;
		}
		LOG_INF("NUS shell bound to conn %p", (void *)conn);
		ok = true;
	} else {
		ok = false;
	}
	k_mutex_unlock(&nus_lock);

	return ok;
}

static const struct bt_gatt_authorization_cb gatt_auth_cb = {
	.write_authorize = write_authorize,
};

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	ARG_UNUSED(reason);

	k_mutex_lock(&nus_lock, K_FOREVER);
	if (conn == nus_conn) {
		nus_unbind_locked();
		if (!IS_ENABLED(CONFIG_APP_DEVWALL)) {
			claim_until = INT64_MAX;
		}
		LOG_INF("NUS shell unbound (disconnect)");
	}
	k_mutex_unlock(&nus_lock);
}

BT_CONN_CB_DEFINE(ble_multi_conn_cb) = {
	.disconnected = disconnected,
};

int ble_multi_init(void)
{
	int err;

	claim_until = IS_ENABLED(CONFIG_APP_DEVWALL) ? 0 : INT64_MAX;

	err = shell_bt_nus_init();
	if (err) {
		return err;
	}
	/* Start the NUS shell instance unbound so its transport handler exists
	 * before the first RX write arrives (output is discarded until bound).
	 */
	shell_bt_nus_enable(NULL);

	log_backend_enable(&ble_log_backend, NULL, LOG_LEVEL_INF);

	return bt_gatt_authorization_cb_register(&gatt_auth_cb);
}

/* ------------------------------------------------------------------------ */
/* Shell commands                                                            */
/* ------------------------------------------------------------------------ */

#if defined(CONFIG_APP_DEVWALL_SIGNED)
/* Challenge-response: unlock needs HMAC-SHA256(key, nonce) for the last
 * "devwall challenge" nonce. Each nonce is single use.
 */
static uint8_t wall_nonce[16];
static bool wall_nonce_valid;

static int cmd_devwall_challenge(const struct shell *sh, size_t argc, char **argv)
{
	char hex[2 * sizeof(wall_nonce) + 1];

	if (sys_csrand_get(wall_nonce, sizeof(wall_nonce))) {
		return -EIO;
	}
	wall_nonce_valid = true;
	bin2hex(wall_nonce, sizeof(wall_nonce), hex, sizeof(hex));
	shell_print(sh, "%s", hex);
	return 0;
}

static bool unlock_mac_ok(const char *mac_hex)
{
	uint8_t key[32];
	uint8_t mac[32];
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
	psa_key_id_t id;
	psa_status_t st;

	if (!wall_nonce_valid) {
		return false;
	}
	wall_nonce_valid = false;

	if (hex2bin(CONFIG_APP_DEVWALL_KEY, strlen(CONFIG_APP_DEVWALL_KEY), key, sizeof(key)) !=
		    sizeof(key) ||
	    hex2bin(mac_hex, strlen(mac_hex), mac, sizeof(mac)) != sizeof(mac) ||
	    psa_crypto_init() != PSA_SUCCESS) {
		return false;
	}

	psa_set_key_type(&attr, PSA_KEY_TYPE_HMAC);
	psa_set_key_bits(&attr, 256);
	psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_VERIFY_MESSAGE);
	psa_set_key_algorithm(&attr, PSA_ALG_HMAC(PSA_ALG_SHA_256));
	st = psa_import_key(&attr, key, sizeof(key), &id);
	memset(key, 0, sizeof(key));
	if (st != PSA_SUCCESS) {
		return false;
	}
	st = psa_mac_verify(id, PSA_ALG_HMAC(PSA_ALG_SHA_256), wall_nonce, sizeof(wall_nonce),
			    mac, sizeof(mac));
	psa_destroy_key(id);

	return st == PSA_SUCCESS;
}
#endif /* CONFIG_APP_DEVWALL_SIGNED */

static int cmd_devwall_unlock(const struct shell *sh, size_t argc, char **argv)
{
#if defined(CONFIG_APP_DEVWALL_SIGNED)
	if (argc < 2 || !unlock_mac_ok(argv[1])) {
		shell_error(sh, "denied: run 'devwall challenge', then 'devwall unlock <hmac>'");
		return -EACCES;
	}
#endif
	k_mutex_lock(&nus_lock, K_FOREVER);
	claim_until = k_uptime_get() + DEVWALL_CLAIM_WINDOW_MS;
	k_mutex_unlock(&nus_lock);
	shell_print(sh, "NUS shell claim open for %d s: first NUS write binds it",
		    DEVWALL_CLAIM_WINDOW_MS / 1000);
	return 0;
}

static int cmd_devwall_lock(const struct shell *sh, size_t argc, char **argv)
{
	k_mutex_lock(&nus_lock, K_FOREVER);
	nus_unbind_locked();
	claim_until = 0;
	k_mutex_unlock(&nus_lock);
	shell_print(sh, "NUS shell locked");
	return 0;
}

static int cmd_devwall_status(const struct shell *sh, size_t argc, char **argv)
{
	k_mutex_lock(&nus_lock, K_FOREVER);
	shell_print(sh, "wall:%s bound:%s claim:%s",
		    IS_ENABLED(CONFIG_APP_DEVWALL) ? "on" : "off", nus_conn ? "yes" : "no",
		    claim_open() ? "open" : "closed");
	k_mutex_unlock(&nus_lock);
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(devwall_cmds,
#if defined(CONFIG_APP_DEVWALL_SIGNED)
	SHELL_CMD(challenge, NULL, "Print a one-time nonce for unlock", cmd_devwall_challenge),
	SHELL_CMD_ARG(unlock, NULL, "<hmac-sha256 hex>: open a NUS shell claim window",
		      cmd_devwall_unlock, 2, 0),
#else
	SHELL_CMD(unlock, NULL, "Open a NUS shell claim window", cmd_devwall_unlock),
#endif
	SHELL_CMD(lock, NULL, "Unbind and lock the NUS shell", cmd_devwall_lock),
	SHELL_CMD(status, NULL, "Show NUS shell wall state", cmd_devwall_status),
	SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(devwall, &devwall_cmds, "NUS shell developer wall", NULL);

static int cmd_blelog_ping(const struct shell *sh, size_t argc, char **argv)
{
	LOG_INF("blelog ping %u", k_uptime_get_32());
	shell_print(sh, "logged");
	return 0;
}

static int cmd_blelog_status(const struct shell *sh, size_t argc, char **argv)
{
	shell_print(sh, "subscribed:%d msgs:%ld sent_bytes:%ld ring_used:%u dropped_bytes:%ld",
		    (int)atomic_get(&log_subscribed), (long)atomic_get(&log_msgs),
		    (long)atomic_get(&log_sent), ring_buf_size_get(&log_ring),
		    (long)atomic_get(&log_dropped));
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
