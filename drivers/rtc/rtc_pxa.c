/*
 * Copyright (c) 2026 Takayuki Goto
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Intel/Marvell PXA2xx real-time clock
 *
 * RCNR counts seconds off the 32.768 kHz oscillator and keeps counting
 * through resets and power off as long as the backup battery lasts. It is
 * read as seconds since 1970-01-01 UTC, as Linux does, so the time set
 * there carries over; that limits the clock to 1970 to 2106.
 *
 * The one alarm compares RCNR with RTAR. An alarm on only some of the time
 * fields (say, the hour and minute) is a recurring one: RTAR is set to the
 * next second that matches them, and set again each time the alarm goes
 * off.
 *
 * The PXA27x wristwatch, stopwatch and periodic interrupt functions are
 * left alone.
 */

#define DT_DRV_COMPAT intel_pxa2xx_rtc

#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/drivers/rtc.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/timeutil.h>
#include <zephyr/sys/util.h>

#include "rtc_utils.h"

LOG_MODULE_REGISTER(rtc_pxa, CONFIG_RTC_LOG_LEVEL);

#define RCNR 0x00U
#define RTAR 0x04U
#define RTSR 0x08U

/* AL and HZ are write-one-to-clear; writing 0 to the other status bits is harmless */
#define RTSR_AL  BIT(0)
#define RTSR_HZ  BIT(1)
#define RTSR_ALE BIT(2)
#define RTSR_HZE BIT(3)

#define RTC_PXA_ALARM_MASK                                                                         \
	(RTC_ALARM_TIME_MASK_SECOND | RTC_ALARM_TIME_MASK_MINUTE | RTC_ALARM_TIME_MASK_HOUR |      \
	 RTC_ALARM_TIME_MASK_MONTHDAY | RTC_ALARM_TIME_MASK_MONTH | RTC_ALARM_TIME_MASK_YEAR)

/* Bound on the search for the next matching second; Feb 29 needs a few hundred steps */
#define NEXT_MATCH_STEPS 4096U

struct rtc_pxa_config {
	mem_addr_t base;
	void (*irq_config)(void);
};

struct rtc_pxa_data {
	struct k_spinlock lock;
#ifdef CONFIG_RTC_ALARM
	struct rtc_time alarm_time;
	uint16_t alarm_mask;
	bool alarm_pending;
	rtc_alarm_callback alarm_callback;
	void *alarm_user_data;
#endif
#ifdef CONFIG_RTC_UPDATE
	rtc_update_callback update_callback;
	void *update_user_data;
#endif
};

static inline uint32_t rtc_pxa_read(const struct device *dev, uint32_t reg)
{
	const struct rtc_pxa_config *cfg = dev->config;

	return sys_read32(cfg->base + reg);
}

static inline void rtc_pxa_write(const struct device *dev, uint32_t reg, uint32_t val)
{
	const struct rtc_pxa_config *cfg = dev->config;

	sys_write32(val, cfg->base + reg);
}

#if defined(CONFIG_RTC_ALARM) || defined(CONFIG_RTC_UPDATE)
/* Set or clear interrupt enables in RTSR without clearing pending status */
static void rtc_pxa_enable(const struct device *dev, uint32_t bits, bool on)
{
	uint32_t rtsr = rtc_pxa_read(dev, RTSR) & (RTSR_ALE | RTSR_HZE);

	rtsr = on ? (rtsr | bits) : (rtsr & ~bits);
	rtc_pxa_write(dev, RTSR, rtsr);
}
#endif

static void rtc_pxa_to_rtc_time(uint32_t secs, struct rtc_time *timeptr)
{
	time_t t = secs;
	struct tm tm;

	(void)gmtime_r(&t, &tm);

	*timeptr = (struct rtc_time){
		.tm_sec = tm.tm_sec,
		.tm_min = tm.tm_min,
		.tm_hour = tm.tm_hour,
		.tm_mday = tm.tm_mday,
		.tm_mon = tm.tm_mon,
		.tm_year = tm.tm_year,
		.tm_wday = tm.tm_wday,
		.tm_yday = tm.tm_yday,
		.tm_isdst = -1,
	};
}

