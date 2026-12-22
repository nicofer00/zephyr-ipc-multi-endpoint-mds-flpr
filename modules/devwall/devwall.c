/*
 * devwall module: NUS shell binding and the developer wall.
 *
 * - The NUS shell is bound to exactly one connection; NUS writes from any
 *   other link are rejected by GATT write authorization.
 * - With CONFIG_DEVWALL_LOCKED the shell stays locked until "devwall unlock"
 *   (e.g. via the SMP shell) opens a claim window. With CONFIG_DEVWALL_SIGNED
 *   the unlock needs an HMAC over a one-time nonce.
 * - Starts itself at boot (SYS_INIT); the app calls nothing.
 */
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <zephyr/random/random.h>
#include <zephyr/sys/util.h>
#include <string.h>

#if defined(CONFIG_DEVWALL_SIGNED)
#include <psa/crypto.h>
#endif

#include <bluetooth/services/nus.h>
#include <shell/shell_bt_nus.h>

LOG_MODULE_REGISTER(devwall, CONFIG_DEVWALL_LOG_LEVEL);

/* ------------------------------------------------------------------------ */
/* NUS binding                                                               */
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
		   (!IS_ENABLED(CONFIG_DEVWALL_LOCKED) || bt_conn_get_security(conn) >= BT_SECURITY_L2)) {
		/* With the wall on, only an encrypted (bonded) link may claim. */
		/* First NUS write while the wall is open claims the shell. */
		nus_conn = bt_conn_ref(conn);
		shell_bt_nus_enable(conn);
		if (IS_ENABLED(CONFIG_DEVWALL_LOCKED)) {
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
		if (!IS_ENABLED(CONFIG_DEVWALL_LOCKED)) {
			claim_until = INT64_MAX;
		}
		LOG_INF("NUS shell unbound (disconnect)");
	}
	k_mutex_unlock(&nus_lock);
}

BT_CONN_CB_DEFINE(devwall_conn_cb) = {
	.disconnected = disconnected,
};

/* Safe before bt_enable(): NUS init, the shell instance and the GATT
 * authorization hook only store callbacks.
 */
static int devwall_init(void)
{
	int err;

	claim_until = IS_ENABLED(CONFIG_DEVWALL_LOCKED) ? 0 : INT64_MAX;

	err = shell_bt_nus_init();
	if (err) {
		LOG_ERR("NUS shell init failed (%d)", err);
		return err;
	}
	/* Start the NUS shell instance unbound so its transport handler exists
	 * before the first RX write arrives (output is discarded until bound).
	 */
	shell_bt_nus_enable(NULL);

	err = bt_gatt_authorization_cb_register(&gatt_auth_cb);
	if (err) {
		LOG_ERR("GATT authorization hook failed (%d)", err);
	}
	return err;
}

SYS_INIT(devwall_init, APPLICATION, CONFIG_DEVWALL_INIT_PRIORITY);

/* ------------------------------------------------------------------------ */
/* devwall commands                                                          */
/* ------------------------------------------------------------------------ */

#if defined(CONFIG_DEVWALL_SIGNED)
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

	if (hex2bin(CONFIG_DEVWALL_KEY, strlen(CONFIG_DEVWALL_KEY), key, sizeof(key)) !=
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
#endif /* CONFIG_DEVWALL_SIGNED */

static int cmd_devwall_unlock(const struct shell *sh, size_t argc, char **argv)
{
#if defined(CONFIG_DEVWALL_SIGNED)
	if (argc < 2 || !unlock_mac_ok(argv[1])) {
		shell_error(sh, "denied: run 'devwall challenge', then 'devwall unlock <hmac>'");
		return -EACCES;
	}
#endif
	k_mutex_lock(&nus_lock, K_FOREVER);
	claim_until = k_uptime_get() + CONFIG_DEVWALL_CLAIM_WINDOW_MS;
	k_mutex_unlock(&nus_lock);
	shell_print(sh, "NUS shell claim open for %d s: first NUS write binds it",
		    CONFIG_DEVWALL_CLAIM_WINDOW_MS / 1000);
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
		    IS_ENABLED(CONFIG_DEVWALL_LOCKED) ? "on" : "off", nus_conn ? "yes" : "no",
		    claim_open() ? "open" : "closed");
	k_mutex_unlock(&nus_lock);
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(devwall_cmds,
#if defined(CONFIG_DEVWALL_SIGNED)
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
