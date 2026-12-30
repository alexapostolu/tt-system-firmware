/*
 * Copyright (c) 2025 Tenstorrent AI ULC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>
#include <stdint.h>
#include <zephyr/device.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/dma/dma_arc_hs.h>
#include <zephyr/logging/log.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <zephyr/irq.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/arch/arc/v2/aux_regs.h>
#include <zephyr/arch/common/ffs.h>
#include <zephyr/sys/__assert.h>

#define DT_DRV_COMPAT snps_designware_dma_arc_hs

/* The driver does not program the high halves of the source and destination addresses */
BUILD_ASSERT(!IS_ENABLED(CONFIG_DMA_64BIT), "64-bit DMA addresses are not supported");

/* Client registers, for the channel selected by DMA_C_CHAN_AUX */
#define DMA_AUX_BASE          0xd00
#define DMA_C_CHAN_AUX        (DMA_AUX_BASE + 0x1)
#define DMA_C_SRC_AUX         (DMA_AUX_BASE + 0x2)
#define DMA_C_DST_AUX         (DMA_AUX_BASE + 0x4)
#define DMA_C_ATTR_AUX        (DMA_AUX_BASE + 0x6)
#define DMA_C_LEN_AUX         (DMA_AUX_BASE + 0x7)
#define DMA_C_HANDLE_AUX      (DMA_AUX_BASE + 0x8)
#define DMA_C_INTSTAT_AUX     (DMA_AUX_BASE + 0xd)
#define DMA_C_INTSTAT_CLR_AUX (DMA_AUX_BASE + 0xe)

/* DMA_C_ATTR_AUX bits */
#define ARC_DMA_SET_DONE_ATTR BIT(0) /* Set done without triggering interrupt */
#define ARC_DMA_INT_EN_ATTR   BIT(1) /* Enable interrupt on completion */
#define ARC_DMA_NP_ATTR       BIT(3) /* Enable non posted writes */

/* DMA_C_INTSTAT_AUX bits */
#define DMA_C_INTSTAT_DONE     BIT(0) /* D: Transfer complete */
#define DMA_C_INTSTAT_BUS_ERR  BIT(1) /* B: Bus error */
#define DMA_C_INTSTAT_OVERFLOW BIT(2) /* O: Channel overflow */

/* Server registers */
#define DMA_S_CTRL_AUX             (DMA_AUX_BASE + 0x10)
#define DMA_S_BASEC_AUX(ch)        (DMA_AUX_BASE + 0x83 + ((ch) * 8))
#define DMA_S_LASTC_AUX(ch)        (DMA_AUX_BASE + 0x84 + ((ch) * 8))
#define DMA_S_STATC_AUX(ch)        (DMA_AUX_BASE + 0x86 + ((ch) * 8))
/* Done bits of 32 descriptors: group d holds descriptors d * 32 to d * 32 + 31 */
#define DMA_S_DONESTATD_AUX(d)     (DMA_AUX_BASE + 0x20 + (d))
#define DMA_S_DONESTATD_CLR_AUX(d) (DMA_AUX_BASE + 0x40 + (d))

/* A handle is a descriptor index: the upper bits select the done group, the lower 5 the bit */
#define DMA_ARC_HS_GET_GROUP(handle) ((handle) >> 5)
#define DMA_ARC_HS_BITMASK(handle)   BIT((handle) & 0x1f)

#define ARC_DMA_MAX_CHANNELS    16
#define ARC_DMA_MAX_DESCRIPTORS 256

/* The registers are at a fixed place in the auxiliary address space, so there is one instance */
BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) == 1);
BUILD_ASSERT(DT_INST_PROP(0, dma_channels) <= ARC_DMA_MAX_CHANNELS);
BUILD_ASSERT(DT_INST_PROP(0, dma_descriptors) <= ARC_DMA_MAX_DESCRIPTORS);

/* Without an interrupt, a work item polls for completion */
#define ARC_DMA_HAS_IRQ       DT_INST_NODE_HAS_PROP(0, interrupts)
#define ARC_DMA_POLL_INTERVAL K_MSEC(1)

