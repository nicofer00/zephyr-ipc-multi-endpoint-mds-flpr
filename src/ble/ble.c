/* Bluetooth platform core: bring-up, passkey pairing, connection tracking,
 * advertising (kept on while a link slot is free) and MDS access.
 */
#include "ble.h"
#include "ble_internal.h"

#include <zephyr/kernel.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/settings/settings.h>

#include <bluetooth/services/mds.h>

#define DEVICE_NAME     CONFIG_BT_DEVICE_NAME
#define DEVICE_NAME_LEN (sizeof(DEVICE_NAME) - 1)

/* Stable advertiser address so nRF Connect / Memfault see the same device after
 * disconnect (default privacy RPA rotation looks like a new peripheral).
 */
static const struct bt_le_adv_param *const adv_param =
	BT_LE_ADV_PARAM(BT_LE_ADV_OPT_CONN | BT_LE_ADV_OPT_USE_IDENTITY,
			BT_GAP_ADV_FAST_INT_MIN_2, BT_GAP_ADV_FAST_INT_MAX_2, NULL);

static const struct bt_data ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	BT_DATA_BYTES(BT_DATA_UUID128_ALL, BT_UUID_MDS_VAL),
};

static const struct bt_data sd[] = {
	BT_DATA(BT_DATA_NAME_COMPLETE, DEVICE_NAME, DEVICE_NAME_LEN),
};

static struct bt_conn *mds_conn;

static void adv_work_handler(struct k_work *work)
{
	int err = bt_le_adv_start(adv_param, ad, ARRAY_SIZE(ad), sd, ARRAY_SIZE(sd));

	/* -EALREADY: still advertising; -ENOMEM: all CONFIG_BT_MAX_CONN slots used. */
	if (err == -EALREADY || err == -ENOMEM) {
		return;
	}
	if (err) {
		printk("Advertising failed to start (err %d)\n", err);
		return;
	}

	printk("Advertising successfully started\n");
}

static K_WORK_DEFINE(adv_work, adv_work_handler);

static void advertising_start(void)
{
	k_work_submit(&adv_work);
}

static void count_conn(struct bt_conn *conn, void *data)
{
	struct bt_conn_info info;

	if (!bt_conn_get_info(conn, &info) && info.state == BT_CONN_STATE_CONNECTED) {
		(*(int *)data)++;
	}
}

int ble_link_count(void)
{
	int n = 0;

	bt_conn_foreach(BT_CONN_TYPE_LE, count_conn, &n);
	return n;
}

/* ------------------------------------------------------------------------ */
/* Connection callbacks                                                      */
/* ------------------------------------------------------------------------ */

static void connected(struct bt_conn *conn, uint8_t conn_err)
{
	char addr[BT_ADDR_LE_STR_LEN];

	if (conn_err) {
		printk("Connection failed, err 0x%02x %s\n", conn_err, bt_hci_err_to_str(conn_err));
		/* Failed connect still frees the slot via recycled → advertising. */
		return;
	}

	bt_addr_le_to_str(bt_conn_get_dst(conn), addr, sizeof(addr));
	printk("Connected %s\n", addr);

	/* Keep advertising while a slot is free (phone + laptop, CONFIG_BT_MAX_CONN). */
	advertising_start();
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	printk("Disconnected, reason 0x%02x %s\n", reason, bt_hci_err_to_str(reason));

	if (conn == mds_conn) {
		mds_conn = NULL;
	}
	/* Do not restart advertising here: the conn object is still held until
	 * recycled_cb(). That is where we advertise again.
	 */
}

static void recycled_cb(void)
{
	printk("Connection object available from previous conn. Disconnect is complete!\n");
	advertising_start();
}

static void security_changed(struct bt_conn *conn, bt_security_t level,
			     enum bt_security_err err)
{
	char addr[BT_ADDR_LE_STR_LEN];

	bt_addr_le_to_str(bt_conn_get_dst(conn), addr, sizeof(addr));

	if (!err) {
		printk("Security changed: %s level %u\n", addr, level);
	} else {
		printk("Security failed: %s level %u err %d %s\n", addr, level, err,
		       bt_security_err_to_str(err));
	}

	if (level >= BT_SECURITY_L2 && !mds_conn) {
		mds_conn = conn;
	}
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected        = connected,
	.disconnected     = disconnected,
	.security_changed = security_changed,
	.recycled         = recycled_cb,
};

