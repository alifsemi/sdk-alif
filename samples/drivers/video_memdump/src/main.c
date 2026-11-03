/* Copyright (C) Alif Semiconductor - All Rights Reserved.
 * Use, distribution and modification of this code is permitted under the
 * terms stated in the Alif Semiconductor Software License Agreement
 *
 * You should have received a copy of the Alif Semiconductor Software
 * License Agreement with this file. If not, please write to:
 * contact@alifsemi.com, or visit: https://alifsemi.com/license
 *
 */

/*
 * Copyright (C) 2026 Alif Semiconductor.
 * SPDX-License-Identifier: Apache-2.0
 *
 * OV5640 JPEG capture with a memory dump instead of USB.
 *
 * This is the no-USB sibling of video_uvc: there is no USB device stack, and
 * each captured JPEG is dumped straight from the DTCM capture buffer over the
 * console (framed hex, plus its address/size for a debugger memory dump).
 *
 * The SW2 button (LPGPIO0) triggers a capture. The HE core captures and dumps
 * at 76.8 MHz and idles at 9.6 MHz in between. With
 * CONFIG_VIDEO_MEMDUMP_DEEP_SLEEP it also enters deep sleep after a delay at
 * the low clock. See the README for the two use cases.
 */

#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/cpu_freq/cpu_freq.h>
#include <zephyr/cpu_freq/pstate.h>
#include <zephyr/devicetree.h>
#include <zephyr/device.h>
#include <zephyr/drivers/video.h>
#include <zephyr/drivers/video/video_alif.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/cache.h>
#include <zephyr/pm/policy.h>
#include <zephyr/logging/log_ctrl.h>
#include <soc_common.h>
#include <string.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(video_memdump, LOG_LEVEL_INF);

#define CPU_LOW_NODE DT_ALIAS(cpu_clk_low)
#define CPU_HIGH_NODE DT_ALIAS(cpu_clk_high)

#if !DT_NODE_EXISTS(CPU_LOW_NODE) || !DT_NODE_EXISTS(CPU_HIGH_NODE)
#error "Missing CPU clock profile aliases cpu_clk_low and cpu_clk_high"
#endif

/* Declared capture geometry (full-resolution OV5640 JPEG). */
#define FRAME_WIDTH  2592U
#define FRAME_HEIGHT 1944U

/*
 * JPEG capture buffer size, maximised for this board. The buffer is carved
 * from the video pool in the NON_SECURE0 region. This value is bounded by
 * CONFIG_VIDEO_BUFFER_POOL_SZ_MAX (prj.conf), which must be this plus
 * ~1.5 KB for k_heap block headers / alignment overhead. Keep both in sync.
 * See the .overlay for the DTCM memory budget.
 */
#define JPEG_CAPTURE_MAX_BYTES (672U * 1024U)

/*
 * Sanity floor for a captured full-resolution JPEG. A real 2592x1944 frame is
 * far larger than this; anything smaller indicates a truncated/garbled capture
 * (e.g. find_jpeg_size latched onto an early false EOI) and is dropped.
 */
#define JPEG_MIN_VALID_BYTES (8U * 1024U)

/*
 * Alignment of the capture buffer in DTCM. The CPI/LPCAM driver only requires
 * 8-byte alignment for the AXI frame address, but on enqueue it does a
 * sys_cache_data_flush_and_invd_range() over the whole buffer. Over-aligning
 * the start to 128 bytes (and JPEG_CAPTURE_MAX_BYTES is a multiple of 128, so
 * the end lands on a boundary too) keeps that cache maintenance from touching
 * neighbouring heap metadata in the NON_SECURE0 region.
 */
#define CAPTURE_BUF_ALIGN 128U

/*
 * Upper bound on how long a single snapshot capture may take. A real capture
 * completes within a few sensor frame periods; the generous 2 s ceiling only
 * trips when the CPI driver dropped the frame as corrupt and never delivered a
 * buffer. Without it, video_dequeue(K_FOREVER) would block forever.
 */
#define CAPTURE_TIMEOUT K_MSEC(2000)

/* How long the low-clock profile is held after a capture before deep sleep. */
#define LOW_CLOCK_HOLD_TIME K_SECONDS(CONFIG_VIDEO_MEMDUMP_DEEP_SLEEP_DELAY)