/* Attributes of every transfer */
#define ARC_DMA_ATTR                                                                               \
	(ARC_DMA_NP_ATTR | (ARC_DMA_HAS_IRQ ? ARC_DMA_INT_EN_ATTR : ARC_DMA_SET_DONE_ATTR))

LOG_MODULE_REGISTER(dma_arc, CONFIG_DMA_LOG_LEVEL);

enum arc_dma_channel_state {
	ARC_DMA_FREE = 0, /* Channel not allocated */
	ARC_DMA_IDLE,     /* Allocated but stopped */
	ARC_DMA_PREPARED, /* Configured, ready to start */
	ARC_DMA_ACTIVE,   /* Transfer in progress */
};

struct arc_dma_channel {
	enum arc_dma_channel_state state;
	struct dma_config config;
	struct dma_block_config block_config; /* Copy of first block config */
	uint32_t handle;                      /* Last block of the active transfer */
};

struct arc_dma_config {
	uint32_t channels;
	uint32_t descriptors;
	uint32_t max_block_size;
	uint32_t buffer_address_alignment;
};

struct arc_dma_data {
	struct dma_context dma_ctx; /* Must be first */
	struct arc_dma_channel *channels;
	/*
	 * Protects the channels and the client registers. All channels share one set of client
	 * registers, so selecting a channel, queueing blocks and reading back the handle must
	 * not be interleaved with another channel.
	 */
	struct k_spinlock lock;
	/* Static block array for splitting large transfers - sized by max descriptors */
	struct dma_block_config *transfer_blocks;
	struct k_work_delayable completion_work; /* Only used without an interrupt */
};

static void dma_arc_hs_config_hw(void)
{
	uint32_t reg = 0;

	reg = (0xf << 4);  /* Set LBU read transaction limit to max */
	reg |= (0x4 << 8); /* Set max burst length to 16 (max supported) */
	z_arc_v2_aux_reg_write(DMA_S_CTRL_AUX, reg); /* Apply settings above */
}

static void dma_arc_hs_init_channel_hw(uint32_t dma_ch, uint32_t base, uint32_t last)
{
	z_arc_v2_aux_reg_write(DMA_S_BASEC_AUX(dma_ch), base);
	z_arc_v2_aux_reg_write(DMA_S_LASTC_AUX(dma_ch), last);
	z_arc_v2_aux_reg_write(DMA_S_STATC_AUX(dma_ch), 0x1); /* Enable dma_ch */
}

/* Queue a block on the channel selected by DMA_C_CHAN_AUX. Writing the length starts it. */
static void dma_arc_hs_push_hw(uint32_t src, uint32_t dst, uint32_t len)
{
	z_arc_v2_aux_reg_write(DMA_C_SRC_AUX, src);
	z_arc_v2_aux_reg_write(DMA_C_DST_AUX, dst);
	z_arc_v2_aux_reg_write(DMA_C_ATTR_AUX, ARC_DMA_ATTR);
	z_arc_v2_aux_reg_write(DMA_C_LEN_AUX, len);
}

static void dma_arc_hs_clear_done_hw(uint32_t handle)
{
	z_arc_v2_aux_reg_write(DMA_S_DONESTATD_CLR_AUX(DMA_ARC_HS_GET_GROUP(handle)),
			       DMA_ARC_HS_BITMASK(handle));
}

static bool dma_arc_hs_get_done_hw(uint32_t handle)
{
	return z_arc_v2_aux_reg_read(DMA_S_DONESTATD_AUX(DMA_ARC_HS_GET_GROUP(handle))) &
	       DMA_ARC_HS_BITMASK(handle);
}

static bool dma_arc_hs_is_chained(const struct dma_config *config)
{
	return config->source_chaining_en || config->dest_chaining_en;
}

