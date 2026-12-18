/*
 * Copyright (c) 2026 Takayuki Goto
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Maxim MAX1111 8-bit serial ADC
 *
 * A conversion is one control byte followed by two bytes clocked in with the
 * chip select held: in external clock mode the result comes out MSB first
 * one clock after the control byte, so it spans the two bytes as
 * 00RRRRRR RR000000. The bits around it must read as zero, as Linux's
 * max1111 driver checks.
 *
 * The channel goes into SEL2..SEL1 (bits 6..5; SEL0 is ignored), as in
 * Linux. Only single-ended inputs against COM are supported, against the
 * internal 2.048 V reference.
 */

#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#define DT_DRV_COMPAT maxim_max1111

LOG_MODULE_REGISTER(adc_max1111, CONFIG_ADC_LOG_LEVEL);

#define ADC_CONTEXT_USES_KERNEL_TIMER
#include "adc_context.h"

#define MAX1111_RESOLUTION 8U
#define MAX1111_CHANNELS   4U
#define MAX1111_SEL_SHIFT  5U
#define MAX1111_REF_MV     2048U

/* Control byte */
#define MAX1111_CTRL_PD0   BIT(0)
#define MAX1111_CTRL_PD1   BIT(1)
#define MAX1111_CTRL_SGL   BIT(2)
#define MAX1111_CTRL_UNI   BIT(3)
#define MAX1111_CTRL_START BIT(7)

/* Full power, external clock, unipolar, single-ended */
#define MAX1111_CTRL                                                                               \
	(MAX1111_CTRL_START | MAX1111_CTRL_UNI | MAX1111_CTRL_SGL | MAX1111_CTRL_PD1 |             \
	 MAX1111_CTRL_PD0)

struct max1111_config {
	struct spi_dt_spec bus;
};

struct max1111_data {
	struct adc_context ctx;
	const struct device *dev;
	uint16_t *buffer;
	uint16_t *repeat_buffer;
	uint32_t channels;
	struct k_thread thread;
	struct k_sem sem;

	K_KERNEL_STACK_MEMBER(stack, CONFIG_ADC_MAX1111_ACQUISITION_THREAD_STACK_SIZE);
};

static int max1111_channel_setup(const struct device *dev,
				 const struct adc_channel_cfg *channel_cfg)
{
	ARG_UNUSED(dev);

	if (channel_cfg->gain != ADC_GAIN_1) {
		LOG_ERR("unsupported gain %d", channel_cfg->gain);
		return -ENOTSUP;
	}

	if (channel_cfg->reference != ADC_REF_INTERNAL) {
		LOG_ERR("unsupported reference %d", channel_cfg->reference);
		return -ENOTSUP;
	}

	if (channel_cfg->acquisition_time != ADC_ACQ_TIME_DEFAULT) {
		LOG_ERR("unsupported acquisition time %d", channel_cfg->acquisition_time);
		return -ENOTSUP;
	}

	if (channel_cfg->differential) {
		LOG_ERR("differential inputs are not supported");
		return -ENOTSUP;
	}

	if (channel_cfg->channel_id >= MAX1111_CHANNELS) {
		LOG_ERR("unsupported channel %d", channel_cfg->channel_id);
		return -ENOTSUP;
	}

	return 0;
}

static int max1111_start_read(const struct device *dev, const struct adc_sequence *sequence)
{
	struct max1111_data *data = dev->data;
	size_t needed;

	if (sequence->resolution != MAX1111_RESOLUTION) {
		LOG_ERR("unsupported resolution %d", sequence->resolution);
		return -ENOTSUP;
	}

	if ((sequence->channels == 0U) ||
	    ((sequence->channels & ~BIT_MASK(MAX1111_CHANNELS)) != 0U)) {
		LOG_ERR("unsupported channels 0x%08x", sequence->channels);
		return -ENOTSUP;
	}

	if (sequence->oversampling != 0U) {
		LOG_ERR("oversampling is not supported");
		return -ENOTSUP;
	}

	needed = POPCOUNT(sequence->channels) * sizeof(uint16_t);
	if (sequence->options != NULL) {
		needed *= 1U + sequence->options->extra_samplings;
	}

	if (sequence->buffer_size < needed) {
		return -ENOMEM;
	}

	data->buffer = sequence->buffer;
	adc_context_start_read(&data->ctx, sequence);

	return adc_context_wait_for_completion(&data->ctx);
}

static int max1111_read_async(const struct device *dev, const struct adc_sequence *sequence,
			      struct k_poll_signal *async)
{
	struct max1111_data *data = dev->data;
	int ret;

	adc_context_lock(&data->ctx, async != NULL, async);
	ret = max1111_start_read(dev, sequence);
	adc_context_release(&data->ctx, ret);

	return ret;
}

