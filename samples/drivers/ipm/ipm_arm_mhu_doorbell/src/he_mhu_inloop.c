/* Copyright (C) Alif Semiconductor - All Rights Reserved.
 * M55-HE in-loop responder for Linux pthread_m55_he_mhu0/1_inloop.
 *
 * Pair with the A32 app:
 *   MAGIC_A32 0xA32F055E
 *   MAGIC_HE  0xF055EA32
 *   XOR key  (iter + 0x42)
 *   Doorbell carries the SRAM address.
 *
 * MHU0 (default):
 *   Request:  0x027ddc00 and 0x027dde00
 *   response: 0x027ddd00 and 0x027ddf00
 *   Linux TX 0x1B040000 / txdb2    RX 0x1B050000 / rxdb2
 *   HE RX    0x40000000 apsshemhu0r
 *   HE TX    0x40010000 apsshemhu0s
 *
 * MHU1 (CONFIG_USE_MHU1=y):
 *   Request  0x027DDE00  Response 0x027DDF00
 *   Linux TX 0x1B060000 / txdb3    RX 0x1B070000 / rxdb3
 *   HE RX    0x40020000 apsshemhu1r
 *   HE TX    0x40030000 apsshemhu1s
 *
 * Console UART4
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/drivers/ipm.h>
#include <stdint.h>
#include <string.h>

#if defined(__DCACHE_PRESENT) && (__DCACHE_PRESENT == 1U)
#define CACHE_INVALIDATE(addr, size) \
	SCB_InvalidateDCache_by_Addr((void *)(addr), (int32_t)(size))
#define CACHE_CLEAN(addr, size) \
	SCB_CleanDCache_by_Addr((void *)(addr), (int32_t)(size))
#else
#define CACHE_INVALIDATE(addr, size) do { __DSB(); } while (0)
#define CACHE_CLEAN(addr, size)      do { __DSB(); } while (0)
#endif

/* Linux: SHARED_MEM_BASE + offsets 0x0000 / 0x0100 */
#if IS_ENABLED(CONFIG_USE_MHU1)
#define MHU_NAME             "MHU1"
#define SHARED_MEM_BASE      0x027DDE00U
#define MHU_RX_ALIAS         apsshemhu1r
#define MHU_TX_ALIAS         apsshemhu1s
#define A32_RUN_CMD          "./pthread_m55_he_mhu1_inloop"
#else
#define MHU_NAME             "MHU0"
#define SHARED_MEM_BASE      0x027DDC00U
#define MHU_RX_ALIAS         apsshemhu0r
#define MHU_TX_ALIAS         apsshemhu0s
#define A32_RUN_CMD          "./pthread_m55_he_mhu0_inloop"
#define MHU0_REQ1_ADDR       0x027DDE00U
#define MHU0_RSP1_ADDR       0x027DDF00U
#endif
#define A32_TO_HE_ADDR       (SHARED_MEM_BASE + 0x0000U)
#define HE_TO_A32_ADDR       (SHARED_MEM_BASE + 0x0100U)
#define MAGIC_A32            0xA32F055EU
#define MAGIC_HE             0xF055EA32U
#define MAX_PAYLOAD          240U
/* DT_ALIAS() token-pastes; expand the alias macros first. */
#define HE_DT_ALIAS(alias)   DT_ALIAS(alias)

#define INLOOP_ITERATIONS    10U
#define TX_TIMEOUT_MS        1000
#define RX_TIMEOUT_MS        5000
#define WAIT_FOREVER         (-1)

struct shared_msg {
	uint32_t magic;
	uint32_t msg_id;
	uint32_t data_len;
	uint8_t  data[MAX_PAYLOAD];
	uint32_t checksum;
};

static uint32_t shared_msg_checksum(const uint8_t *buf, uint32_t len)
{
	uint32_t sum = 0;
	uint32_t i;

	for (i = 0; i < len; i++) {
		sum += buf[i];
	}
	return sum;
}

const struct device *mhu_rx_dev;
const struct device *mhu_tx_dev;

