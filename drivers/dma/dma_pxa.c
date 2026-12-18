/*
 * Copyright (c) 2026 Takayuki Goto
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Intel/Marvell PXA2xx DMA controller
 *
 * Every channel runs in descriptor fetch mode: a transfer is a chain of
 * 16-byte descriptors (next descriptor, source, target, command), each
 * moving up to 8191 bytes. A block longer than that takes several
 * descriptors. The last descriptor of a chain has the stop bit in its next
 * pointer, and the stop interrupt then reports completion; a cyclic chain
 * points back to its first descriptor instead and reports each block
 * through the end interrupt.
 *
 * All channels share one interrupt source, and DINT tells which of them
 * need service. As in Linux, the handler writes a channel's DCSR back as
 * read, which clears its sticky status bits and leaves it running.
 *
 * Peripheral requests are routed to a channel through DRCMR, numbered as in
 * the PXA27x manual; the request is the slot cell of a dmas specifier.
 *
 * The controller cannot pause a channel: once RUN is cleared, setting it
 * again fetches the next descriptor and drops what was left of the current
 * one. Suspending therefore copies the channel registers into a spare
 * descriptor of the channel, which resuming starts from.
 */

#define DT_DRV_COMPAT intel_pxa2xx_dma

#include <errno.h>
#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/linker/section_tags.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(dma_pxa, CONFIG_DMA_LOG_LEVEL);

#define DCSR(ch)  (0x0000U + ((ch) * 4U))
#define DALGN     0x00a0U
#define DINT      0x00f0U
#define DDADR(ch) (0x0200U + ((ch) * 16U))
#define DSADR(ch) (0x0204U + ((ch) * 16U))
#define DTADR(ch) (0x0208U + ((ch) * 16U))
#define DCMD(ch)  (0x020cU + ((ch) * 16U))

/* DRCMR0-63 at 0x100, DRCMR64 and up at 0x1100 */
#define DRCMR(req) (((req) < 64U) ? (0x0100U + ((req) * 4U)) : (0x1100U + (((req) - 64U) * 4U)))

#define DCSR_RUN       BIT(31)
#define DCSR_NODESC    BIT(30)
#define DCSR_STOPIRQEN BIT(29)
#define DCSR_EORINT    BIT(9)
#define DCSR_STOPSTATE BIT(3)
#define DCSR_ENDINTR   BIT(2)
#define DCSR_STARTINTR BIT(1)
#define DCSR_BUSERR    BIT(0)
#define DCSR_STICKY    (DCSR_EORINT | DCSR_ENDINTR | DCSR_STARTINTR | DCSR_BUSERR)

#define DRCMR_MAPVLD BIT(7)

#define DDADR_STOP BIT(0)
#define DDADR_MASK 0xfffffff0U

#define DCMD_INCSRCADDR BIT(31)
#define DCMD_INCTRGADDR BIT(30)
#define DCMD_FLOWSRC    BIT(29)
#define DCMD_FLOWTRG    BIT(28)
#define DCMD_ENDIRQEN   BIT(21)
#define DCMD_BURST8     (1U << 16)
#define DCMD_BURST16    (2U << 16)
#define DCMD_BURST32    (3U << 16)
#define DCMD_WIDTH1     (1U << 14)
#define DCMD_WIDTH2     (2U << 14)
#define DCMD_WIDTH4     (3U << 14)
#define DCMD_LENGTH     0x1fffU

/* Longest piece of a block per descriptor, kept a multiple of the widest burst */
#define DESC_MAX_BYTES (DCMD_LENGTH & ~31U)

/* Addresses aligned to this need no DALGN */
#define DMA_PXA_ALIGN 8U

/* A stopping channel finishes its current burst first */
#define STOP_WAIT_LOOPS 10000U

struct dma_pxa_desc {
	uint32_t ddadr;
	uint32_t dsadr;
	uint32_t dtadr;
	uint32_t dcmd;
} __aligned(16);

