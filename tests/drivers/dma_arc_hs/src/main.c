/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <string.h>

#include <zephyr/arch/arc/v2/aux_regs.h>
#include <zephyr/ztest.h>

#include <irq_handler.h>

/* Point the driver at the register model below */
#undef z_arc_v2_aux_reg_read
#undef z_arc_v2_aux_reg_write
#define z_arc_v2_aux_reg_read(reg)       fake_read(reg)
#define z_arc_v2_aux_reg_write(reg, val) fake_write(reg, val)

static uint32_t fake_read(uint32_t reg);
static void fake_write(uint32_t reg, uint32_t val);

#include "../../../../drivers/dma/dma_arc_hs.c"

#define NUM_DESC  DT_INST_PROP(0, dma_descriptors)
#define MAX_BLOCK DT_INST_PROP(0, dma_max_block_size)
#define NUM_CH    DT_INST_PROP(0, dma_channels)

/* Never configured by any test */
#define FREE_CH (NUM_CH - 1)

/* Long enough for the model and the driver to finish a few transfers in a row */
#define SETTLE K_MSEC(200)

struct fake_desc {
	uint32_t channel;
	uint32_t src;
	uint32_t dst;
	uint32_t attr;
	uint32_t len;
	uint32_t handle;
};

/*
 * Register model. Writing DMA_C_LEN_AUX queues a descriptor. All queued descriptors complete when
 * the timer expires, unless the model is stalled. Handles are handed out in order and wrap around.
 */
static struct {
	struct fake_desc next;
	struct fake_desc queue[NUM_DESC];
	uint32_t queued;
	uint32_t total; /* Descriptors queued since the start of the test */
	uint32_t next_handle;
	uint32_t done[DIV_ROUND_UP(NUM_DESC, 32)];
	uint32_t intstat;
	bool stalled;
} fake;

static void fake_complete(struct k_timer *timer)
{
	ARG_UNUSED(timer);

	for (uint32_t i = 0; i < fake.queued; i++) {
		const struct fake_desc *desc = &fake.queue[i];

		memcpy((void *)desc->dst, (const void *)desc->src, desc->len);
		if (desc->attr & (ARC_DMA_SET_DONE_ATTR | ARC_DMA_INT_EN_ATTR)) {
			fake.done[desc->handle / 32] |= BIT(desc->handle % 32);
		}
		if (desc->attr & ARC_DMA_INT_EN_ATTR) {
			fake.intstat |= DMA_C_INTSTAT_DONE;
		}
	}
	fake.queued = 0;

#if ARC_DMA_HAS_IRQ
	if (fake.intstat != 0) {
		posix_sw_set_pending_IRQ(DT_INST_IRQN(0));
	}
#endif
}
static K_TIMER_DEFINE(fake_timer, fake_complete, NULL);

static uint32_t fake_read(uint32_t reg)
{
	if (IN_RANGE(reg, DMA_S_DONESTATD_AUX(0), DMA_S_DONESTATD_AUX(ARRAY_SIZE(fake.done) - 1))) {
		return fake.done[reg - DMA_S_DONESTATD_AUX(0)];
	}

	switch (reg) {
	case DMA_C_HANDLE_AUX:
		return fake.next.handle;
	case DMA_C_INTSTAT_AUX:
		return fake.intstat;
	default:
		zassert_unreachable("read of register 0x%x", reg);
		return 0;
	}
}

static void fake_write(uint32_t reg, uint32_t val)
{
	if (IN_RANGE(reg, DMA_S_DONESTATD_CLR_AUX(0),
		     DMA_S_DONESTATD_CLR_AUX(ARRAY_SIZE(fake.done) - 1))) {
		fake.done[reg - DMA_S_DONESTATD_CLR_AUX(0)] &= ~val;
		return;
	}

	switch (reg) {
	case DMA_C_CHAN_AUX:
		fake.next.channel = val;
		break;
	case DMA_C_SRC_AUX:
		fake.next.src = val;
		break;
	case DMA_C_DST_AUX:
		fake.next.dst = val;
		break;
	case DMA_C_ATTR_AUX:
		fake.next.attr = val;
		break;
	case DMA_C_LEN_AUX:
		zassert_true(IN_RANGE(val, 1, MAX_BLOCK), "bad descriptor length %u", val);
		zassert_true(fake.queued < NUM_DESC, "too many descriptors");
		fake.next.len = val;
		fake.next.handle = fake.next_handle;
		fake.next_handle = (fake.next_handle + 1) % NUM_DESC;
		fake.queue[fake.queued++] = fake.next;
		fake.total++;
		if (!fake.stalled) {
			k_timer_start(&fake_timer, K_MSEC(1), K_NO_WAIT);
		}
		break;
	case DMA_C_INTSTAT_CLR_AUX:
		fake.intstat &= ~val;
		break;
	default:
		/* Server setup, which the model does not need */
		break;
	}
}