/*
 * Capture attempts per trigger. The warm-up frames and the CPI driver already
 * absorb the sensor's start-up burst, so this is a safety net for a frame that
 * is still rejected (no SOI/EOI, too small or timed out), e.g. when
 * CONFIG_VIDEO_MEMDUMP_WARMUP_FRAMES is 0.
 */
#define CAPTURE_ATTEMPTS 3

/*
 * Throw-away captures after the sensor init (CONFIG_VIDEO_MEMDUMP_WARMUP_FRAMES).
 * The OV5640 gain starts low and the first frame comes out dark. The gain it
 * settles on is kept across the software power-down, so only the first capture
 * after a boot needs the warm-up. Every deep sleep wakeup is a boot.
 */
#define WARMUP_CAPTURES CONFIG_VIDEO_MEMDUMP_WARMUP_FRAMES

/*
 * Determine the compressed size of a captured JPEG frame.
 *
 * The CPI stores a fixed window (pitch × rows), larger than the JPEG. The
 * OV5640 fills the remainder with VFIFO dummy bytes, which are 0xFF as well
 * as 0x00, so the buffer does not end on the EOI marker. Entropy-coded data
 * stuffs a literal 0xFF as 0xFF 0x00, so the last 0xFF 0xD9 in the window is
 * the real end marker.
 *
 * Returns the JPEG length, or -EIO if the buffer does not start with SOI or
 * contains no EOI (truncated / garbled frame).
 */
static int find_jpeg_size(const uint8_t *bytes, size_t bsize)
{
	size_t i;

	if (bsize < 4 || bytes[0] != 0xFF || bytes[1] != 0xD8) {
		LOG_ERR("No JPEG SOI marker (got %02x %02x)",
			bytes[0], bytes[1]);
		return -EIO;
	}

	for (i = bsize - 1; i > 1; i--) {
		if (bytes[i] == 0xD9 && bytes[i - 1] == 0xFF) {
			return (int)(i + 1);
		}
	}

	LOG_ERR("No JPEG EOI in %zu byte buffer (tail %02x %02x %02x %02x)",
		bsize, bytes[bsize - 4], bytes[bsize - 3],
		bytes[bsize - 2], bytes[bsize - 1]);
	return -EIO;
}

/*
 * Capture one JPEG frame into buf. The OV5640 JPEG path runs the CPI in
 * snapshot mode (one frame per stream_start/stop). On success buf->bytesused
 * holds the compressed JPEG size.
 */
static int capture_one_jpeg(const struct device *video,
			    struct video_buffer *buf, size_t bsize)
{
	struct video_buffer *vbuf;
	int jpeg_size;
	int ret;

	/* Zero first so a truncated frame has no stale EOI to fool find_jpeg_size. */
	memset(buf->buffer, 0, bsize);

	LOG_INF("Start capture");

	ret = video_enqueue(video, VIDEO_EP_OUT, buf);
	if (ret) {
		LOG_ERR("Unable to enqueue buf: %d", ret);
		return ret;
	}

	ret = video_stream_start(video);
	if (ret) {
		LOG_ERR("Unable to start capture: %d", ret);
		return ret;
	}

	ret = video_dequeue(video, VIDEO_EP_OUT, &vbuf, CAPTURE_TIMEOUT);
	if (ret == -EAGAIN) {
		LOG_WRN("Capture timed out; driver dropped the frame, reclaiming");
		video_stream_stop(video);
		video_flush(video, VIDEO_EP_OUT, false);
		while (video_dequeue(video, VIDEO_EP_OUT, &vbuf, K_NO_WAIT) == 0) {
			/* Drain the reclaimed buffer so it can be re-enqueued. */
		}
		return -EAGAIN;
	}
	if (ret) {
		LOG_ERR("Unable to dequeue video buf: %d", ret);
		return ret;
	}

	/* CPI does cache maintenance only on enqueue; invalidate so the CPU
	 * reads the freshly DMA'd JPEG rather than stale cache lines.
	 */
	sys_cache_data_invd_range(vbuf->buffer, bsize);

	LOG_INF("End capture");

