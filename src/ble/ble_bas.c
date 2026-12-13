/* Battery Service fed with a simulated level, mirrored to a Memfault metric. */
#include "ble_internal.h"
#include "sleep_shell.h"

#include <zephyr/kernel.h>
#include <zephyr/bluetooth/services/bas.h>

#include <memfault/metrics/metrics.h>

static void bas_work_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(bas_work, bas_work_handler);

static void bas_notify(void)
{
	int err;
	uint8_t battery_level = bt_bas_get_battery_level();

	__ASSERT_NO_MSG(battery_level > 0);

	battery_level--;

	if (battery_level == 0) {
		battery_level = 100U;
	}

	err = MEMFAULT_METRIC_SET_UNSIGNED(battery_soc_pct, battery_level);
	if (err) {
		printk("Failed to set battery_soc_pct memfault metrics (err %d)\n", err);
	}

	bt_bas_set_battery_level(battery_level);
}

static void bas_work_handler(struct k_work *work)
{
	if (!sleep_shell_is_quiesced()) {
		bas_notify();
	}
	k_work_reschedule(k_work_delayable_from_work(work), K_SECONDS(1));
}

void ble_bas_start(void)
{
	k_work_schedule(&bas_work, K_SECONDS(1));
}
