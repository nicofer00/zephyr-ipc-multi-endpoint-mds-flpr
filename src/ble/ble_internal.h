#ifndef BLE_INTERNAL_H_
#define BLE_INTERNAL_H_

/* Services inside src/ble/, started by ble_init() after bt_enable() and
 * settings_load(). The log stream and dev wall are modules/ble_log and
 * modules/devwall; they start themselves.
 */

/* Simulated battery level for BAS and the Memfault metric (ble_bas.c). */
void ble_bas_start(void);

#endif /* BLE_INTERNAL_H_ */