struct dma_pxa_channel {
	struct dma_pxa_desc *desc;
	uint32_t num_desc;
	/* Command bits common to every descriptor of the channel */
	uint32_t dcmd;
	/* DRCMR the channel is mapped to, or UINT32_MAX for memory to memory */
	uint32_t request;
	uint32_t total;
	enum dma_channel_direction dir;
	dma_callback_t callback;
	void *user_data;
	bool block_callback;
	bool error_callback;
	bool cyclic;
	bool configured;
	bool busy;
	bool suspended;
};

struct dma_pxa_config {
	mem_addr_t base;
	uint32_t num_channels;
	uint32_t num_requests;
	struct dma_pxa_desc *desc_pool;
	void (*irq_config)(void);
};

struct dma_pxa_data {
	/* dma_context needs to be first */
	struct dma_context ctx;
	struct dma_pxa_channel *channels;
};

static inline uint32_t dma_pxa_read(const struct device *dev, uint32_t reg)
{
	const struct dma_pxa_config *cfg = dev->config;

	return sys_read32(cfg->base + reg);
}

static inline void dma_pxa_write(const struct device *dev, uint32_t reg, uint32_t val)
{
	const struct dma_pxa_config *cfg = dev->config;

	sys_write32(val, cfg->base + reg);
}

static int dma_pxa_width(uint32_t size, uint32_t *dcmd)
{
	switch (size) {
	case 1U:
		*dcmd |= DCMD_WIDTH1;
		return 0;
	case 2U:
		*dcmd |= DCMD_WIDTH2;
		return 0;
	case 4U:
		*dcmd |= DCMD_WIDTH4;
		return 0;
	default:
		return -EINVAL;
	}
}

/* burst_length counts data units of the given size; 0 picks the largest burst */
static int dma_pxa_burst(uint32_t length, uint32_t size, uint32_t *dcmd)
{
	switch (length * size) {
	case 8U:
		*dcmd |= DCMD_BURST8;
		return 0;
	case 16U:
		*dcmd |= DCMD_BURST16;
		return 0;
	case 0U:
	case 32U:
		*dcmd |= DCMD_BURST32;
		return 0;
	default:
		return -EINVAL;
	}
}

static int dma_pxa_addr_adj(uint16_t adj, uint32_t inc, uint32_t *dcmd)
{
	switch (adj) {
	case DMA_ADDR_ADJ_INCREMENT:
		*dcmd |= inc;
		return 0;
	case DMA_ADDR_ADJ_NO_CHANGE:
		return 0;
	default:
		return -ENOTSUP;
	}
}

/* Command bits for the direction, sizes and address adjustment of a transfer */
static int dma_pxa_command(const struct dma_config *config, uint32_t *dcmd)
{
	const struct dma_block_config *block = config->head_block;
	int ret;

	*dcmd = 0U;

	switch (config->channel_direction) {
	case MEMORY_TO_MEMORY:
		/*
		 * WIDTH stays 0, as the manual asks for memory-to-memory
		 * moves, except for QEMU. The burst is free to pick.
		 */
		if (IS_ENABLED(CONFIG_DMA_PXA_QEMU_MEM_WIDTH)) {
			*dcmd |= DCMD_WIDTH1;
		}
		if (dma_pxa_burst(config->source_burst_length, config->source_data_size, dcmd) <
		    0) {
			*dcmd |= DCMD_BURST32;
		}
		break;
	case MEMORY_TO_PERIPHERAL:
		*dcmd |= DCMD_FLOWTRG;
		ret = dma_pxa_width(config->dest_data_size, dcmd);
		if (ret == 0) {
			ret = dma_pxa_burst(config->dest_burst_length, config->dest_data_size,
					    dcmd);
		}
		if (ret < 0) {
			return ret;
		}
		break;
	case PERIPHERAL_TO_MEMORY:
		*dcmd |= DCMD_FLOWSRC;
		ret = dma_pxa_width(config->source_data_size, dcmd);
		if (ret == 0) {
			ret = dma_pxa_burst(config->source_burst_length, config->source_data_size,
					    dcmd);
		}
		if (ret < 0) {
			return ret;
		}
		break;
	default:
		return -ENOTSUP;
	}

	/* Peripheral FIFOs are reached at a fixed address whatever is asked */
	if (config->channel_direction != PERIPHERAL_TO_MEMORY) {
		ret = dma_pxa_addr_adj(block->source_addr_adj, DCMD_INCSRCADDR, dcmd);
		if (ret < 0) {
			return ret;
		}
	}

	if (config->channel_direction != MEMORY_TO_PERIPHERAL) {
		ret = dma_pxa_addr_adj(block->dest_addr_adj, DCMD_INCTRGADDR, dcmd);
		if (ret < 0) {
			return ret;
		}
	}

	return 0;
}