static const struct device *const dma = DEVICE_DT_INST_GET(0);

static uint8_t src[NUM_DESC * MAX_BLOCK] __aligned(4);
static uint8_t dst[NUM_DESC * MAX_BLOCK] __aligned(4);

static uint32_t callbacks[NUM_CH];

static void count_callback(const struct device *dev, void *user_data, uint32_t channel, int status)
{
	zassert_equal(dev, dma);
	zassert_equal(status, DMA_STATUS_COMPLETE);
	callbacks[channel]++;
}

static struct dma_block_config make_block(uint32_t offset, uint32_t size)
{
	return (struct dma_block_config){
		.source_address = (uint32_t)&src[offset],
		.dest_address = (uint32_t)&dst[offset],
		.block_size = size,
	};
}

static struct dma_config make_config(struct dma_block_config *head, uint32_t count)
{
	return (struct dma_config){
		.channel_direction = MEMORY_TO_MEMORY,
		.block_count = count,
		.head_block = head,
		.dma_callback = count_callback,
	};
}

/* Check that exactly the bytes [offset, offset + size) were copied */
static void check_copied(uint32_t offset, uint32_t size)
{
	for (uint32_t i = 0; i < sizeof(dst); i++) {
		uint8_t expected = i >= offset && i < offset + size ? src[i] : 0;

		zassert_equal(dst[i], expected, "byte %u is 0x%x, not 0x%x", i, dst[i], expected);
	}
}

static bool is_busy(uint32_t channel)
{
	struct dma_status stat;

	zassert_ok(dma_get_status(dma, channel, &stat));
	return stat.busy;
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	k_timer_stop(&fake_timer);
	for (uint32_t ch = 0; ch < FREE_CH; ch++) {
		(void)dma_stop(dma, ch);
	}

	/* Keep next_handle, so that the tests cover different handles */
	fake.queued = 0;
	fake.total = 0;
	fake.intstat = 0;
	fake.stalled = false;
	memset(fake.done, 0, sizeof(fake.done));

	for (uint32_t i = 0; i < sizeof(src); i++) {
		src[i] = (i % 251) + 1;
	}
	memset(dst, 0, sizeof(dst));
	memset(callbacks, 0, sizeof(callbacks));
}

/** Transfers are split into blocks that the hardware supports */
ZTEST(dma_arc_hs, test_transfer)
{
	static const uint32_t sizes[] = {
		4, MAX_BLOCK - 4, MAX_BLOCK, MAX_BLOCK + 4, 3 * MAX_BLOCK, NUM_DESC * MAX_BLOCK};

	ARRAY_FOR_EACH(sizes, i) {
		fake.total = 0;
		memset(dst, 0, sizeof(dst));
		zassert_ok(dma_arc_hs_transfer(dma, 0, src, dst, sizes[i], K_MSEC(500)));
		zassert_equal(fake.total, DIV_ROUND_UP(sizes[i], MAX_BLOCK));
		check_copied(0, sizes[i]);
	}
}

/** Handles wrap around, so go through all of them a few times */
ZTEST(dma_arc_hs, test_transfer_repeated)
{
	for (uint32_t i = 0; i < 3 * NUM_DESC; i++) {
		memset(dst, 0, sizeof(dst));
		zassert_ok(dma_arc_hs_transfer(dma, 0, src, dst, 64, K_MSEC(500)));
		check_copied(0, 64);
	}
}

/** Invalid transfers are rejected before anything is queued */
ZTEST(dma_arc_hs, test_transfer_invalid)
{
	zassert_ok(dma_arc_hs_transfer(dma, 0, src, dst, 0, K_MSEC(500)));
	zassert_equal(dma_arc_hs_transfer(dma, 0, src + 1, dst, 4, K_MSEC(500)), -EINVAL);
	zassert_equal(dma_arc_hs_transfer(dma, 0, src, dst + 2, 4, K_MSEC(500)), -EINVAL);
	zassert_equal(dma_arc_hs_transfer(dma, NUM_CH, src, dst, 4, K_MSEC(500)), -EINVAL);
	zassert_equal(dma_arc_hs_transfer(dma, 0, src, dst, sizeof(src) + 4, K_MSEC(500)), -EINVAL);
	zassert_equal(fake.total, 0);
}