static int dma_arc_hs_config(const struct device *dev, uint32_t channel, struct dma_config *config)
{
	const struct arc_dma_config *dev_config = dev->config;
	struct arc_dma_data *data = dev->data;
	const struct dma_block_config *block;
	struct arc_dma_channel *chan;
	k_spinlock_key_t key;

	if (channel >= dev_config->channels) {
		LOG_ERR("Invalid channel %u", channel);
		return -EINVAL;
	}

	__ASSERT(config != NULL, "Invalid config pointer");

	if (config->block_count == 0) {
		LOG_ERR("block_count must be at least 1");
		return -EINVAL;
	}

	if (config->block_count > dev_config->descriptors) {
		LOG_ERR("block_count %u exceeds max descriptors %u", config->block_count,
			dev_config->descriptors);
		return -EINVAL;
	}

	if (config->channel_direction != MEMORY_TO_MEMORY) {
		LOG_ERR("Only memory-to-memory transfers supported");
		return -ENOTSUP;
	}

	if (!config->head_block) {
		LOG_ERR("head_block cannot be NULL");
		return -EINVAL;
	}

	if (dma_arc_hs_is_chained(config) && config->linked_channel >= dev_config->channels) {
		LOG_ERR("Invalid linked channel %u", config->linked_channel);
		return -EINVAL;
	}

	block = config->head_block;
	for (uint32_t i = 0; i < config->block_count && block != NULL; i++) {
		if (block->block_size == 0 || block->block_size > dev_config->max_block_size) {
			LOG_ERR("Block %u: invalid size %u", i, block->block_size);
			return -EINVAL;
		}
		block = block->next_block;
	}

	key = k_spin_lock(&data->lock);
	chan = &data->channels[channel];

	if (chan->state == ARC_DMA_ACTIVE) {
		k_spin_unlock(&data->lock, key);
		LOG_ERR("Channel %u is active", channel);
		return -EBUSY;
	}

	/* Implicit channel allocation - allocate if not already allocated */
	if (chan->state == ARC_DMA_FREE) {
		/* Update atomic bitmap for consistency with DMA framework */
		atomic_set_bit(data->dma_ctx.atomic, channel);
		LOG_DBG("Implicitly allocated channel %u", channel);
	}

	chan->config = *config;
	/* Keep a copy of the first block, the caller's may not outlive this call */
	chan->block_config = *config->head_block;
	chan->config.head_block = &chan->block_config;
	chan->state = ARC_DMA_PREPARED;

	k_spin_unlock(&data->lock, key);

	LOG_DBG("Configured channel %u", channel);
	return 0;
}

/* Queue up to count blocks on a channel and mark it active. The caller holds the lock. */
static void dma_arc_hs_submit(const struct device *dev, uint32_t channel,
			      const struct dma_block_config *block, uint32_t count)
{
	struct arc_dma_data *data = dev->data;
	struct arc_dma_channel *chan = &data->channels[channel];

	z_arc_v2_aux_reg_write(DMA_C_CHAN_AUX, channel);

	for (uint32_t i = 0; i < count && block != NULL; i++) {
		LOG_DBG("Channel %u block %u: src=0x%x, dst=0x%x, size=%u", channel, i,
			block->source_address, block->dest_address, block->block_size);
		dma_arc_hs_push_hw(block->source_address, block->dest_address, block->block_size);
		block = block->next_block;
	}

	/* Blocks complete in order, so the transfer is done when the last block is */
	chan->handle = z_arc_v2_aux_reg_read(DMA_C_HANDLE_AUX);
	chan->state = ARC_DMA_ACTIVE;

	if (!ARC_DMA_HAS_IRQ) {
		k_work_schedule(&data->completion_work, ARC_DMA_POLL_INTERVAL);
	}
}

/*
 * Check that a channel, and every channel it links to, is allocated. Links may form a cycle, so
 * visit at most as many channels as there are. The caller holds the lock.
 */
static int dma_arc_hs_check_chain(const struct device *dev, uint32_t channel)
{
	const struct arc_dma_config *dev_config = dev->config;
	struct arc_dma_data *data = dev->data;

	for (uint32_t i = 0; i < dev_config->channels; i++) {
		const struct arc_dma_channel *chan = &data->channels[channel];

		if (chan->state == ARC_DMA_FREE) {
			LOG_ERR("Channel %u not allocated", channel);
			return -EINVAL;
		}

		if (!dma_arc_hs_is_chained(&chan->config)) {
			break;
		}

		channel = chan->config.linked_channel;
	}

	return 0;
}