static volatile bool doorbell_tx_done;
#define DB_Q_LEN 4U
static volatile uint32_t db_q[DB_Q_LEN];
static volatile uint32_t db_head;
static volatile uint32_t db_tail;
static K_SEM_DEFINE(db_rx_sem, 0, DB_Q_LEN);
static K_SEM_DEFINE(db_tx_sem, 0, 1);

static void mhu_rx_callback(const struct device *dev, void *user_data,
			    uint32_t id, volatile void *data)
{
	uint32_t addr = *((uint32_t *)data);
	uint32_t tail = db_tail;

	ARG_UNUSED(dev);
	ARG_UNUSED(user_data);
	ARG_UNUSED(id);

	if ((tail - db_head) < DB_Q_LEN) {
		db_q[tail % DB_Q_LEN] = addr;
		__DSB();
		db_tail = tail + 1U;
		k_sem_give(&db_rx_sem);
	} else {
		printk("ERROR: doorbell queue full, drop 0x%08x\n", addr);
	}
}

static void mhu_tx_callback(const struct device *dev, void *user_data,
			    uint32_t id, volatile void *data)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(user_data);
	ARG_UNUSED(id);
	ARG_UNUSED(data);

	doorbell_tx_done = true;
	k_sem_give(&db_tx_sem);
}

static void drain_doorbell_queue(void)
{
	while (k_sem_take(&db_rx_sem, K_NO_WAIT) == 0) {
	}
	db_head = db_tail;
	__DSB();
}

static bool wait_for_a32_doorbell(uint32_t *addr_out, int timeout_ms)
{
	k_timeout_t timeout = (timeout_ms < 0) ? K_FOREVER : K_MSEC(timeout_ms);

	if (k_sem_take(&db_rx_sem, timeout) != 0) {
		printk("ERROR: missing or delayed request (%d ms)\n",
		       timeout_ms);
		return false;
	}

	__DSB();
	*addr_out = db_q[db_head % DB_Q_LEN];
	db_head++;
	return true;
}

static bool send_response_doorbell(uint32_t resp_addr)
{
	int send_ret;

	k_sem_reset(&db_tx_sem);
	doorbell_tx_done = false;
	send_ret = ipm_send(mhu_tx_dev, 0, 0, &resp_addr, sizeof(resp_addr));
	if (send_ret != 0) {
		printk("ERROR: ipm_send failed: %d\n", send_ret);
		return false;
	}

	if (k_sem_take(&db_tx_sem, K_MSEC(TX_TIMEOUT_MS)) != 0) {
		printk("ERROR: HE TX timeout (%d ms) waiting for A32 to clear %s RX\n",
		       TX_TIMEOUT_MS, MHU_NAME);
		return false;
	}

	return true;
}

static bool request_addr_ok(uint32_t db_addr, uint32_t *resp_addr)
{
#if IS_ENABLED(CONFIG_USE_MHU1)
	if (db_addr != A32_TO_HE_ADDR) {
		printk("ERROR: bad doorbell 0x%08x (want 0x%08x)\n",
		       db_addr, A32_TO_HE_ADDR);
		return false;
	}
	*resp_addr = HE_TO_A32_ADDR;
	return true;
#else
	if (db_addr == A32_TO_HE_ADDR) {
		*resp_addr = HE_TO_A32_ADDR;
		return true;
	}
	if (db_addr == MHU0_REQ1_ADDR) {
		*resp_addr = MHU0_RSP1_ADDR;
		return true;
	}
	printk("ERROR: bad doorbell 0x%08x (want 0x%08x or 0x%08x)\n",
	       db_addr, A32_TO_HE_ADDR, MHU0_REQ1_ADDR);
	return false;
#endif
}