/** A transfer that never completes times out, and the channel can be used again */
ZTEST(dma_arc_hs, test_transfer_timeout)
{
	fake.stalled = true;
	zassert_equal(dma_arc_hs_transfer(dma, 0, src, dst, 64, K_MSEC(50)), -ETIMEDOUT);
	zassert_false(is_busy(0));

	fake.queued = 0;
	fake.stalled = false;
	zassert_ok(dma_arc_hs_transfer(dma, 0, src, dst, 64, K_MSEC(500)));
	check_copied(0, 64);
}

/** A list of blocks completes once, after the last block */
ZTEST(dma_arc_hs, test_scatter_gather)
{
	struct dma_block_config blocks[3] = {
		make_block(0, 64),
		make_block(64, MAX_BLOCK + 64),
		make_block(MAX_BLOCK + 128, 32),
	};
	struct dma_config cfg = make_config(blocks, ARRAY_SIZE(blocks));

	blocks[0].next_block = &blocks[1];
	blocks[1].next_block = &blocks[2];

	zassert_ok(dma_config(dma, 0, &cfg));
	zassert_ok(dma_start(dma, 0));
	zassert_true(is_busy(0));
	k_sleep(SETTLE);

	zassert_false(is_busy(0));
	zassert_equal(fake.total, 4);
	zassert_equal(callbacks[0], 1);
	check_copied(0, MAX_BLOCK + 160);
}

/** Invalid configs are rejected */
ZTEST(dma_arc_hs, test_config_invalid)
{
	struct dma_block_config block = make_block(0, 64);
	struct dma_config cfg = make_config(&block, 1);

	zassert_equal(dma_config(dma, NUM_CH, &cfg), -EINVAL);

	cfg.block_count = 0;
	zassert_equal(dma_config(dma, 0, &cfg), -EINVAL);
	cfg.block_count = 1;

	cfg.head_block = NULL;
	zassert_equal(dma_config(dma, 0, &cfg), -EINVAL);
	cfg.head_block = &block;

	cfg.channel_direction = MEMORY_TO_PERIPHERAL;
	zassert_equal(dma_config(dma, 0, &cfg), -ENOTSUP);
	cfg.channel_direction = MEMORY_TO_MEMORY;

	block.block_size = 0;
	zassert_equal(dma_config(dma, 0, &cfg), -EINVAL);
	block.block_size = sizeof(src) + 1;
	zassert_equal(dma_config(dma, 0, &cfg), -EINVAL);
	block.block_size = 64;

	/* Only checked if the channel is linked */
	cfg.linked_channel = NUM_CH;
	zassert_ok(dma_config(dma, 0, &cfg));
	cfg.source_chaining_en = 1;
	zassert_equal(dma_config(dma, 0, &cfg), -EINVAL);
}

/** An active channel cannot be reconfigured, and starting it again does nothing */
ZTEST(dma_arc_hs, test_active_channel)
{
	struct dma_block_config block = make_block(0, 64);
	struct dma_config cfg = make_config(&block, 1);

	zassert_ok(dma_config(dma, 0, &cfg));
	zassert_ok(dma_start(dma, 0));
	zassert_equal(dma_config(dma, 0, &cfg), -EBUSY);
	zassert_equal(dma_arc_hs_transfer(dma, 0, src, dst, 64, K_MSEC(500)), -EBUSY);
	zassert_ok(dma_start(dma, 0));
	k_sleep(SETTLE);

	zassert_equal(fake.total, 1);
	zassert_equal(callbacks[0], 1);
	zassert_ok(dma_config(dma, 0, &cfg));
}

/** A channel, and any channel it links to, must be configured before it is started */
ZTEST(dma_arc_hs, test_start_unconfigured)
{
	struct dma_block_config block = make_block(0, 64);
	struct dma_config cfg = make_config(&block, 1);
	struct dma_status stat;

	zassert_equal(dma_start(dma, FREE_CH), -EINVAL);
	zassert_equal(dma_stop(dma, FREE_CH), -EINVAL);
	zassert_equal(dma_get_status(dma, FREE_CH, &stat), -EINVAL);

	cfg.source_chaining_en = 1;
	cfg.linked_channel = FREE_CH;
	zassert_ok(dma_config(dma, 0, &cfg));
	zassert_equal(dma_start(dma, 0), -EINVAL);
	zassert_equal(fake.total, 0);
}