/*
 * Lay the blocks out as a descriptor chain. Returns the number of
 * descriptors, or a negative error.
 */
static int dma_pxa_build(struct dma_pxa_channel *chan, const struct dma_block_config *block,
			 uint32_t max_desc, bool *unaligned)
{
	uint32_t n = 0U;

	chan->total = 0U;
	*unaligned = false;

	for (; block != NULL; block = block->next_block) {
		uint32_t src = block->source_address;
		uint32_t dst = block->dest_address;
		uint32_t left = block->block_size;

		if (left == 0U) {
			return -EINVAL;
		}

		if (((src | dst) & (DMA_PXA_ALIGN - 1U)) != 0U) {
			*unaligned = true;
		}

		chan->total += left;

		while (left > 0U) {
			uint32_t len = MIN(left, DESC_MAX_BYTES);
			struct dma_pxa_desc *desc;

			if (n == max_desc) {
				LOG_ERR("more than %u descriptors needed", max_desc);
				return -ENOMEM;
			}

			desc = &chan->desc[n];
			desc->dsadr = src;
			desc->dtadr = dst;
			desc->dcmd = chan->dcmd | len;
			desc->ddadr = (uint32_t)(uintptr_t)&chan->desc[n + 1U];

			if ((chan->dcmd & DCMD_INCSRCADDR) != 0U) {
				src += len;
			}
			if ((chan->dcmd & DCMD_INCTRGADDR) != 0U) {
				dst += len;
			}
			left -= len;
			n++;

			/* The end of each block can raise the end interrupt */
			if ((left == 0U) && (chan->block_callback || chan->cyclic)) {
				desc->dcmd |= DCMD_ENDIRQEN;
			}
		}
	}

	if (n == 0U) {
		return -EINVAL;
	}

	if (chan->cyclic) {
		chan->desc[n - 1U].ddadr = (uint32_t)(uintptr_t)&chan->desc[0];
	} else {
		chan->desc[n - 1U].ddadr = DDADR_STOP;
	}

	if (!IS_ENABLED(CONFIG_NOCACHE_MEMORY)) {
		sys_cache_data_flush_range(chan->desc, n * sizeof(struct dma_pxa_desc));
	}

	return (int)n;
}

static void dma_pxa_set_alignment(const struct device *dev, uint32_t channel, bool unaligned)
{
	unsigned int key = irq_lock();
	uint32_t dalgn = dma_pxa_read(dev, DALGN);

	if (unaligned) {
		dalgn |= BIT(channel);
	} else {
		dalgn &= ~BIT(channel);
	}
	dma_pxa_write(dev, DALGN, dalgn);
	irq_unlock(key);
}

static void dma_pxa_unmap(const struct device *dev, struct dma_pxa_channel *chan)
{
	if (chan->request != UINT32_MAX) {
		dma_pxa_write(dev, DRCMR(chan->request), 0U);
		chan->request = UINT32_MAX;
	}
}

