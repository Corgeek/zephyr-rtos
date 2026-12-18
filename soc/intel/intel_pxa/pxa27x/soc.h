/*
 * Copyright (c) 2026 Takayuki Goto
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SOC_INTEL_INTEL_PXA_PXA27X_SOC_H_
#define ZEPHYR_SOC_INTEL_INTEL_PXA_PXA27X_SOC_H_

#include <soc_common.h>

#ifndef _ASMLANGUAGE
#include <stdint.h>
#include <zephyr/sys/util.h>
#endif

#ifndef _ASMLANGUAGE

/**
 * @brief Frequency of the LCD controller clock (LCLK), in Hz
 */
uint32_t pxa_lcd_clock_hz(void);

/* PWER: GPIO0 to GPIO15 in bits 0 to 15, the RTC alarm in bit 31 */
#define PXA_PWER_GPIO(n) BIT(n)
#define PXA_PWER_RTC     BIT(31)

/* PKWR: the keypad pins, which wake on a high level also as plain GPIOs */
#define PXA_PKWR_GPIO13  BIT(0)
#define PXA_PKWR_GPIO16  BIT(1)
#define PXA_PKWR_GPIO17  BIT(2)
#define PXA_PKWR_GPIO34  BIT(3)
#define PXA_PKWR_GPIO36  BIT(4)
#define PXA_PKWR_GPIO37  BIT(5)
#define PXA_PKWR_GPIO38  BIT(6)
#define PXA_PKWR_GPIO39  BIT(7)
#define PXA_PKWR_GPIO90  BIT(8)
#define PXA_PKWR_GPIO91  BIT(9)
#define PXA_PKWR_GPIO93  BIT(10)
#define PXA_PKWR_GPIO94  BIT(11)
#define PXA_PKWR_GPIO95  BIT(12)
#define PXA_PKWR_GPIO96  BIT(13)
#define PXA_PKWR_GPIO97  BIT(14)
#define PXA_PKWR_GPIO98  BIT(15)
#define PXA_PKWR_GPIO99  BIT(16)
#define PXA_PKWR_GPIO100 BIT(17)
#define PXA_PKWR_GPIO101 BIT(18)
#define PXA_PKWR_GPIO102 BIT(19)

/**
 * @brief Wake-up sources of the standby and sleep modes
 *
 * As written to the power manager: the sources (PWER), the edges of the
 * GPIO sources (PRER, PFER) and the keypad pins (PKWR).
 */
struct pxa_pm_wakeup {
	uint32_t pwer;
	uint32_t prer;
	uint32_t pfer;
	uint32_t pkwr;
};

/**
 * @brief Set the wake-up sources of PM_STATE_STANDBY
 */
void pxa_pm_set_wakeup(const struct pxa_pm_wakeup *wakeup);

/**
 * @brief Tell what ended the last standby
 *
 * @param cause Filled with the PWER sources (in pwer) and keypad pins (in
 *              pkwr) that fired; prer and pfer are zero.
 */
void pxa_pm_get_wake_cause(struct pxa_pm_wakeup *cause);


#endif /* !_ASMLANGUAGE */

#endif /* ZEPHYR_SOC_INTEL_INTEL_PXA_PXA27X_SOC_H_ */