static int max1111_read(const struct device *dev, const struct adc_sequence *sequence)
{
	return max1111_read_async(dev, sequence, NULL);
}

static void adc_context_start_sampling(struct adc_context *ctx)
{
	struct max1111_data *data = CONTAINER_OF(ctx, struct max1111_data, ctx);

	data->channels = ctx->sequence.channels;
	data->repeat_buffer = data->buffer;
	k_sem_give(&data->sem);
}

static void adc_context_update_buffer_pointer(struct adc_context *ctx, bool repeat_sampling)
{
	struct max1111_data *data = CONTAINER_OF(ctx, struct max1111_data, ctx);

	if (repeat_sampling) {
		data->buffer = data->repeat_buffer;
	}
}

static int max1111_read_channel(const struct device *dev, uint8_t channel, uint16_t *result)
{
	const struct max1111_config *config = dev->config;
	uint8_t tx[3] = {MAX1111_CTRL | (channel << MAX1111_SEL_SHIFT), 0U, 0U};
	uint8_t rx[3];
	const struct spi_buf tx_buf = {.buf = tx, .len = sizeof(tx)};
	const struct spi_buf rx_buf = {.buf = rx, .len = sizeof(rx)};
	const struct spi_buf_set tx_set = {.buffers = &tx_buf, .count = 1};
	const struct spi_buf_set rx_set = {.buffers = &rx_buf, .count = 1};
	int ret;

	ret = spi_transceive_dt(&config->bus, &tx_set, &rx_set);
	if (ret < 0) {
		return ret;
	}

	if (((rx[1] & 0xc0U) != 0U) || ((rx[2] & 0x3fU) != 0U)) {
		LOG_ERR("bad frame %02x %02x on channel %u", rx[1], rx[2], channel);
		return -EIO;
	}

	*result = (uint16_t)((rx[1] << 2) | (rx[2] >> 6));

	return 0;
}

static void max1111_acquisition_thread(void *p1, void *p2, void *p3)
{
	struct max1111_data *data = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (true) {
		int ret = 0;

		k_sem_take(&data->sem, K_FOREVER);

		while (data->channels != 0U) {
			uint8_t channel = find_lsb_set(data->channels) - 1U;
			uint16_t result;

			ret = max1111_read_channel(data->dev, channel, &result);
			if (ret < 0) {
				LOG_ERR("failed to read channel %u (%d)", channel, ret);
				adc_context_complete(&data->ctx, ret);
				break;
			}

			*data->buffer++ = result;
			WRITE_BIT(data->channels, channel, 0);
		}

		if (ret == 0) {
			adc_context_on_sampling_done(&data->ctx, data->dev);
		}
	}
}

static int max1111_init(const struct device *dev)
{
	const struct max1111_config *config = dev->config;
	struct max1111_data *data = dev->data;
	k_tid_t tid;

	data->dev = dev;
	k_sem_init(&data->sem, 0, 1);

	if (!spi_is_ready_dt(&config->bus)) {
		LOG_ERR("SPI bus is not ready");
		return -ENODEV;
	}

	tid = k_thread_create(&data->thread, data->stack, K_KERNEL_STACK_SIZEOF(data->stack),
			      max1111_acquisition_thread, data, NULL, NULL,
			      CONFIG_ADC_MAX1111_ACQUISITION_THREAD_PRIO, 0, K_NO_WAIT);
	k_thread_name_set(tid, dev->name);

	adc_context_unlock_unconditionally(&data->ctx);

	return 0;
}

static DEVICE_API(adc, max1111_api) = {
	.channel_setup = max1111_channel_setup,
	.read = max1111_read,
#ifdef CONFIG_ADC_ASYNC
	.read_async = max1111_read_async,
#endif
	.ref_internal = MAX1111_REF_MV,
};

#define MAX1111_INIT(n)                                                                            \
	static struct max1111_data max1111_data_##n = {                                            \
		ADC_CONTEXT_INIT_TIMER(max1111_data_##n, ctx),                                     \
		ADC_CONTEXT_INIT_LOCK(max1111_data_##n, ctx),                                      \
		ADC_CONTEXT_INIT_SYNC(max1111_data_##n, ctx),                                      \
	};                                                                                         \
                                                                                                   \
	static const struct max1111_config max1111_config_##n = {                                  \
		.bus = SPI_DT_SPEC_INST_GET(n, SPI_OP_MODE_CONTROLLER | SPI_TRANSFER_MSB |         \
						       SPI_WORD_SET(8)),                           \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, max1111_init, NULL, &max1111_data_##n, &max1111_config_##n,       \
			      POST_KERNEL, CONFIG_ADC_INIT_PRIORITY, &max1111_api);

DT_INST_FOREACH_STATUS_OKAY(MAX1111_INIT)
