/* Copyright (C) Alif Semiconductor - All Rights Reserved.
 * Use, distribution and modification of this code is permitted under the
 * terms stated in the Alif Semiconductor Software License Agreement
 *
 * You should have received a copy of the Alif Semiconductor Software
 * License Agreement with this file. If not, please write to:
 * contact@alifsemi.com, or visit: https://alifsemi.com/license
 *
 */

#include <zephyr/kernel.h>
#include <zephyr/drivers/i2s.h>
#include <zephyr/sys/printk.h>
#include <errno.h>

#if DT_NODE_EXISTS(DT_NODELABEL(i2s_rxtx))
#define I2S_RX_NODE DT_NODELABEL(i2s_rxtx)
#define I2S_TX_NODE I2S_RX_NODE
#elif DT_NODE_EXISTS(DT_NODELABEL(i2s2))
#define I2S_RX_NODE DT_NODELABEL(i2s2)
#define I2S_TX_NODE I2S_RX_NODE
#elif DT_NODE_EXISTS(DT_NODELABEL(i2s3))
#define I2S_RX_NODE DT_NODELABEL(i2s3)
#define I2S_TX_NODE I2S_RX_NODE
#else
#define I2S_RX_NODE DT_NODELABEL(i2s_rx)
#define I2S_TX_NODE DT_NODELABEL(i2s_tx)
#endif

#define SAMPLE_FREQUENCY    44100
#define SAMPLE_BIT_WIDTH    16
#define BYTES_PER_SAMPLE    sizeof(int16_t)
#define NUMBER_OF_CHANNELS  16
#define BLOCK_DURATION_MS   10
#define SAMPLES_PER_BLOCK   ((SAMPLE_FREQUENCY / (1000 / BLOCK_DURATION_MS)) * \
			      NUMBER_OF_CHANNELS)

/* Same rate and word size as the standard I2S duplex sample.
 * 16 slots still make each block 14112 bytes.
 */
#define INITIAL_BLOCKS      2
#define TIMEOUT             1000
#define RX_DEBUG_SAMPLES    NUMBER_OF_CHANNELS
#define LOOP_COUNT          100

#define BLOCK_SIZE  (BYTES_PER_SAMPLE * SAMPLES_PER_BLOCK)
#define BLOCK_COUNT (INITIAL_BLOCKS + 4)

K_MEM_SLAB_DEFINE_STATIC(mem_slab, BLOCK_SIZE, BLOCK_COUNT, 4);

static int16_t slot_sample(uint32_t index)
{
	return (int16_t)((index % NUMBER_OF_CHANNELS) + 1);
}

/* Filled while the stream runs. Printed after the stream stops so the
 * UART cannot empty the transmit queue.
 */
struct rx_block_log {
	int16_t rx[RX_DEBUG_SAMPLES];
	int32_t mismatch_sample;
	int16_t mismatch_expected;
	int16_t mismatch_got;
	uint32_t dump_count;
};

static struct rx_block_log rx_log[LOOP_COUNT];

static void fill_tx_block(void *mem_block, uint32_t number_of_samples)
{
	int16_t *samples = mem_block;

	for (uint32_t i = 0; i < number_of_samples; ++i) {
		samples[i] = slot_sample(i);
	}
}

static bool inspect_rx_block(void *mem_block, uint32_t number_of_samples,
			     uint32_t block_index)
{
	int16_t *samples = mem_block;
	uint32_t dump_count = number_of_samples < RX_DEBUG_SAMPLES ?
			      number_of_samples : RX_DEBUG_SAMPLES;

	int32_t mismatch_sample = -1;
	int16_t mismatch_expected = 0;
	int16_t mismatch_got = 0;

	for (uint32_t i = 0; i < number_of_samples; ++i) {
		int16_t expected = slot_sample(i);

		if (samples[i] != expected) {
			mismatch_sample = (int32_t)i;
			mismatch_expected = expected;
			mismatch_got = samples[i];
			break;
		}
	}

	rx_log[block_index].dump_count = dump_count;
	rx_log[block_index].mismatch_sample = mismatch_sample;
	rx_log[block_index].mismatch_expected = mismatch_expected;
	rx_log[block_index].mismatch_got = mismatch_got;
	for (uint32_t i = 0; i < dump_count; ++i) {
		rx_log[block_index].rx[i] = samples[i];
	}

	return mismatch_sample < 0;
}

static void print_rx_log(uint32_t block_count)
{
	for (uint32_t block_index = 0; block_index < block_count; ++block_index) {
		const struct rx_block_log *entry = &rx_log[block_index];

		printk("RX block %u\n", block_index);
		printk("TX:");
		for (uint32_t i = 0; i < entry->dump_count; ++i) {
			printk(" %d", slot_sample(i));
		}
		printk("\n");

		printk("RX:");
		for (uint32_t i = 0; i < entry->dump_count; ++i) {
			printk(" %d", entry->rx[i]);
		}
		printk("\n");

		if (entry->mismatch_sample >= 0) {
			printk("Verification: FAIL at sample %ld expected=%d got=%d\n",
			       (long)entry->mismatch_sample,
			       (int)entry->mismatch_expected,
			       (int)entry->mismatch_got);
		} else {
			printk("Verification: PASS\n");
		}
	}
}

