/*
 * Copyright (c) 2025 Tenstorrent AI ULC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_DMA_DMA_ARC_HS_H_
#define ZEPHYR_INCLUDE_DRIVERS_DMA_DMA_ARC_HS_H_

#include <zephyr/drivers/dma.h>

/**
 * @brief Blocking memory-to-memory transfer using ARC HS DMA
 *
 * The transfer is split up as needed to fit the maximum block size of the hardware.
 *
 * After a timeout, the hardware may still write to @p dst.
 *
 * @param dev     DMA device (from DEVICE_DT_GET)
 * @param channel DMA channel (0 to N-1)
 * @param src     Source address (4-byte aligned)
 * @param dst     Destination address (4-byte aligned)
 * @param len     Transfer length in bytes
 * @param timeout Timeout for the transfer
 *
 * @retval 0 on success
 * @retval -EBUSY if another transfer is active on the channel
 * @retval -EINVAL if the channel, alignment or length is invalid
 * @retval -ENODEV if the device is not ready
 * @retval -ETIMEDOUT if the transfer did not complete in time
 */
int dma_arc_hs_transfer(const struct device *dev, uint32_t channel, const void *src, void *dst,
			size_t len, k_timeout_t timeout);

#endif /* ZEPHYR_INCLUDE_DRIVERS_DMA_DMA_ARC_HS_H_ */