	jpeg_size = find_jpeg_size(vbuf->buffer, bsize);
	if (jpeg_size < (int)JPEG_MIN_VALID_BYTES) {
		video_flush(video, VIDEO_EP_OUT, false);
		video_stream_stop(video);
		return (jpeg_size < 0) ? jpeg_size : -EIO;
	}

	vbuf->bytesused = jpeg_size;

	video_flush(video, VIDEO_EP_OUT, false);
	ret = video_stream_stop(video);
	if (ret) {
		LOG_ERR("Unable to stop capture: %d", ret);
	}
	return 0;
}

/*
 * Run the sensor for one frame and discard it, to let its auto gain settle.
 * The frame content is not checked. After a good frame the driver has already
 * stopped the CPI and the sensor, so video_stream_stop() is called only to
 * clean up a timed out frame.
 */
static void warm_up_sensor(const struct device *video, struct video_buffer *buf)
{
	struct video_buffer *vbuf;

	if (video_enqueue(video, VIDEO_EP_OUT, buf) ||
	    video_stream_start(video)) {
		return;
	}

	if (video_dequeue(video, VIDEO_EP_OUT, &vbuf, CAPTURE_TIMEOUT)) {
		video_stream_stop(video);
	}
	video_flush(video, VIDEO_EP_OUT, false);
	while (video_dequeue(video, VIDEO_EP_OUT, &vbuf, K_NO_WAIT) == 0) {
		/* Drain the reclaimed buffer so it can be re-enqueued. */
	}
}

#ifdef CONFIG_VIDEO_MEMDUMP_HEX_CONSOLE
/*
 * Dump the captured JPEG from memory over the console. The frame is framed
 * with markers and its size so capture.py can extract it from the serial log.
 */
static void dump_jpeg_hex(const uint8_t *data, size_t len)
{
	printk("==JPEG_BEGIN size=%zu==\n", len);
	for (size_t i = 0; i < len; i++) {
		printk("%02x", data[i]);
		if ((i & 0x3FU) == 0x3FU) {
			printk("\n");
		}
	}
	printk("\n==JPEG_END==\n");
}
#endif

/* HE_CAMERA_PIXCLK divides the HE clock. Divider must be >= 2. */
#define XVCLK_DIV 4

#if XVCLK_DIV < 2
#error "XVCLK_DIV must be >= 2"
#endif

static void program_xvclk(void)
{
	sys_write32(0x1 + (XVCLK_DIV << 16), M55HE_CFG_HE_CAMERA_PIXCLK);
}

static int app_set_parameters(void)
{
	/* LPCAM pixel clock and OV5640 enable-buffer GPIO. */
	program_xvclk();

	const struct gpio_dt_spec cam_enbuf =
		GPIO_DT_SPEC_GET(DT_NODELABEL(cam_enbuf), enable_gpios);

	gpio_pin_configure_dt(&cam_enbuf, GPIO_OUTPUT_ACTIVE);

	LOG_INF("BOOT TIME: CPU Clock is %u Hz", sys_clock_hw_cycles_per_sec());

	return 0;
}
SYS_INIT(app_set_parameters, PRE_KERNEL_1, 46);

static int init_if_needed(const struct device *dev)
{
	int ret;

	if (device_is_ready(dev)) {
		return 0;
	}

	ret = device_init(dev);
	if (ret) {
		LOG_ERR("%s init failed: %d", dev->name, ret);
		return ret;
	}

	return 0;
}

#if DT_NODE_EXISTS(DT_CHOSEN(zephyr_console))
/* Console RX left in the FIFO makes the UART PM suspend return -EBUSY. */
static void drain_console_rx(void)
{
	const struct device *uart = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));
	unsigned char c;

	if (!device_is_ready(uart)) {
		return;
	}

	while (uart_poll_in(uart, &c) == 0) {
	}
}
#else
#define drain_console_rx()
#endif