static bool configure_streams(const struct device *i2s_dev_rx,
			      const struct device *i2s_dev_tx,
			      const struct i2s_config *config)
{
	int ret;

	if (i2s_dev_rx == i2s_dev_tx) {
		ret = i2s_configure(i2s_dev_rx, I2S_DIR_BOTH, config);
		if (ret == 0) {
			return true;
		}

		if (ret != -ENOSYS) {
			printk("Failed to configure streams: %d\n", ret);
			return false;
		}
	}

	ret = i2s_configure(i2s_dev_rx, I2S_DIR_RX, config);
	if (ret < 0) {
		printk("Failed to configure RX stream: %d\n", ret);
		return false;
	}

	ret = i2s_configure(i2s_dev_tx, I2S_DIR_TX, config);
	if (ret < 0) {
		printk("Failed to configure TX stream: %d\n", ret);
		return false;
	}

	return true;
}

static bool queue_tx_block(const struct device *i2s_dev_tx)
{
	void *mem_block;
	int ret;

	ret = k_mem_slab_alloc(&mem_slab, &mem_block, K_FOREVER);
	if (ret < 0) {
		printk("Failed to allocate TX block: %d\n", ret);
		return false;
	}

	fill_tx_block(mem_block, SAMPLES_PER_BLOCK);

	ret = i2s_write(i2s_dev_tx, mem_block, BLOCK_SIZE);
	if (ret < 0) {
		printk("Failed to write TX block: %d\n", ret);
		k_mem_slab_free(&mem_slab, mem_block);
		return false;
	}

	return true;
}

static bool prepare_tx_queue(const struct device *i2s_dev_tx)
{
	for (uint32_t i = 0; i < INITIAL_BLOCKS; ++i) {
		if (!queue_tx_block(i2s_dev_tx)) {
			printk("Failed to queue TX block %u\n", i);
			return false;
		}
	}

	return true;
}

static bool trigger_command(const struct device *i2s_dev_rx,
			    const struct device *i2s_dev_tx,
			    enum i2s_trigger_cmd cmd)
{
	int ret;

	if (i2s_dev_rx == i2s_dev_tx) {
		ret = i2s_trigger(i2s_dev_rx, I2S_DIR_BOTH, cmd);
		if (ret == 0) {
			return true;
		}

		if (ret != -ENOSYS) {
			printk("Failed to trigger command %d: %d\n", cmd, ret);
			return false;
		}
	}

	ret = i2s_trigger(i2s_dev_rx, I2S_DIR_RX, cmd);
	if (ret < 0) {
		printk("Failed to trigger command %d on RX: %d\n", cmd, ret);
		return false;
	}

	ret = i2s_trigger(i2s_dev_tx, I2S_DIR_TX, cmd);
	if (ret < 0) {
		printk("Failed to trigger command %d on TX: %d\n", cmd, ret);
		return false;
	}

	return true;
}

int main(void)
{
	const struct device *const i2s_dev_rx = DEVICE_DT_GET(I2S_RX_NODE);
	const struct device *const i2s_dev_tx = DEVICE_DT_GET(I2S_TX_NODE);
	struct i2s_config config;

	printk("I2S TDM sample\n");

	if (!device_is_ready(i2s_dev_rx)) {
		printk("%s is not ready\n", i2s_dev_rx->name);
		return 0;
	}

	if (i2s_dev_rx != i2s_dev_tx && !device_is_ready(i2s_dev_tx)) {
		printk("%s is not ready\n", i2s_dev_tx->name);
		return 0;
	}

	config.word_size = SAMPLE_BIT_WIDTH;
	config.channels = NUMBER_OF_CHANNELS;
	config.format = I2S_FMT_DATA_FORMAT_PCM_SHORT;
	config.options = I2S_OPT_BIT_CLK_MASTER | I2S_OPT_FRAME_CLK_MASTER;
	config.frame_clk_freq = SAMPLE_FREQUENCY;
	config.mem_slab = &mem_slab;
	config.block_size = BLOCK_SIZE;
	config.timeout = TIMEOUT;

	if (!configure_streams(i2s_dev_rx, i2s_dev_tx, &config)) {
		return 0;
	}

	if (!prepare_tx_queue(i2s_dev_tx)) {
		return 0;
	}

	/* Print before the stream starts so console UART traffic cannot
	 * starve the initial queued TX blocks before the first refill.
	 */
	printk("Sample setup: channels=%u block_size=%u bytes, "
	       "samples_per_block=%u, sample_frequency=%u Hz\n",
	       (uint32_t)NUMBER_OF_CHANNELS, (uint32_t)BLOCK_SIZE,
	       (uint32_t)SAMPLES_PER_BLOCK, (uint32_t)SAMPLE_FREQUENCY);

	if (!trigger_command(i2s_dev_rx, i2s_dev_tx, I2S_TRIGGER_START)) {
		return 0;
	}

	uint32_t blocks_done = 0;

	for (uint32_t block_index = 0; block_index < LOOP_COUNT; ++block_index) {
		void *mem_block;
		size_t block_size = BLOCK_SIZE;
		uint32_t samples_received;
		int ret;

		ret = i2s_read(i2s_dev_rx, &mem_block, &block_size);
		if (ret < 0) {
			printk("Failed to read data: %d\n", ret);
			break;
		}

		samples_received = (uint32_t)(block_size / BYTES_PER_SAMPLE);

		if (!queue_tx_block(i2s_dev_tx)) {
			k_mem_slab_free(&mem_slab, mem_block);
			break;
		}

		if (!inspect_rx_block(mem_block, samples_received, block_index)) {
			blocks_done = block_index + 1U;
			k_mem_slab_free(&mem_slab, mem_block);
			break;
		}
		blocks_done = block_index + 1U;
		k_mem_slab_free(&mem_slab, mem_block);
	}

	(void)trigger_command(i2s_dev_rx, i2s_dev_tx, I2S_TRIGGER_DROP);
	printk("Captured %u blocks\n", blocks_done);
	print_rx_log(blocks_done);

	return 0;
}