static int64_t rtc_pxa_from_fields(int year, int mon, int mday, int hour, int min, int sec)
{
	struct tm tm = {
		.tm_sec = sec,
		.tm_min = min,
		.tm_hour = hour,
		.tm_mday = mday,
		.tm_mon = mon,
		.tm_year = year,
	};

	return timeutil_timegm64(&tm);
}

#ifdef CONFIG_RTC_ALARM

/*
 * The first second after now that matches the masked fields of the alarm.
 * On a mismatch, skip to the start of the next unit of the largest field
 * that does not match, which resets the smaller fields.
 */
static int rtc_pxa_next_match(uint32_t now, uint16_t mask, const struct rtc_time *alarm,
			      uint32_t *match)
{
	int64_t t = (int64_t)now + 1;

	for (uint32_t i = 0U; i < NEXT_MATCH_STEPS; i++) {
		struct rtc_time tm;

		if (t > UINT32_MAX) {
			return -ERANGE;
		}

		rtc_pxa_to_rtc_time((uint32_t)t, &tm);

		if (((mask & RTC_ALARM_TIME_MASK_YEAR) != 0U) && (tm.tm_year != alarm->tm_year)) {
			if (tm.tm_year > alarm->tm_year) {
				return -ERANGE;
			}
			t = rtc_pxa_from_fields(alarm->tm_year, 0, 1, 0, 0, 0);
		} else if (((mask & RTC_ALARM_TIME_MASK_MONTH) != 0U) &&
			   (tm.tm_mon != alarm->tm_mon)) {
			t = (tm.tm_mon == 11) ? rtc_pxa_from_fields(tm.tm_year + 1, 0, 1, 0, 0, 0)
					      : rtc_pxa_from_fields(tm.tm_year, tm.tm_mon + 1, 1,
								    0, 0, 0);
		} else if (((mask & RTC_ALARM_TIME_MASK_MONTHDAY) != 0U) &&
			   (tm.tm_mday != alarm->tm_mday)) {
			t += 86400 - ((tm.tm_hour * 3600) + (tm.tm_min * 60) + tm.tm_sec);
		} else if (((mask & RTC_ALARM_TIME_MASK_HOUR) != 0U) &&
			   (tm.tm_hour != alarm->tm_hour)) {
			t += 3600 - ((tm.tm_min * 60) + tm.tm_sec);
		} else if (((mask & RTC_ALARM_TIME_MASK_MINUTE) != 0U) &&
			   (tm.tm_min != alarm->tm_min)) {
			t += 60 - tm.tm_sec;
		} else if (((mask & RTC_ALARM_TIME_MASK_SECOND) != 0U) &&
			   (tm.tm_sec != alarm->tm_sec)) {
			t += 1;
		} else {
			*match = (uint32_t)t;
			return 0;
		}
	}

	return -ERANGE;
}

/* Point RTAR at the next match, or turn the alarm off if there is none */
static void rtc_pxa_arm(const struct device *dev, struct rtc_pxa_data *data)
{
	uint32_t match;

	if ((data->alarm_mask != 0U) &&
	    (rtc_pxa_next_match(rtc_pxa_read(dev, RCNR), data->alarm_mask, &data->alarm_time,
				&match) == 0)) {
		rtc_pxa_write(dev, RTAR, match);
		rtc_pxa_enable(dev, RTSR_ALE, true);
	} else {
		rtc_pxa_enable(dev, RTSR_ALE, false);
	}
}

#endif /* CONFIG_RTC_ALARM */

static int rtc_pxa_set_time(const struct device *dev, const struct rtc_time *timeptr)
{
	struct rtc_pxa_data *data = dev->data;
	int64_t secs;

	if ((timeptr == NULL) || !rtc_utils_validate_rtc_time(timeptr, RTC_PXA_ALARM_MASK)) {
		return -EINVAL;
	}

	secs = rtc_pxa_from_fields(timeptr->tm_year, timeptr->tm_mon, timeptr->tm_mday,
				   timeptr->tm_hour, timeptr->tm_min, timeptr->tm_sec);
	if ((secs < 0) || (secs > UINT32_MAX)) {
		return -EINVAL;
	}

	K_SPINLOCK(&data->lock) {
		rtc_pxa_write(dev, RCNR, (uint32_t)secs);
#ifdef CONFIG_RTC_ALARM
		/* The next match of the alarm moved with the clock */
		rtc_pxa_arm(dev, data);
#endif
	}

	return 0;
}