static int dma_arc_hs_start(const struct device *dev, uint32_t channel)
{
	const struct arc_dma_config *dev_config = dev->config;
	struct arc_dma_data *data = dev->data;
	struct arc_dma_channel *chan;
	k_spinlock_key_t key;
	int ret;

	if (channel >= dev_config->channels) {
		LOG_ERR("Invalid channel %u", channel);
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);
	chan = &data->channels[channel];

	ret = dma_arc_hs_check_chain(dev, channel);
	if (ret < 0) {
		k_spin_unlock(&data->lock, key);
		return ret;
	}

	if (chan->state == ARC_DMA_ACTIVE) {
		k_spin_unlock(&data->lock, key);
		LOG_WRN("Channel %u already active", channel);
		return 0;
	}

	dma_arc_hs_submit(dev, channel, chan->config.head_block, chan->config.block_count);
	k_spin_unlock(&data->lock, key);

	return 0;
}

static int dma_arc_hs_stop(const struct device *dev, uint32_t channel)
{
	const struct arc_dma_config *dev_config = dev->config;
	struct arc_dma_data *data = dev->data;
	struct arc_dma_channel *chan;
	k_spinlock_key_t key;
	int ret = 0;

	if (channel >= dev_config->channels) {
		LOG_ERR("Invalid channel %u", channel);
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);
	chan = &data->channels[channel];

	if (chan->state == ARC_DMA_FREE) {
		LOG_ERR("Channel %u not allocated", channel);
		ret = -EINVAL;
	} else if (chan->state == ARC_DMA_ACTIVE) {
		/*
		 * TODO: This only stops tracking the transfer. The hardware is not told to abort,
		 * so blocks that are already queued may still be written to the destination.
		 */
		chan->state = ARC_DMA_IDLE;
		dma_arc_hs_clear_done_hw(chan->handle);
	}

	k_spin_unlock(&data->lock, key);
	return ret;
}

/* Number of bytes of its first block that a linked channel transfers when it is triggered */
static uint32_t dma_arc_hs_linked_transfer_size(const struct dma_config *trigger,
						uint32_t block_size, uint32_t burst_len)
{
	/* Both source and dest chaining: full block */
	if (trigger->source_chaining_en && trigger->dest_chaining_en) {
		return block_size;
	}

	/* The block is a single burst, or no burst length was given */
	if (burst_len == 0 || block_size <= burst_len) {
		return block_size;
	}

	/* Source (minor) chaining: minor loops trigger on all but the last burst */
	if (trigger->source_chaining_en) {
		return MAX(block_size / burst_len - 1, 1) * burst_len;
	}

	/* Dest (major) chaining: one burst */
	return burst_len;
}

/* Start the channel linked to one that completed with the config trigger */
static void dma_arc_hs_trigger_linked_channel(const struct device *dev,
					      const struct dma_config *trigger)
{
	struct arc_dma_data *data = dev->data;
	uint32_t channel = trigger->linked_channel;
	struct arc_dma_channel *chan = &data->channels[channel];
	struct dma_block_config block;
	k_spinlock_key_t key;

	key = k_spin_lock(&data->lock);

	if (chan->state != ARC_DMA_PREPARED) {
		LOG_WRN("Linked channel %u not ready (state=%d)", channel, chan->state);
		k_spin_unlock(&data->lock, key);
		return;
	}

	block = *chan->config.head_block;
	block.block_size = dma_arc_hs_linked_transfer_size(trigger, block.block_size,
							   chan->config.source_burst_length);
	dma_arc_hs_submit(dev, channel, &block, 1);

	k_spin_unlock(&data->lock, key);
}

/*
 * Complete the active transfer on a channel, if handle is its last block: run the callback, then
 * start the linked channel. Returns whether the handle matched.
 */