/* The spare descriptor of a channel, after those of its chain */
#define RESUME_DESC CONFIG_DMA_PXA_DESCRIPTORS

/* Stop a channel and wait for it to finish its current burst */
static int dma_pxa_halt(const struct device *dev, uint32_t channel)
{
	dma_pxa_write(dev, DCSR(channel), DCSR_STICKY);

	for (uint32_t i = 0U; i < STOP_WAIT_LOOPS; i++) {
		if ((dma_pxa_read(dev, DCSR(channel)) & DCSR_STOPSTATE) != 0U) {
			return 0;
		}
	}

	LOG_ERR("channel %u does not stop", channel);

	return -EIO;
}

static int dma_pxa_config(const struct device *dev, uint32_t channel, struct dma_config *config)
{
	const struct dma_pxa_config *cfg = dev->config;
	struct dma_pxa_data *data = dev->data;
	struct dma_pxa_channel *chan;
	bool unaligned;
	int ret;

	if (channel >= cfg->num_channels) {
		return -EINVAL;
	}

	chan = &data->channels[channel];

	if (chan->busy) {
		return -EBUSY;
	}

	if ((config->head_block == NULL) || (config->block_count == 0U)) {
		return -EINVAL;
	}

	if ((config->channel_direction != MEMORY_TO_MEMORY) &&
	    (config->dma_slot >= cfg->num_requests)) {
		return -EINVAL;
	}

	if (config->source_chaining_en || config->dest_chaining_en) {
		return -ENOTSUP;
	}

	ret = dma_pxa_command(config, &chan->dcmd);
	if (ret < 0) {
		LOG_ERR("unsupported transfer on channel %u", channel);
		return ret;
	}

	chan->dir = config->channel_direction;
	chan->callback = config->dma_callback;
	chan->user_data = config->user_data;
	chan->block_callback = config->complete_callback_en;
	chan->error_callback = !config->error_callback_dis;
	chan->cyclic = config->cyclic || config->head_block->source_reload_en ||
		       config->head_block->dest_reload_en;

	ret = dma_pxa_build(chan, config->head_block, CONFIG_DMA_PXA_DESCRIPTORS, &unaligned);
	if (ret < 0) {
		chan->configured = false;
		return ret;
	}
	chan->num_desc = ret;

	dma_pxa_set_alignment(dev, channel, unaligned);

	dma_pxa_unmap(dev, chan);
	if (chan->dir != MEMORY_TO_MEMORY) {
		chan->request = config->dma_slot;
		dma_pxa_write(dev, DRCMR(chan->request), DRCMR_MAPVLD | channel);
	}

	chan->configured = true;

	return 0;
}

static int dma_pxa_reload(const struct device *dev, uint32_t channel, uint32_t src, uint32_t dst,
			  size_t size)
{
	const struct dma_pxa_config *cfg = dev->config;
	struct dma_pxa_data *data = dev->data;
	struct dma_block_config block = {
		.source_address = src,
		.dest_address = dst,
		.block_size = size,
	};
	struct dma_pxa_channel *chan;
	bool unaligned;
	int ret;

	if (channel >= cfg->num_channels) {
		return -EINVAL;
	}

	chan = &data->channels[channel];

	if (!chan->configured) {
		return -EINVAL;
	}

	if (chan->busy) {
		return -EBUSY;
	}

	ret = dma_pxa_build(chan, &block, CONFIG_DMA_PXA_DESCRIPTORS, &unaligned);
	if (ret < 0) {
		chan->configured = false;
		return ret;
	}
	chan->num_desc = ret;

	dma_pxa_set_alignment(dev, channel, unaligned);

	return 0;
}