static bool handle_request(uint32_t db_addr, unsigned int iter)
{
	volatile struct shared_msg *incoming;
	volatile struct shared_msg *tx_msg;
	uint32_t resp_addr;
	uint32_t rx_len;
	uint32_t req_cksum;
	uint8_t xor_key;
	uint32_t j;

	if (!request_addr_ok(db_addr, &resp_addr)) {
		return false;
	}

	tx_msg = (volatile struct shared_msg *)resp_addr;

	CACHE_INVALIDATE(db_addr, sizeof(struct shared_msg));
	__DSB();
	incoming = (volatile struct shared_msg *)db_addr;

	if (incoming->magic != MAGIC_A32) {
		printk("ERROR: invalid request magic 0x%08x\n", incoming->magic);
		return false;
	}

	if (incoming->msg_id < iter) {
		printk("ERROR: duplicate message ID %u (want %u)\n",
		       incoming->msg_id, iter);
		return false;
	}
	if (incoming->msg_id > iter) {
		printk("ERROR: out-of-order message ID %u (want %u)\n",
		       incoming->msg_id, iter);
		return false;
	}

	if (incoming->data_len == 0U || incoming->data_len > MAX_PAYLOAD) {
		printk("ERROR: invalid payload length %u\n", incoming->data_len);
		return false;
	}

	rx_len = incoming->data_len;
	req_cksum = shared_msg_checksum((const uint8_t *)incoming->data, rx_len);
	if (req_cksum != incoming->checksum) {
		printk("ERROR: invalid request checksum calc 0x%x vs 0x%x\n",
		       req_cksum, incoming->checksum);
		return false;
	}

	CACHE_INVALIDATE(resp_addr, sizeof(struct shared_msg));
	__DSB();

	tx_msg->magic = MAGIC_HE;
	tx_msg->msg_id = iter;
	tx_msg->data_len = rx_len;
	xor_key = (uint8_t)(iter + 0x42U);

	for (j = 0; j < rx_len; j++) {
		tx_msg->data[j] = incoming->data[j] ^ xor_key;
	}
	if (rx_len < MAX_PAYLOAD) {
		memset((void *)&tx_msg->data[rx_len], 0, MAX_PAYLOAD - rx_len);
	}
	tx_msg->checksum = shared_msg_checksum((const uint8_t *)tx_msg->data,
					       rx_len);

	CACHE_CLEAN(resp_addr, sizeof(struct shared_msg));
	__DSB();

	if (!send_response_doorbell(resp_addr)) {
		return false;
	}

	return true;
}

