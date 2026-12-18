/*
 * Copyright (c) 2026 Takayuki Goto
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Intel/Marvell PXA2xx OS timer watchdog
 *
 * Match register 3 of the OS timer becomes the watchdog once OWER[WME] is
 * set: the SoC resets when OSCR reaches OSMR3. Feeding moves OSMR3 ahead of
 * OSCR by the timeout. WME stays set until the next reset, so the watchdog
 * cannot be stopped once started. OSCR stops in the standby and sleep
 * modes, and the watchdog with it.
 *
 * The node covers OSMR3 to OWER of the OS timer, whose match register 0
 * the system timer uses.
 */

#define DT_DRV_COMPAT intel_pxa2xx_watchdog

#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/drivers/watchdog.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(wdt_pxa, CONFIG_WDT_LOG_LEVEL);

/* Offsets from OSMR3 */
#define OSMR3 0x00U
#define OSCR  0x04U
#define OSSR  0x08U
#define OWER  0x0cU

#define OSSR_M3  BIT(3)
#define OWER_WME BIT(0)

struct wdt_pxa_config {
	mem_addr_t base;
	uint32_t clock_hz;
};

struct wdt_pxa_data {
	uint32_t timeout_cycles;
	bool installed;
	bool started;
};

static void wdt_pxa_kick(const struct device *dev)
{
	const struct wdt_pxa_config *cfg = dev->config;
	struct wdt_pxa_data *data = dev->data;
	unsigned int key = irq_lock();

	sys_write32(sys_read32(cfg->base + OSCR) + data->timeout_cycles, cfg->base + OSMR3);
	irq_unlock(key);
}

static int wdt_pxa_setup(const struct device *dev, uint8_t options)
{
	const struct wdt_pxa_config *cfg = dev->config;
	struct wdt_pxa_data *data = dev->data;

	if (!data->installed) {
		return -EINVAL;
	}

	if (data->started) {
		return -EBUSY;
	}

	/* The OS timer stops in standby and sleep; it cannot stop for a debugger */
	if ((options & WDT_OPT_PAUSE_HALTED_BY_DBG) != 0U) {
		return -ENOTSUP;
	}

	wdt_pxa_kick(dev);
	sys_write32(OSSR_M3, cfg->base + OSSR);
	sys_write32(OWER_WME, cfg->base + OWER);
	data->started = true;

	return 0;
}

static int wdt_pxa_disable(const struct device *dev)
{
	struct wdt_pxa_data *data = dev->data;

	if (data->started) {
		return -EPERM;
	}

	if (!data->installed) {
		return -EFAULT;
	}

	data->installed = false;

	return 0;
}

static int wdt_pxa_install_timeout(const struct device *dev, const struct wdt_timeout_cfg *cfg)
{
	const struct wdt_pxa_config *config = dev->config;
	struct wdt_pxa_data *data = dev->data;
	uint64_t cycles;

	if (data->started) {
		return -EBUSY;
	}

	if (data->installed) {
		return -ENOMEM;
	}

	if (cfg->callback != NULL) {
		return -ENOTSUP;
	}

	if ((cfg->flags & WDT_FLAG_RESET_MASK) == WDT_FLAG_RESET_NONE) {
		return -ENOTSUP;
	}

	cycles = (uint64_t)cfg->window.max * config->clock_hz / MSEC_PER_SEC;
	if ((cfg->window.min != 0U) || (cycles == 0U) || (cycles > UINT32_MAX)) {
		return -EINVAL;
	}

	data->timeout_cycles = (uint32_t)cycles;
	data->installed = true;

	return 0;
}

static int wdt_pxa_feed(const struct device *dev, int channel_id)
{
	struct wdt_pxa_data *data = dev->data;

	if ((channel_id != 0) || !data->installed) {
		return -EINVAL;
	}

	if (data->started) {
		wdt_pxa_kick(dev);
	}

	return 0;
}

static DEVICE_API(wdt, wdt_pxa_api) = {
	.setup = wdt_pxa_setup,
	.disable = wdt_pxa_disable,
	.install_timeout = wdt_pxa_install_timeout,
	.feed = wdt_pxa_feed,
};

static int wdt_pxa_init(const struct device *dev)
{
	const struct wdt_pxa_config *cfg = dev->config;

	/* Nothing can stop a watchdog started before this image */
	if ((sys_read32(cfg->base + OWER) & OWER_WME) != 0U) {
		LOG_WRN("watchdog already running");
	}

	return 0;
}

#define WDT_PXA_INIT(n)                                                                            \
	static const struct wdt_pxa_config wdt_pxa_config_##n = {                                  \
		.base = DT_INST_REG_ADDR(n),                                                       \
		.clock_hz = DT_INST_PROP(n, clock_frequency),                                      \
	};                                                                                         \
                                                                                                   \
	static struct wdt_pxa_data wdt_pxa_data_##n;                                               \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, wdt_pxa_init, NULL, &wdt_pxa_data_##n, &wdt_pxa_config_##n,       \
			      PRE_KERNEL_1, CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &wdt_pxa_api);

DT_INST_FOREACH_STATUS_OKAY(WDT_PXA_INIT)