/* ------------------------------------------------------------------------ */
/* Pairing                                                                   */
/* ------------------------------------------------------------------------ */

static void pairing_complete(struct bt_conn *conn, bool bonded)
{
	char addr[BT_ADDR_LE_STR_LEN];

	bt_addr_le_to_str(bt_conn_get_dst(conn), addr, sizeof(addr));
	printk("Pairing completed: %s, bonded: %d\n", addr, bonded);
}

static void pairing_failed(struct bt_conn *conn, enum bt_security_err reason)
{
	char addr[BT_ADDR_LE_STR_LEN];

	bt_addr_le_to_str(bt_conn_get_dst(conn), addr, sizeof(addr));
	printk("Pairing failed conn: %s, reason %d %s\n", addr, reason,
	       bt_security_err_to_str(reason));
}

static struct bt_conn_auth_info_cb conn_auth_info_callbacks = {
	.pairing_complete = pairing_complete,
	.pairing_failed = pairing_failed
};

static void auth_cancel(struct bt_conn *conn)
{
	char addr[BT_ADDR_LE_STR_LEN];

	bt_addr_le_to_str(bt_conn_get_dst(conn), addr, sizeof(addr));
	printk("Pairing cancelled: %s\n", addr);
}

/* Static passkey: the device has no display, so the peer types the passkey
 * the product owner gave it. Passkey entry gives an authenticated (L3) link,
 * which SMP requires (CONFIG_MCUMGR_TRANSPORT_BT_PERM_RW_AUTHEN).
 */
static uint32_t app_passkey(struct bt_conn *conn)
{
	ARG_UNUSED(conn);
	return CONFIG_APP_BLE_PASSKEY;
}

/* Never prints the passkey: it is the shared secret. */
static void auth_passkey_display(struct bt_conn *conn, unsigned int passkey)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(passkey);
	printk("Pairing: enter the device passkey on the peer\n");
}

static struct bt_conn_auth_cb conn_auth_callbacks = {
	.app_passkey = app_passkey,
	.passkey_display = auth_passkey_display,
	.cancel = auth_cancel,
};

/* ------------------------------------------------------------------------ */
/* Memfault Diagnostic Service                                               */
/* ------------------------------------------------------------------------ */

static bool mds_access_enable(struct bt_conn *conn)
{
	return mds_conn && conn == mds_conn;
}

static const struct bt_mds_cb mds_cb = {
	.access_enable = mds_access_enable,
};

/* ------------------------------------------------------------------------ */

static void print_identity(void)
{
	bt_addr_le_t addrs[CONFIG_BT_ID_MAX];
	size_t id_count = ARRAY_SIZE(addrs);
	char addr_str[BT_ADDR_LE_STR_LEN];

	bt_id_get(addrs, &id_count);
	if (id_count > 0) {
		bt_addr_le_to_str(&addrs[0], addr_str, sizeof(addr_str));
		printk("Identity address (stable advertiser): %s\n", addr_str);
	}
}

int ble_init(void)
{
	int err;

	err = bt_mds_cb_register(&mds_cb);
	if (err) {
		printk("Memfault Diagnostic service callback registration failed (err %d)\n", err);
		return err;
	}

	err = bt_enable(NULL);
	if (err) {
		printk("Bluetooth init failed (err %d)\n", err);
		return err;
	}

	err = bt_conn_auth_cb_register(&conn_auth_callbacks);
	if (err) {
		printk("Failed to register authorization callbacks (err %d)\n", err);
		return err;
	}

	err = bt_conn_auth_info_cb_register(&conn_auth_info_callbacks);
	if (err) {
		printk("Failed to register authorization info callbacks (err %d)\n", err);
		return err;
	}

	printk("Bluetooth initialized\n");

	if (IS_ENABLED(CONFIG_SETTINGS)) {
		err = settings_load();
		if (err) {
			printk("Failed to load settings (err %d)\n", err);
			return err;
		}
	}

	ble_log_init();

	err = devwall_init();
	if (err) {
		/* NUS shell stays unavailable; the other services still run. */
		printk("NUS shell / dev wall init failed (err %d)\n", err);
	}

	ble_bas_start();
	print_identity();
	advertising_start();

	return 0;
}