static bool dma_arc_hs_complete(const struct device *dev, uint32_t channel, uint32_t handle)
{
	struct arc_dma_data *data = dev->data;
	struct arc_dma_channel *chan = &data->channels[channel];
	struct dma_config config;
	k_spinlock_key_t key;

	key = k_spin_lock(&data->lock);

	if (chan->state != ARC_DMA_ACTIVE || chan->handle != handle) {
		k_spin_unlock(&data->lock, key);
		return false;
	}

	chan->state = ARC_DMA_IDLE;
	if (!ARC_DMA_HAS_IRQ) {
		/* The ISR has already cleared it otherwise */
		dma_arc_hs_clear_done_hw(handle);
	}

	/* The callback may reconfigure the channel, so keep the config that completed */
	config = chan->config;

	k_spin_unlock(&data->lock, key);

	if (config.dma_callback != NULL) {
		config.dma_callback(dev, config.user_data, channel, DMA_STATUS_COMPLETE);
	}

	if (dma_arc_hs_is_chained(&config)) {
		dma_arc_hs_trigger_linked_channel(dev, &config);
	}

	return true;
}

/* Complete the transfer on a channel if it is done. Returns whether the channel was active. */
static bool dma_arc_hs_poll(const struct device *dev, uint32_t channel)
{
	struct arc_dma_data *data = dev->data;
	struct arc_dma_channel *chan = &data->channels[channel];
	k_spinlock_key_t key;
	uint32_t handle;
	bool active;
	bool done;

	key = k_spin_lock(&data->lock);
	handle = chan->handle;
	active = chan->state == ARC_DMA_ACTIVE;
	done = active && dma_arc_hs_get_done_hw(handle);
	k_spin_unlock(&data->lock, key);

	if (done) {
		(void)dma_arc_hs_complete(dev, channel, handle);
	}

	return active;
}

static int dma_arc_hs_get_status(const struct device *dev, uint32_t channel,
				 struct dma_status *stat)
{
	const struct arc_dma_config *dev_config = dev->config;
	struct arc_dma_data *data = dev->data;
	struct arc_dma_channel *chan;
	k_spinlock_key_t key;

	if (channel >= dev_config->channels || !stat) {
		return -EINVAL;
	}

	if (!ARC_DMA_HAS_IRQ) {
		(void)dma_arc_hs_poll(dev, channel);
	}

	key = k_spin_lock(&data->lock);
	chan = &data->channels[channel];

	if (chan->state == ARC_DMA_FREE) {
		k_spin_unlock(&data->lock, key);
		return -EINVAL;
	}

	stat->dir = MEMORY_TO_MEMORY;
	stat->busy = chan->state == ARC_DMA_ACTIVE;
	stat->pending_length = stat->busy ? chan->config.head_block->block_size : 0;

	k_spin_unlock(&data->lock, key);
	return 0;
}

static int dma_arc_hs_get_attribute(const struct device *dev, uint32_t type, uint32_t *value)
{
	const struct arc_dma_config *dev_config = dev->config;

	switch (type) {
	case DMA_ATTR_BUFFER_ADDRESS_ALIGNMENT:
		*value = dev_config->buffer_address_alignment;
		break;
	default:
		return -ENOTSUP;
	}

	return 0;
}

