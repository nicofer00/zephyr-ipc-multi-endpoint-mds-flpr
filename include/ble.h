#ifndef BLE_H_
#define BLE_H_

/* Bluetooth platform: stack bring-up, pairing, advertising and every GATT
 * service the app exposes (MDS, BAS, SMP, log stream, NUS shell + dev wall).
 * The rest of the app only sees this header.
 */

/* Enable Bluetooth, load bonds, start the services and advertising. */
int ble_init(void);

/* Number of LE links currently connected (0..CONFIG_BT_MAX_CONN). */
int ble_link_count(void);

#endif /* BLE_H_ */
