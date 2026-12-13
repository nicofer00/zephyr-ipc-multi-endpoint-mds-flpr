#include "ble.h"
#include "buttons.h"
#include "flpr_ipc.h"
#include "sleep_shell.h"

#include <zephyr/kernel.h>
#include <zephyr/dfu/mcuboot.h>

#include <dk_buttons_and_leds.h>

#define RUN_STATUS_LED DK_LED1
#define CON_STATUS_LED DK_LED2

#define RUN_LED_BLINK_INTERVAL 1000

/* After MCUboot test-swap, confirm so secondary is free for the next A/B DFU.
 * Without this, img_mgmt returns NO_FREE_SLOT until confirm or revert.
 */
static void confirm_image(void)
{
	int err;

	if (boot_is_img_confirmed()) {
		return;
	}
	err = boot_write_img_confirmed();
	if (err) {
		printk("Failed to confirm MCUboot image (err %d)\n", err);
	} else {
		printk("MCUboot image confirmed (A/B slot freed)\n");
	}
}

int main(void)
{
	uint32_t blink_status = 0;
	int err;

	printk("Starting Bluetooth Memfault sample with FLPR IPC\n");
	printk("APP version: %s\n", CONFIG_MCUBOOT_IMGTOOL_SIGN_VERSION);
	sleep_shell_print_reset_cause();

	confirm_image();

	err = dk_leds_init();
	if (err) {
		printk("LEDs init failed (err %d)\n", err);
		return 0;
	}

	err = buttons_init();
	if (err) {
		printk("Failed to initialize buttons (err %d)\n", err);
		return 0;
	}

	err = ble_init();
	if (err) {
		printk("BLE init failed (err %d), continuing without Bluetooth\n", err);
	}

	err = flpr_ipc_init();
	if (err) {
		printk("FLPR IPC init failed (err %d), continuing without FLPR\n", err);
	}

	for (;;) {
		bool awake = !sleep_shell_is_quiesced();

		dk_set_led(RUN_STATUS_LED, awake && (++blink_status % 2));
		dk_set_led(CON_STATUS_LED, ble_link_count() > 0);
		k_sleep(K_MSEC(RUN_LED_BLINK_INTERVAL));
	}
}