static int change_cpu_freq(const bool high)
{
	int ret;

	drain_console_rx();

	if (high) {
		ret = cpu_freq_pstate_set(PSTATE_DT_GET(CPU_HIGH_NODE));
	} else {
		/*
		 * The console UART clock follows the CPU clock (19.2 MHz APB at
		 * 76.8 MHz, 2.4 MHz at 9.6 MHz), so nothing may be printed once the
		 * clock is lowered if a baud rate above 115200 is used. Log now and
		 * wait until the deferred log output has been written.
		 */
		LOG_INF("Lowering CPU clock, waiting for the next trigger.");
		log_flush();
		ret = cpu_freq_pstate_set(PSTATE_DT_GET(CPU_LOW_NODE));
	}

	/*
	 * uart_ahi resumes after the LPCAM and remuxes P4_1/P4_2 (D1/D2)
	 * to the AHI trace. Put the camera pads back once every dependent
	 * has resumed. Also rewrite XVCLK in case the pstate cleared it.
	 */
	alif_cam_restore_pins(DEVICE_DT_GET_ONE(alif_cam));
	program_xvclk();

	if (ret) {
		LOG_ERR("Unable to set CPU frequency: %d", ret);
		return -1;
	}

	if (high) {
		LOG_INF("CPU frequency changed to %u Hz", sys_clock_hw_cycles_per_sec());
	}

	return 0;
}

static const struct gpio_dt_spec capture_trigger =
	GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), capture_trigger_gpios);
static struct gpio_callback capture_trigger_cb;
static K_SEM_DEFINE(capture_trigger_sem, 0, 1);

/*
 * SW2 bounces, and a bounce on release looks like a new press. Count a press
 * only if the pin still reads active once the edges have settled.
 */
#define CAPTURE_TRIGGER_DEBOUNCE K_MSEC(20)

static void capture_trigger_debounced(struct k_work *work)
{
	if (gpio_pin_get_dt(&capture_trigger) > 0) {
		k_sem_give(&capture_trigger_sem);
	}
}
static K_WORK_DELAYABLE_DEFINE(capture_trigger_work, capture_trigger_debounced);

static void capture_trigger_isr(const struct device *dev,
				struct gpio_callback *cb, uint32_t pins)
{
	k_work_reschedule(&capture_trigger_work, CAPTURE_TRIGGER_DEBOUNCE);
}

static int capture_trigger_init(void)
{
	int ret;

	if (!gpio_is_ready_dt(&capture_trigger)) {
		LOG_ERR("LPGPIO capture trigger is not ready");
		return -ENODEV;
	}

	ret = gpio_pin_configure_dt(&capture_trigger, GPIO_INPUT);
	if (ret) {
		LOG_ERR("Unable to configure capture trigger: %d", ret);
		return ret;
	}

	gpio_init_callback(&capture_trigger_cb, capture_trigger_isr,
			   BIT(capture_trigger.pin));
	ret = gpio_add_callback(capture_trigger.port, &capture_trigger_cb);
	if (ret) {
		LOG_ERR("Unable to add capture trigger callback: %d", ret);
		return ret;
	}

	ret = gpio_pin_interrupt_configure_dt(&capture_trigger,
					      GPIO_INT_EDGE_TO_ACTIVE);
	if (ret) {
		LOG_ERR("Unable to enable capture trigger interrupt: %d", ret);
	}

	return ret;
}

/*
 * Wait at the low clock for the next trigger. A press that already arrived
 * while the core was awake (capture, dump) is pending in the semaphore and
 * starts the next capture at once. With deep sleep enabled, after
 * LOW_CLOCK_HOLD_TIME without a press the SOFT_OFF lock is released, the idle
 * thread puts the SoC into deep sleep and LPGPIO0 wakes it with a reset, so
 * the second wait does not return unless deep sleep was not entered.
 */
static void wait_for_capture_trigger(void)
{
#ifdef CONFIG_VIDEO_MEMDUMP_DEEP_SLEEP
	if (k_sem_take(&capture_trigger_sem, LOW_CLOCK_HOLD_TIME) == 0) {
		return;
	}
	pm_policy_state_lock_put(PM_STATE_SOFT_OFF, PM_ALL_SUBSTATES);
	k_sem_take(&capture_trigger_sem, K_FOREVER);
	pm_policy_state_lock_get(PM_STATE_SOFT_OFF, PM_ALL_SUBSTATES);
#else
	k_sem_take(&capture_trigger_sem, K_FOREVER);
#endif
}

/*
 * Capture one JPEG and dump it. Only the first capture after the sensor init
 * (every boot, including a deep sleep wakeup) runs the warm-up frames.
 */
static void capture_and_dump(const struct device *video,
			     struct video_buffer *buf, size_t bsize)
{
	static int warmups = WARMUP_CAPTURES;
	int ret = -EIO;

