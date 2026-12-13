#ifndef BLE_INTERNAL_H_
#define BLE_INTERNAL_H_

/* Service modules inside src/ble/, started by ble_init() after bt_enable()
 * and settings_load().
 */

/* Log stream GATT service and its log backend (ble_log.c). */
void ble_log_init(void);

/* NUS shell binding and developer wall (devwall.c). */
int devwall_init(void);

/* Simulated battery level for BAS and the Memfault metric (ble_bas.c). */
void ble_bas_start(void);

#endif /* BLE_INTERNAL_H_ */