int main(void)
{
	unsigned int iter = 0;

	printk("\n============================================\n");
	printk(" M55-HE <-> A32 %s IN-LOOP TEST\n", MHU_NAME);
	printk("============================================\n");
#if IS_ENABLED(CONFIG_USE_MHU1)
	printk("A32 -> HE SRAM : 0x%08x\n", A32_TO_HE_ADDR);
	printk("HE -> A32 SRAM : 0x%08x\n", HE_TO_A32_ADDR);
#else
	printk("A32 -> HE SRAM : 0x%08x and 0x%08x\n",
	       A32_TO_HE_ADDR, MHU0_REQ1_ADDR);
	printk("HE -> A32 SRAM : 0x%08x and 0x%08x\n",
	       HE_TO_A32_ADDR, MHU0_RSP1_ADDR);
#endif
	printk("Iterations     : %u\n", INLOOP_ITERATIONS);

	mhu_rx_dev = DEVICE_DT_GET(HE_DT_ALIAS(MHU_RX_ALIAS));
	mhu_tx_dev = DEVICE_DT_GET(HE_DT_ALIAS(MHU_TX_ALIAS));

	if (!device_is_ready(mhu_rx_dev) || !device_is_ready(mhu_tx_dev)) {
		printk("ERROR: %s not ready\n", MHU_NAME);
		return -1;
	}

	printk("%s RX/TX devices ready\n", MHU_NAME);

	ipm_register_callback(mhu_rx_dev, mhu_rx_callback, NULL);
	ipm_register_callback(mhu_tx_dev, mhu_tx_callback, NULL);
	ipm_set_enabled(mhu_rx_dev, true);

	memset((void *)HE_TO_A32_ADDR, 0, sizeof(struct shared_msg));
	CACHE_CLEAN(HE_TO_A32_ADDR, sizeof(struct shared_msg));
#if !IS_ENABLED(CONFIG_USE_MHU1)
	memset((void *)MHU0_RSP1_ADDR, 0, sizeof(struct shared_msg));
	CACHE_CLEAN(MHU0_RSP1_ADDR, sizeof(struct shared_msg));
#endif

	printk("%s ready. Waiting for A32 requests...\n", MHU_NAME);
	printk("Run Linux %s\n\n", A32_RUN_CMD);

	while (1) {
		uint32_t db_addr;
		uint32_t start_cyc;
		uint64_t proc_us;
		int timeout_ms = (iter == 0U) ? WAIT_FOREVER : RX_TIMEOUT_MS;
#if !IS_ENABLED(CONFIG_USE_MHU1)
		uint32_t db_addr1;
#endif

		if (!wait_for_a32_doorbell(&db_addr, timeout_ms)) {
			printk("\n=== Iteration %u ===\n", iter + 1U);
			printk("Iteration %u: FAIL\n\n", iter + 1U);
			iter = 0;
			drain_doorbell_queue();
			continue;
		}

#if !IS_ENABLED(CONFIG_USE_MHU1)
		if (db_addr != A32_TO_HE_ADDR) {
			printk("\n=== Iteration %u ===\n", iter + 1U);
			printk("M55-HE: Received 0x%08X\n", db_addr);
			printk("ERROR: unexpected request address 0x%08x (want 0x%08x first)\n",
			       db_addr, A32_TO_HE_ADDR);
			printk("Iteration %u: FAIL\n\n", iter + 1U);
			iter = 0;
			drain_doorbell_queue();
			continue;
		}

		if (!wait_for_a32_doorbell(&db_addr1, RX_TIMEOUT_MS)) {
			printk("\n=== Iteration %u ===\n", iter + 1U);
			printk("M55-HE: Received 0x%08X\n", db_addr);
			printk("Iteration %u: FAIL\n\n", iter + 1U);
			iter = 0;
			drain_doorbell_queue();
			continue;
		}

		if (db_addr1 != MHU0_REQ1_ADDR) {
			printk("\n=== Iteration %u ===\n", iter + 1U);
			printk("M55-HE: Received 0x%08X\n", db_addr);
			printk("M55-HE: Received 0x%08X\n", db_addr1);
			printk("ERROR: unexpected request address 0x%08x (want 0x%08x second)\n",
			       db_addr1, MHU0_REQ1_ADDR);
			printk("Iteration %u: FAIL\n\n", iter + 1U);
			iter = 0;
			drain_doorbell_queue();
			continue;
		}
#endif

		start_cyc = k_cycle_get_32();
		if (!handle_request(db_addr, iter)
#if !IS_ENABLED(CONFIG_USE_MHU1)
		    || !handle_request(db_addr1, iter)
#endif
		    ) {
			printk("\n=== Iteration %u ===\n", iter + 1U);
			printk("M55-HE: Received 0x%08X\n", db_addr);
#if !IS_ENABLED(CONFIG_USE_MHU1)
			printk("M55-HE: Received 0x%08X\n", db_addr1);
#endif
			printk("Iteration %u: FAIL\n\n", iter + 1U);
			iter = 0;
			drain_doorbell_queue();
			continue;
		}
		proc_us = k_cyc_to_us_floor64(k_cycle_get_32() - start_cyc);

		printk("\n=== Iteration %u ===\n", iter + 1U);
		printk("M55-HE: Received 0x%08X\n", db_addr);
#if !IS_ENABLED(CONFIG_USE_MHU1)
		printk("M55-HE: Received 0x%08X\n", db_addr1);
#endif
		printk("M55-HE: Sending 0x%08X\n", HE_TO_A32_ADDR);
#if !IS_ENABLED(CONFIG_USE_MHU1)
		printk("M55-HE: Sending 0x%08X\n", MHU0_RSP1_ADDR);
#endif
		printk("Iteration %u: PASS | Processing time: %u.%03u ms\n",
		       iter + 1U,
		       (unsigned int)(proc_us / 1000ULL),
		       (unsigned int)(proc_us % 1000ULL));
		iter++;
		if (iter >= INLOOP_ITERATIONS) {
			printk("M55-HE in-loop: %u/%u PASS\n",
			       INLOOP_ITERATIONS, INLOOP_ITERATIONS);
			iter = 0;
		}
	}

	return 0;
}