static int dma_pxa_start(const struct device *dev, uint32_t channel)
{
	const struct dma_pxa_config *cfg = dev->config;
	struct dma_pxa_data *data = dev->data;
	struct dma_pxa_channel *chan;
	uint32_t dcsr = DCSR_RUN;

	if (channel >= cfg->num_channels) {
		return -EINVAL;
	}

	chan = &data->channels[channel];

	if (!chan->configured) {
		return -EINVAL;
	}

	if (chan->busy) {
		return 0;
	}

	/* A cyclic chain never stops: it reports through the end interrupt */
	if (!chan->cyclic) {
		dcsr |= DCSR_STOPIRQEN;
	}

	chan->busy = true;
	chan->suspended = false;
	dma_pxa_write(dev, DCSR(channel), DCSR_STICKY);
	dma_pxa_write(dev, DDADR(channel), (uint32_t)(uintptr_t)&chan->desc[0]);
	dma_pxa_write(dev, DCSR(channel), dcsr);

	return 0;
}

static int dma_pxa_stop(const struct device *dev, uint32_t channel)
{
	const struct dma_pxa_config *cfg = dev->config;
	struct dma_pxa_data *data = dev->data;
	struct dma_pxa_channel *chan;
	int ret;

	if (channel >= cfg->num_channels) {
		return -EINVAL;
	}

	chan = &data->channels[channel];

	ret = dma_pxa_halt(dev, channel);
	chan->busy = false;
	chan->suspended = false;

	return ret;
}

static int dma_pxa_suspend(const struct device *dev, uint32_t channel)
{
	const struct dma_pxa_config *cfg = dev->config;
	struct dma_pxa_data *data = dev->data;
	struct dma_pxa_channel *chan;
	struct dma_pxa_desc *resume;
	unsigned int key;
	int ret;

	if (channel >= cfg->num_channels) {
		return -EINVAL;
	}

	chan = &data->channels[channel];
	resume = &chan->desc[RESUME_DESC];

	key = irq_lock();

	if (!chan->busy || chan->suspended) {
		irq_unlock(key);
		return chan->suspended ? 0 : -EINVAL;
	}

	ret = dma_pxa_halt(dev, channel);
	if (ret == 0) {
		resume->ddadr = dma_pxa_read(dev, DDADR(channel));
		resume->dsadr = dma_pxa_read(dev, DSADR(channel));
		resume->dtadr = dma_pxa_read(dev, DTADR(channel));
		resume->dcmd = dma_pxa_read(dev, DCMD(channel));
		chan->suspended = true;
	}

	irq_unlock(key);

	return ret;
}

static int dma_pxa_resume(const struct device *dev, uint32_t channel)
{
	const struct dma_pxa_config *cfg = dev->config;
	struct dma_pxa_data *data = dev->data;
	struct dma_pxa_channel *chan;
	struct dma_pxa_desc *resume;
	uint32_t dcsr = DCSR_RUN;
	uint32_t next;
	unsigned int key;

	if (channel >= cfg->num_channels) {
		return -EINVAL;
	}

	chan = &data->channels[channel];
	resume = &chan->desc[RESUME_DESC];

	key = irq_lock();

	if (!chan->suspended) {
		irq_unlock(key);
		return -EINVAL;
	}

	if (!chan->cyclic) {
		dcsr |= DCSR_STOPIRQEN;
	}

	if ((resume->dcmd & DCMD_LENGTH) != 0U) {
		/* Stopped within a descriptor: go on with what was left of it */
		if (!IS_ENABLED(CONFIG_NOCACHE_MEMORY)) {
			sys_cache_data_flush_range(resume, sizeof(*resume));
		}
		next = (uint32_t)(uintptr_t)resume;
	} else if ((resume->ddadr & DDADR_STOP) == 0U) {
		/* Stopped between two descriptors */
		next = resume->ddadr;
	} else {
		/* Suspended after the last byte: report the completion it missed */
		chan->suspended = false;
		chan->busy = false;
		irq_unlock(key);
		if (chan->callback != NULL) {
			chan->callback(dev, chan->user_data, channel, DMA_STATUS_COMPLETE);
		}
		return 0;
	}

	chan->suspended = false;
	dma_pxa_write(dev, DCSR(channel), DCSR_STICKY);
	dma_pxa_write(dev, DDADR(channel), next);
	dma_pxa_write(dev, DCSR(channel), dcsr);

	irq_unlock(key);

	return 0;
}