int dma_arc_hs_transfer(const struct device *dev, uint32_t channel, const void *src, void *dst,
			size_t len, k_timeout_t timeout)
{
	const struct arc_dma_config *dev_config = dev->config;
	struct arc_dma_data *data = dev->data;
	struct dma_config cfg = {0};
	struct dma_status stat;
	k_timepoint_t end_time;
	int rc;
	size_t num_blocks;
	size_t max_block_size;

	if (!device_is_ready(dev)) {
		LOG_ERR("DMA device not ready");
		return -ENODEV;
	}

	if (len == 0) {
		return 0;
	}

	/* Get alignment requirement from driver */
	uint32_t required_alignment;
	int ret = dma_get_attribute(dev, DMA_ATTR_BUFFER_ADDRESS_ALIGNMENT, &required_alignment);

	if (ret < 0) {
		LOG_ERR("Failed to get buffer address alignment: %d", ret);
		return ret;
	}

	/* Validate address alignment */
	uint32_t alignment_mask = required_alignment - 1;

	if (((uintptr_t)src & alignment_mask) || ((uintptr_t)dst & alignment_mask)) {
		LOG_ERR("src/dst not aligned to %u bytes", required_alignment);
		return -EINVAL;
	}

	if (channel >= dev_config->channels) {
		LOG_ERR("Invalid channel %u", channel);
		return -EINVAL;
	}

	/* Get maximum block size from device tree configuration */
	max_block_size = dev_config->max_block_size;

	/* Calculate number of blocks needed to split the transfer */
	num_blocks = (len + max_block_size - 1) / max_block_size;

	/* Check if we exceed the maximum number of descriptors */
	if (num_blocks > dev_config->descriptors) {
		LOG_ERR("Transfer size %zu requires %zu blocks but only %u descriptors available",
			len, num_blocks, dev_config->descriptors);
		return -EINVAL;
	}

	/* Use statically allocated transfer_blocks array (no malloc needed) */
	struct dma_block_config *blocks = data->transfer_blocks;

	/* Split the transfer into multiple blocks */
	size_t remaining = len;
	uintptr_t src_addr = (uintptr_t)src;
	uintptr_t dst_addr = (uintptr_t)dst;

	for (size_t i = 0; i < num_blocks; i++) {
		size_t block_len = (remaining > max_block_size) ? max_block_size : remaining;

		memset(&blocks[i], 0, sizeof(struct dma_block_config));
		blocks[i].source_address = src_addr;
		blocks[i].dest_address = dst_addr;
		blocks[i].block_size = block_len;
		blocks[i].next_block = (i < num_blocks - 1) ? &blocks[i + 1] : NULL;

		src_addr += block_len;
		dst_addr += block_len;
		remaining -= block_len;
	}

	if (num_blocks > 1) {
		LOG_DBG("Split %zu-byte transfer into %zu blocks of max %zu bytes", len, num_blocks,
			max_block_size);
	}

	cfg.channel_direction = MEMORY_TO_MEMORY;
	cfg.head_block = blocks;
	cfg.block_count = num_blocks;

	rc = dma_config(dev, channel, &cfg);
	if (rc < 0) {
		return rc;
	}

	rc = dma_start(dev, channel);
	if (rc < 0) {
		return rc;
	}

	end_time = sys_timepoint_calc(timeout);

	do {
		if (dma_get_status(dev, channel, &stat) == 0 && !stat.busy) {
			dma_stop(dev, channel);
			return 0;
		}

		/* Update timeout with remaining time */
		timeout = sys_timepoint_timeout(end_time);

		/* Busy wait for a short period */
		if (!K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
			k_busy_wait(100);
		}
	} while (!K_TIMEOUT_EQ(timeout, K_NO_WAIT));

	/* Timeout expired */
	dma_stop(dev, channel);
	return -ETIMEDOUT;
}

#if ARC_DMA_HAS_IRQ
static void dma_arc_hs_isr(const void *arg)
{
	const struct device *dev = arg;
	const struct arc_dma_config *config = dev->config;
	uint32_t int_status;

	while ((int_status = z_arc_v2_aux_reg_read(DMA_C_INTSTAT_AUX)) != 0) {
		z_arc_v2_aux_reg_write(DMA_C_INTSTAT_CLR_AUX, int_status);

		if ((int_status & DMA_C_INTSTAT_BUS_ERR) != 0) {
			LOG_ERR("DMA bus error");
			/* TODO: Implement error handling - abort active channels */
		}

		if ((int_status & DMA_C_INTSTAT_OVERFLOW) != 0) {
			LOG_ERR("DMA overflow");
			/* TODO: Implement overflow handling */
		}

		if ((int_status & DMA_C_INTSTAT_DONE) == 0) {
			break;
		}

		for (uint32_t group = 0; group < DIV_ROUND_UP(config->descriptors, 32); group++) {
			uint32_t done = z_arc_v2_aux_reg_read(DMA_S_DONESTATD_AUX(group));

			if (done == 0) {
				continue;
			}

			z_arc_v2_aux_reg_write(DMA_S_DONESTATD_CLR_AUX(group), done);

			for (; done != 0; done &= done - 1) {
				uint32_t handle = group * 32 + find_lsb_set(done) - 1;

				/* Only the last block of a transfer matches a channel */
				for (uint32_t ch = 0; ch < config->channels; ch++) {
					if (dma_arc_hs_complete(dev, ch, handle)) {
						break;
					}
				}
			}
		}
	}
}
#else
static void dma_arc_hs_completion_work_handler(struct k_work *work)
{
	const struct device *dev = DEVICE_DT_INST_GET(0);
	const struct arc_dma_config *config = dev->config;
	bool any_active = false;

	for (uint32_t ch = 0; ch < config->channels; ch++) {
		any_active |= dma_arc_hs_poll(dev, ch);
	}

	if (any_active) {
		k_work_schedule(k_work_delayable_from_work(work), ARC_DMA_POLL_INTERVAL);
	}
}
#endif /* ARC_DMA_HAS_IRQ */