	for (; warmups > 0; warmups--) {
		warm_up_sensor(video, buf);
	}

	for (int attempt = 0; attempt < CAPTURE_ATTEMPTS; attempt++) {
		ret = capture_one_jpeg(video, buf, bsize);
		if (!ret) {
			break;
		}
		LOG_WRN("Dropped bad capture (%d), attempt %d/%d",
			ret, attempt + 1, CAPTURE_ATTEMPTS);
	}

	if (ret) {
		return;
	}

	LOG_INF("JPEG at 0x%08x, size=%u bytes (dump 0x%08x ... 0x%08x)",
		(uint32_t)buf->buffer, buf->bytesused,
		(uint32_t)buf->buffer,
		(uint32_t)buf->buffer + buf->bytesused);

#ifdef CONFIG_VIDEO_MEMDUMP_HEX_CONSOLE
	dump_jpeg_hex(buf->buffer, buf->bytesused);
#else
	/* No full dump: log the JPEG tail to show the EOI marker. */
	LOG_HEXDUMP_INF(&buf->buffer[buf->bytesused - 48], 48,
			"last 48 JPEG bytes");
#endif
}

int main(void)
{
	struct video_format fmt = { 0 };
	struct video_caps caps;
	const struct device *video = DEVICE_DT_GET_ONE(alif_cam);
	struct video_buffer *buf;
	size_t bsize;
	int ret;
	int i = 0;

	/* Stay awake until a capture is done; released in wait_for_capture_trigger(). */
	pm_policy_state_lock_get(PM_STATE_SOFT_OFF, PM_ALL_SUBSTATES);

	/* LPCAM applies the XVCLK pin configuration before the sensor starts. */
	ret = init_if_needed(video);
	if (ret) {
		return ret;
	}

	ret = init_if_needed(DEVICE_DT_GET(DT_PARENT(DT_ALIAS(camera))));
	if (ret) {
		return ret;
	}
	ret = init_if_needed(DEVICE_DT_GET(DT_ALIAS(camera)));
	if (ret) {
		return ret;
	}

	if (video_get_caps(video, VIDEO_EP_OUT, &caps)) {
		LOG_ERR("Unable to retrieve video capabilities");
		return -1;
	}

	while (caps.format_caps[i].pixelformat) {
		const struct video_format_cap *fcap = &caps.format_caps[i];

		if (fcap->pixelformat == VIDEO_PIX_FMT_JPEG) {
			fmt.pixelformat = VIDEO_PIX_FMT_JPEG;
			fmt.width = FRAME_WIDTH;
			fmt.height = FRAME_HEIGHT;
		}
		i++;
	}

	if (fmt.pixelformat == 0) {
		LOG_ERR("JPEG pixel format not advertised by sensor.");
		return -1;
	}

	fmt.pitch = fmt.width;

	ret = video_set_format(video, VIDEO_EP_OUT, &fmt);
	if (ret) {
		LOG_ERR("Failed to set video format: %d", ret);
		return -1;
	}
	LOG_INF("- format: JPEG %ux%u", fmt.width, fmt.height);

	bsize = MIN((size_t)JPEG_CAPTURE_MAX_BYTES,
		    (size_t)fmt.width * fmt.height);

	buf = video_buffer_aligned_alloc(bsize, CAPTURE_BUF_ALIGN, K_NO_WAIT);
	if (buf == NULL) {
		LOG_ERR("Unable to alloc video buffer");
		return -1;
	}

	LOG_INF("- capture buffer: %zu bytes at 0x%08x",
		bsize, (uint32_t)buf->buffer);

	ret = capture_trigger_init();
	if (ret) {
		return ret;
	}
	/*
	 * The press that woke the SoC may still be latched and fire on the
	 * interrupt enable. Booting (power-up or deep sleep wakeup) is itself the
	 * first trigger, so drop it.
	 */
	k_work_cancel_delayable(&capture_trigger_work);
	k_sem_reset(&capture_trigger_sem);

	while (1) {
		if (change_cpu_freq(true) == 0) {
			capture_and_dump(video, buf, bsize);
		}
		change_cpu_freq(false);
		wait_for_capture_trigger();
	}

	return 0;
}