/* Bytes left in a running chain: the current descriptor's count and those after it */
static uint32_t dma_pxa_pending(const struct device *dev, uint32_t channel,
				const struct dma_pxa_channel *chan)
{
	uint32_t next = dma_pxa_read(dev, DDADR(channel));
	uint32_t pending = dma_pxa_read(dev, DCMD(channel)) & DCMD_LENGTH;
	uintptr_t first = (uintptr_t)&chan->desc[0];
	uintptr_t addr = next & DDADR_MASK;

	if (chan->cyclic || ((next & DDADR_STOP) != 0U) || (addr < first)) {
		return pending;
	}

	for (uint32_t i = (addr - first) / sizeof(struct dma_pxa_desc); i < chan->num_desc; i++) {
		pending += chan->desc[i].dcmd & DCMD_LENGTH;
	}

	return pending;
}

static int dma_pxa_get_status(const struct device *dev, uint32_t channel, struct dma_status *stat)
{
	const struct dma_pxa_config *cfg = dev->config;
	struct dma_pxa_data *data = dev->data;
	struct dma_pxa_channel *chan;

	if (channel >= cfg->num_channels) {
		return -EINVAL;
	}

	chan = &data->channels[channel];

	*stat = (struct dma_status){
		.busy = chan->busy,
		.dir = chan->dir,
	};

	if (chan->busy) {
		stat->pending_length = dma_pxa_pending(dev, channel, chan);
	}

	return 0;
}

static bool dma_pxa_chan_filter(const struct device *dev, int channel, void *filter_param)
{
	ARG_UNUSED(dev);

	/* filter_param, if given, names the one channel wanted */
	if (filter_param != NULL) {
		return channel == *(int *)filter_param;
	}

	return true;
}

static void dma_pxa_chan_release(const struct device *dev, uint32_t channel)
{
	struct dma_pxa_data *data = dev->data;
	struct dma_pxa_channel *chan = &data->channels[channel];

	(void)dma_pxa_stop(dev, channel);
	dma_pxa_unmap(dev, chan);
	chan->configured = false;
}

static DEVICE_API(dma, dma_pxa_api) = {
	.config = dma_pxa_config,
	.reload = dma_pxa_reload,
	.start = dma_pxa_start,
	.stop = dma_pxa_stop,
	.suspend = dma_pxa_suspend,
	.resume = dma_pxa_resume,
	.get_status = dma_pxa_get_status,
	.chan_filter = dma_pxa_chan_filter,
	.chan_release = dma_pxa_chan_release,
};

static void dma_pxa_channel_isr(const struct device *dev, uint32_t channel)
{
	struct dma_pxa_data *data = dev->data;
	struct dma_pxa_channel *chan = &data->channels[channel];
	uint32_t dcsr = dma_pxa_read(dev, DCSR(channel));
	bool done = false;
	int status;

	if (((dcsr & DCSR_STOPSTATE) != 0U) &&
	    ((dma_pxa_read(dev, DDADR(channel)) & DDADR_STOP) != 0U)) {
		/*
		 * The end of the chain. Clear the status and the stop
		 * interrupt enable, which keeps the source asserted while the
		 * channel stays stopped.
		 */
		dma_pxa_write(dev, DCSR(channel), dcsr & DCSR_STICKY);
		done = true;
	} else {
		/* Clear the status and keep running */
		dma_pxa_write(dev, DCSR(channel), dcsr);
	}

	if ((dcsr & DCSR_BUSERR) != 0U) {
		LOG_ERR("bus error on channel %u", channel);
		(void)dma_pxa_halt(dev, channel);
		if (chan->busy) {
			chan->busy = false;
			if (chan->error_callback && (chan->callback != NULL)) {
				chan->callback(dev, chan->user_data, channel, -EIO);
			}
		}
		return;
	}

	if (!chan->busy || chan->suspended) {
		return;
	}

	if (done) {
		chan->busy = false;
		status = DMA_STATUS_COMPLETE;
	} else if ((dcsr & DCSR_ENDINTR) != 0U) {
		status = DMA_STATUS_BLOCK;
	} else {
		return;
	}

	if (chan->callback != NULL) {
		chan->callback(dev, chan->user_data, channel, status);
	}
}