static int rtc_pxa_get_time(const struct device *dev, struct rtc_time *timeptr)
{
	if (timeptr == NULL) {
		return -EINVAL;
	}

	rtc_pxa_to_rtc_time(rtc_pxa_read(dev, RCNR), timeptr);

	return 0;
}

#ifdef CONFIG_RTC_ALARM

static int rtc_pxa_alarm_get_supported_fields(const struct device *dev, uint16_t id,
					      uint16_t *mask)
{
	ARG_UNUSED(dev);

	if (id != 0U) {
		return -EINVAL;
	}

	*mask = RTC_PXA_ALARM_MASK;

	return 0;
}

static int rtc_pxa_alarm_set_time(const struct device *dev, uint16_t id, uint16_t mask,
				  const struct rtc_time *timeptr)
{
	struct rtc_pxa_data *data = dev->data;

	if ((id != 0U) || ((mask & ~RTC_PXA_ALARM_MASK) != 0U)) {
		return -EINVAL;
	}

	if ((mask != 0U) && ((timeptr == NULL) || !rtc_utils_validate_rtc_time(timeptr, mask))) {
		return -EINVAL;
	}

	K_SPINLOCK(&data->lock) {
		data->alarm_mask = mask;
		data->alarm_pending = false;
		if (mask != 0U) {
			data->alarm_time = *timeptr;
		}
		rtc_pxa_write(dev, RTSR, (rtc_pxa_read(dev, RTSR) & RTSR_HZE) | RTSR_AL);
		rtc_pxa_arm(dev, data);
	}

	return 0;
}

static int rtc_pxa_alarm_get_time(const struct device *dev, uint16_t id, uint16_t *mask,
				  struct rtc_time *timeptr)
{
	struct rtc_pxa_data *data = dev->data;

	if ((id != 0U) || (mask == NULL) || (timeptr == NULL)) {
		return -EINVAL;
	}

	K_SPINLOCK(&data->lock) {
		*mask = data->alarm_mask;
		*timeptr = data->alarm_time;
	}

	return 0;
}

static int rtc_pxa_alarm_is_pending(const struct device *dev, uint16_t id)
{
	struct rtc_pxa_data *data = dev->data;
	int ret = 0;

	if (id != 0U) {
		return -EINVAL;
	}

	K_SPINLOCK(&data->lock) {
		ret = data->alarm_pending ? 1 : 0;
		data->alarm_pending = false;
	}

	return ret;
}

static int rtc_pxa_alarm_set_callback(const struct device *dev, uint16_t id,
				      rtc_alarm_callback callback, void *user_data)
{
	struct rtc_pxa_data *data = dev->data;

	if (id != 0U) {
		return -EINVAL;
	}

	K_SPINLOCK(&data->lock) {
		data->alarm_callback = callback;
		data->alarm_user_data = user_data;
	}

	return 0;
}

#endif /* CONFIG_RTC_ALARM */

#ifdef CONFIG_RTC_UPDATE

static int rtc_pxa_update_set_callback(const struct device *dev, rtc_update_callback callback,
				       void *user_data)
{
	struct rtc_pxa_data *data = dev->data;

	K_SPINLOCK(&data->lock) {
		data->update_callback = callback;
		data->update_user_data = user_data;
		rtc_pxa_enable(dev, RTSR_HZE, callback != NULL);
	}

	return 0;
}

#endif /* CONFIG_RTC_UPDATE */

static DEVICE_API(rtc, rtc_pxa_api) = {
	.set_time = rtc_pxa_set_time,
	.get_time = rtc_pxa_get_time,
#ifdef CONFIG_RTC_ALARM
	.alarm_get_supported_fields = rtc_pxa_alarm_get_supported_fields,
	.alarm_set_time = rtc_pxa_alarm_set_time,
	.alarm_get_time = rtc_pxa_alarm_get_time,
	.alarm_is_pending = rtc_pxa_alarm_is_pending,
	.alarm_set_callback = rtc_pxa_alarm_set_callback,
#endif
#ifdef CONFIG_RTC_UPDATE
	.update_set_callback = rtc_pxa_update_set_callback,
#endif
};