/** A stopped transfer does not run its callback, even if the hardware still completes it */
ZTEST(dma_arc_hs, test_stop)
{
	struct dma_block_config block = make_block(0, 64);
	struct dma_config cfg = make_config(&block, 1);

	/* Stopping before the start keeps the config */
	zassert_ok(dma_config(dma, 0, &cfg));
	zassert_ok(dma_stop(dma, 0));

	zassert_ok(dma_start(dma, 0));
	zassert_ok(dma_stop(dma, 0));
	zassert_ok(dma_stop(dma, 0));
	zassert_false(is_busy(0));
	k_sleep(SETTLE);
	zassert_equal(callbacks[0], 0);
}

/** The kind of link and the burst length set how much a linked channel transfers */
ZTEST(dma_arc_hs, test_linked_size)
{
	static const struct {
		bool source;
		bool dest;
		uint32_t size;
		uint32_t burst;
		uint32_t expected;
	} cases[] = {
		{true, true, 48, 16, 48},                            /* Everything */
		{true, false, 48, 16, 32},                           /* All but the last burst */
		{false, true, 48, 16, 16},                           /* One burst */
		{true, false, 24, 16, 16},                           /* At least one burst */
		{true, false, 16, 16, 16},                           /* A single burst */
		{true, false, 8, 16, 8},                             /* Shorter than a burst */
		{false, true, 8, 16, 8},   {true, false, 48, 0, 48}, /* No burst length */
		{false, true, 48, 0, 48},
	};

	ARRAY_FOR_EACH(cases, i) {
		struct dma_block_config block = make_block(512, cases[i].size);
		struct dma_config cfg = make_config(&block, 1);

		memset(dst, 0, sizeof(dst));
		memset(callbacks, 0, sizeof(callbacks));

		cfg.source_burst_length = cases[i].burst;
		zassert_ok(dma_config(dma, 1, &cfg));

		/* Copies onto itself, to leave only the linked transfer in dst */
		block.source_address = block.dest_address;
		cfg.source_chaining_en = cases[i].source;
		cfg.dest_chaining_en = cases[i].dest;
		cfg.linked_channel = 1;
		zassert_ok(dma_config(dma, 0, &cfg));

		zassert_ok(dma_start(dma, 0));
		k_sleep(SETTLE);

		zassert_equal(callbacks[0], 1, "case %zu", i);
		zassert_equal(callbacks[1], 1, "case %zu", i);
		check_copied(512, cases[i].expected);
	}
}

/** Channels that link to each other run once each */
ZTEST(dma_arc_hs, test_link_cycle)
{
	struct dma_block_config block = make_block(0, 64);
	struct dma_config cfg = make_config(&block, 1);

	cfg.source_chaining_en = 1;
	cfg.dest_chaining_en = 1;
	cfg.linked_channel = 1;
	zassert_ok(dma_config(dma, 0, &cfg));
	cfg.linked_channel = 0;
	zassert_ok(dma_config(dma, 1, &cfg));

	zassert_ok(dma_start(dma, 0));
	k_sleep(SETTLE);
	zassert_equal(callbacks[0], 1);
	zassert_equal(callbacks[1], 1);
}

static void restart_callback(const struct device *dev, void *user_data, uint32_t channel,
			     int status)
{
	struct dma_block_config block = make_block(64, 64);
	struct dma_config cfg = make_config(&block, 1);

	count_callback(dev, user_data, channel, status);
	zassert_ok(dma_config(dev, channel, &cfg));
	zassert_ok(dma_start(dev, channel));
}

/** A callback can reuse its channel, and the link of the completed transfer is still followed */
ZTEST(dma_arc_hs, test_restart_from_callback)
{
	struct dma_block_config block = make_block(128, 64);
	struct dma_config cfg = make_config(&block, 1);

	zassert_ok(dma_config(dma, 1, &cfg));

	block = make_block(0, 64);
	cfg.dma_callback = restart_callback;
	cfg.source_chaining_en = 1;
	cfg.dest_chaining_en = 1;
	cfg.linked_channel = 1;
	zassert_ok(dma_config(dma, 0, &cfg));

	zassert_ok(dma_start(dma, 0));
	k_sleep(SETTLE);
	zassert_equal(callbacks[0], 2);
	zassert_equal(callbacks[1], 1);
	check_copied(0, 192);
}

ZTEST_SUITE(dma_arc_hs, NULL, NULL, before, NULL, NULL);