static void dma_pxa_isr(const struct device *dev)
{
	uint32_t dint = dma_pxa_read(dev, DINT);

	while (dint != 0U) {
		uint32_t channel = find_lsb_set(dint) - 1U;

		dint &= ~BIT(channel);
		dma_pxa_channel_isr(dev, channel);
	}
}

static int dma_pxa_init(const struct device *dev)
{
	const struct dma_pxa_config *cfg = dev->config;
	struct dma_pxa_data *data = dev->data;

	/* Whatever ran before (Linux, ahead of a kexec) may have left channels mapped */
	for (uint32_t i = 0U; i < cfg->num_channels; i++) {
		struct dma_pxa_channel *chan = &data->channels[i];

		dma_pxa_write(dev, DCSR(i), DCSR_STICKY);
		chan->desc = &cfg->desc_pool[i * (CONFIG_DMA_PXA_DESCRIPTORS + 1U)];
		chan->request = UINT32_MAX;
	}

	for (uint32_t i = 0U; i < cfg->num_requests; i++) {
		dma_pxa_write(dev, DRCMR(i), 0U);
	}

	dma_pxa_write(dev, DALGN, 0U);

	data->ctx.magic = DMA_MAGIC;
	data->ctx.dma_channels = cfg->num_channels;

	cfg->irq_config();

	return 0;
}

#define DMA_PXA_INIT(n)                                                                            \
	BUILD_ASSERT(DT_INST_PROP(n, dma_channels) <= 32, "at most 32 channels");                 \
                                                                                                   \
	static struct dma_pxa_desc dma_pxa_desc_##n[DT_INST_PROP(n, dma_channels) *                \
						    (CONFIG_DMA_PXA_DESCRIPTORS + 1)] __nocache;   \
	static struct dma_pxa_channel dma_pxa_channels_##n[DT_INST_PROP(n, dma_channels)];        \
	ATOMIC_DEFINE(dma_pxa_atomic_##n, DT_INST_PROP(n, dma_channels));                          \
                                                                                                   \
	static void dma_pxa_irq_config_##n(void)                                                   \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), dma_pxa_isr,                \
			    DEVICE_DT_INST_GET(n), 0);                                             \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}                                                                                          \
                                                                                                   \
	static const struct dma_pxa_config dma_pxa_config_##n = {                                  \
		.base = DT_INST_REG_ADDR(n),                                                       \
		.num_channels = DT_INST_PROP(n, dma_channels),                                     \
		.num_requests = DT_INST_PROP(n, dma_requests),                                     \
		.desc_pool = dma_pxa_desc_##n,                                                     \
		.irq_config = dma_pxa_irq_config_##n,                                              \
	};                                                                                         \
                                                                                                   \
	static struct dma_pxa_data dma_pxa_data_##n = {                                            \
		.ctx.atomic = dma_pxa_atomic_##n,                                                  \
		.channels = dma_pxa_channels_##n,                                                  \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, dma_pxa_init, NULL, &dma_pxa_data_##n, &dma_pxa_config_##n,       \
			      PRE_KERNEL_1, CONFIG_DMA_INIT_PRIORITY, &dma_pxa_api);

DT_INST_FOREACH_STATUS_OKAY(DMA_PXA_INIT)