static DEVICE_API(dma, dma_arc_hs_api) = {
	.config = dma_arc_hs_config,
	.start = dma_arc_hs_start,
	.stop = dma_arc_hs_stop,
	.suspend = NULL,
	.resume = NULL,
	.get_status = dma_arc_hs_get_status,
	.get_attribute = dma_arc_hs_get_attribute,
	.chan_filter = NULL,
	.chan_release = NULL,
};

static int dma_arc_hs_init(const struct device *dev)
{
	const struct arc_dma_config *config = dev->config;

	/* Clear all pending done bits */
	for (uint32_t group = 0; group < DIV_ROUND_UP(config->descriptors, 32); group++) {
		z_arc_v2_aux_reg_write(DMA_S_DONESTATD_CLR_AUX(group), UINT32_MAX);
	}

	/* Disable all channels before reconfiguration */
	for (uint32_t ch = 0; ch < config->channels; ch++) {
		z_arc_v2_aux_reg_write(DMA_S_STATC_AUX(ch), 0x0);
	}

	dma_arc_hs_config_hw();

	for (uint32_t ch = 0; ch < config->channels; ch++) {
		dma_arc_hs_init_channel_hw(ch, 0, config->descriptors - 1);
	}

#if ARC_DMA_HAS_IRQ
	IRQ_CONNECT(DT_INST_IRQN(0), DT_INST_IRQ(0, priority), dma_arc_hs_isr,
		    DEVICE_DT_INST_GET(0), 0);
	irq_enable(DT_INST_IRQN(0));
#else
	struct arc_dma_data *data = dev->data;

	k_work_init_delayable(&data->completion_work, dma_arc_hs_completion_work_handler);
#endif

	LOG_DBG("%u channels, %s mode", config->channels,
		ARC_DMA_HAS_IRQ ? "interrupt" : "polling");
	return 0;
}

static const struct arc_dma_config arc_dma_config = {
	.channels = DT_INST_PROP(0, dma_channels),
	.descriptors = DT_INST_PROP(0, dma_descriptors),
	.max_block_size = DT_INST_PROP(0, dma_max_block_size),
	.buffer_address_alignment = DT_INST_PROP(0, buffer_address_alignment),
};

static ATOMIC_DEFINE(arc_dma_channels_atomic, DT_INST_PROP(0, dma_channels));
static struct arc_dma_channel arc_dma_channels[DT_INST_PROP(0, dma_channels)];
static struct dma_block_config arc_dma_blocks[DT_INST_PROP(0, dma_descriptors)];
static struct arc_dma_data arc_dma_data = {
	.dma_ctx.magic = DMA_MAGIC,
	.dma_ctx.atomic = arc_dma_channels_atomic,
	.dma_ctx.dma_channels = DT_INST_PROP(0, dma_channels),
	.channels = arc_dma_channels,
	.transfer_blocks = arc_dma_blocks,
};

DEVICE_DT_INST_DEFINE(0, dma_arc_hs_init, NULL, &arc_dma_data, &arc_dma_config, POST_KERNEL,
		      CONFIG_DMA_INIT_PRIORITY, &dma_arc_hs_api);