/* One handler for both sources: QEMU raises the 1 Hz tick on the alarm source too */
static void rtc_pxa_isr(const struct device *dev)
{
	struct rtc_pxa_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	uint32_t rtsr = rtc_pxa_read(dev, RTSR);
	uint32_t pending = 0U;
#ifdef CONFIG_RTC_ALARM
	rtc_alarm_callback alarm_callback = NULL;
	void *alarm_user_data = NULL;
#endif
#ifdef CONFIG_RTC_UPDATE
	rtc_update_callback update_callback = NULL;
	void *update_user_data = NULL;
#endif

	if ((rtsr & (RTSR_AL | RTSR_ALE)) == (RTSR_AL | RTSR_ALE)) {
		pending |= RTSR_AL;
	}
	if ((rtsr & (RTSR_HZ | RTSR_HZE)) == (RTSR_HZ | RTSR_HZE)) {
		pending |= RTSR_HZ;
	}

	/* Clear what fired, and any stale status of a disabled source */
	rtc_pxa_write(dev, RTSR, (rtsr & (RTSR_ALE | RTSR_HZE)) | (rtsr & (RTSR_AL | RTSR_HZ)));

#ifdef CONFIG_RTC_ALARM
	if ((pending & RTSR_AL) != 0U) {
		data->alarm_pending = true;
		alarm_callback = data->alarm_callback;
		alarm_user_data = data->alarm_user_data;
		rtc_pxa_arm(dev, data);
	}
#endif

#ifdef CONFIG_RTC_UPDATE
	if ((pending & RTSR_HZ) != 0U) {
		update_callback = data->update_callback;
		update_user_data = data->update_user_data;
	}
#endif

	k_spin_unlock(&data->lock, key);

#ifdef CONFIG_RTC_ALARM
	if (alarm_callback != NULL) {
		alarm_callback(dev, 0, alarm_user_data);
	}
#endif

#ifdef CONFIG_RTC_UPDATE
	if (update_callback != NULL) {
		update_callback(dev, update_user_data);
	}
#endif
}

static int rtc_pxa_init(const struct device *dev)
{
	const struct rtc_pxa_config *cfg = dev->config;

	/*
	 * Leave RCNR alone: it holds the time. Turn off and clear whatever
	 * interrupts were left on before (Linux, ahead of a kexec).
	 */
	rtc_pxa_write(dev, RTSR, RTSR_AL | RTSR_HZ);

	cfg->irq_config();

	return 0;
}

#define RTC_PXA_IRQ_CONNECT(idx, n)                                                                \
	IRQ_CONNECT(DT_INST_IRQ_BY_IDX(n, idx, irq), DT_INST_IRQ_BY_IDX(n, idx, priority),         \
		    rtc_pxa_isr, DEVICE_DT_INST_GET(n), 0);                                        \
	irq_enable(DT_INST_IRQ_BY_IDX(n, idx, irq));

#define RTC_PXA_INIT(n)                                                                            \
	static void rtc_pxa_irq_config_##n(void)                                                   \
	{                                                                                          \
		LISTIFY(DT_INST_NUM_IRQS(n), RTC_PXA_IRQ_CONNECT, (), n)                           \
	}                                                                                          \
                                                                                                   \
	static const struct rtc_pxa_config rtc_pxa_config_##n = {                                  \
		.base = DT_INST_REG_ADDR(n),                                                       \
		.irq_config = rtc_pxa_irq_config_##n,                                              \
	};                                                                                         \
                                                                                                   \
	static struct rtc_pxa_data rtc_pxa_data_##n;                                               \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, rtc_pxa_init, NULL, &rtc_pxa_data_##n, &rtc_pxa_config_##n,       \
			      POST_KERNEL, CONFIG_RTC_INIT_PRIORITY, &rtc_pxa_api);

DT_INST_FOREACH_STATUS_OKAY(RTC_PXA_INIT)
