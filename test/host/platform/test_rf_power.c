/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <errno.h>
#include <board.h>
#include <hal/gpio.h>
#include <hal/os.h>
#include <hal/pmic.h>
#include <hal/rf.h>

static bool enabled;
static int failure;

void hal_gpio_config(unsigned int pin, uint32_t config) {
	if (pin == FW89_GPIO_PM_RF2_EN)
		enabled = (config & HAL_GPIO_HIGH) != 0;
}

void hal_gpio_write(unsigned int pin, bool high) {
	assert(pin == FW89_GPIO_PM_RF2_EN);
	enabled = high;
}

int hal_pmic_init(void) {
	assert(enabled);
	return failure == 1 ? -EIO : 0;
}

int hal_pmic_rf_supplies_on(void) {
	assert(enabled && failure != 1);
	return failure == 2 ? -EIO : 0;
}

void hal_udelay(uint32_t us) {
	assert(us == 1000);
}

int main(void) {
	for (int i = 0; i < 2; i++) {
		assert(hal_rf_board_init() == 0 && enabled);
		hal_rf_board_stop();
		assert(!enabled);
	}
	for (failure = 1; failure <= 2; failure++)
		assert(hal_rf_board_init() == -EIO && !enabled);
	return 0;
}
