// SPDX-License-Identifier: GPL-2.0-only
/* Native BGR24 capture and stereo PCM, exact GC573 Windows descriptor/slot
 * layout. Only addresses returned by hw->ops->dma_alloc are submitted to the
 * FPGA. No physical-address guesses.
 */
#define _GNU_SOURCE
#include <endian.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include "gc573d.h"
#include "gc573_led.h"
#include "gc573_audio.h"
#include "gc573_modes.h"
#include "gc573_scaler.h"
#include "gc573_dma_ring.h"

#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
#define ALIGN_UP(x, a) (DIV_ROUND_UP(x, a) * (a))
#define BIT(n) (1U << (n))
#define lower_32_bits(n) ((uint32_t)(n))
#define upper_32_bits(n) ((uint32_t)((uint64_t)(n) >> 32))
/* Device-visible ordering of descriptor/buffer memory against MMIO. */
#define dma_wmb() __sync_synchronize()
#define dma_rmb() __sync_synchronize()

#define FRAME_BYTES GC573_MAX_FRAME_BYTES
#define CHUNK_BYTES 65536U
#define CHUNKS DIV_ROUND_UP(FRAME_BYTES, CHUNK_BYTES)
/* One contiguous bank per slot: a completed frame is handed out in place. */
#define BANK_BYTES ((size_t)CHUNKS * CHUNK_BYTES)
#define DESCRIPTORS DIV_ROUND_UP(FRAME_BYTES, 4096U)
#define DMA_BANKS 4U
/* Keep each list on the same 64 KiB boundary as a standalone allocation.
 * A packed second list at byte 43200 stalls on the observed FPGA.
 */
#define DESC_BANK_ENTRIES (ALIGN_UP(DESCRIPTORS * 16U, CHUNK_BYTES) / 16U)
#define DESC_BYTES ((size_t)DMA_BANKS * DESC_BANK_ENTRIES * sizeof(struct gc573_descriptor))

#define AUDIO_BYTES 1920U
#define AUDIO_ALLOC 4096U
#define AUDIO_FRAMES 480U

struct gc573_descriptor { uint32_t low, high, words, control; }; /* little-endian */

/* A counted completion: wake one waiter per count, or everyone after "all". */
struct completion {
	pthread_mutex_t lock;
	pthread_cond_t cond;
	unsigned int done;
};

struct engine_audio;

struct gc573_engine {
	struct gc573_hw *hw;
	struct gc573_block_io io;
	struct gc573_dma banks[DMA_BANKS];
	struct gc573_dma desc_dma;
	struct gc573_descriptor *desc;
	void *frame;
	unsigned int allocated;
	_Atomic unsigned int writes, started, complete, guard_ok, master_cleared;
	_Atomic unsigned int irq, dma_status, dma_control, polls, changed_bytes, pending_drained;
	_Atomic int error;
	int led_error; /* led_mutex */
	struct gc573_led_result led; /* led_mutex */
	struct gc573_audio_signal audio_signal;
	int audio_signal_error, audio_error;
	struct engine_audio *_Atomic audio;
	pthread_mutex_t engine_lock;
	pthread_mutex_t led_mutex;
	unsigned int led_mode, led_color, led_brightness; /* led_mutex */
	pthread_t led_thread;
	bool led_thread_started, led_stop;
	pthread_mutex_t led_wake_mutex;
	pthread_cond_t led_wake;
	_Atomic unsigned int led_checks, led_observed_divider, led_observed_enabled;
	struct completion done;
	/* Interrupt thread: the handler body runs under irq_mutex, so locking
	 * and unlocking it waits for a running handler (synchronize_irq).
	 */
	pthread_t irq_thread;
	pthread_mutex_t irq_mutex;
	int irq_fd, irq_stop_fd;
	unsigned int irq_requested, vectors;
	_Atomic unsigned int interrupts;
	/* Serializes the video source operations. */
	pthread_mutex_t video_mutex;
	bool video_active;
	struct gc573_video_sink video_sink;
	pthread_t thread;
	bool thread_started;
	pthread_mutex_t audio_mutex;
	/* Snapshot of multi-field results for the status text. */
	pthread_mutex_t status_lock;
	_Atomic bool stopping, streaming;
	bool registered, native_1440p, experimental_144hz;
	_Atomic unsigned int sequence, slot, link_recoveries;
	_Atomic unsigned int width, height, fps;
	unsigned int frame_bytes, descriptors;
	unsigned int input_width, input_height, video_control;
	_Atomic unsigned int pcie_bandwidth;
	unsigned int completed_bank;
	bool pending;
	_Atomic bool ring_active;
	struct completion ring_done[4];
	struct gc573_dma_ring ring; /* engine_lock */
	unsigned int ring_consume, ring_started;
	struct gc573_scaler_result scaler; /* status_lock */
	int scaler_error; /* status_lock */
	uint64_t next_frame_ns;
};

/* Two alternating physical buffers, 10 ms per period, completion IRQ bit 5.
 * Exact-target Windows 1a570 / 196d4 / 18970.
 */
struct engine_audio {
	struct gc573_engine *c;
	struct gc573_block_io io;
	struct gc573_audio_signal signal; /* status_lock */
	_Atomic int prepare_error;
	struct gc573_audio_sink sink;
	const struct gc573_audio_sink *_Atomic stream;
	struct gc573_dma area[2];
	_Atomic unsigned int periods, nonzero, bad_guard, last_slot;
	unsigned int allocated;
	_Atomic bool running;
	bool opened; /* audio_mutex */
};

/* ---- Time and synchronization ------------------------------------------ */

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

static void sleep_us(unsigned long us)
{
	struct timespec ts = { us / 1000000, (us % 1000000) * 1000 };

	while (clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, &ts) == EINTR)
		;
}

static void msleep(unsigned int ms)
{
	sleep_us(ms * 1000UL);
}

static struct timespec deadline_ms(unsigned int ms)
{
	uint64_t t = now_ns() + ms * 1000000ULL;

	return (struct timespec) { t / 1000000000ULL, t % 1000000000ULL };
}

static void cond_init(pthread_cond_t *cond)
{
	pthread_condattr_t attr;

	pthread_condattr_init(&attr);
	pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
	pthread_cond_init(cond, &attr);
	pthread_condattr_destroy(&attr);
}

static void init_completion(struct completion *x)
{
	pthread_mutex_init(&x->lock, NULL);
	cond_init(&x->cond);
	x->done = 0;
}

static void destroy_completion(struct completion *x)
{
	pthread_cond_destroy(&x->cond);
	pthread_mutex_destroy(&x->lock);
}

static void reinit_completion(struct completion *x)
{
	pthread_mutex_lock(&x->lock);
	x->done = 0;
	pthread_mutex_unlock(&x->lock);
}

static void complete(struct completion *x)
{
	pthread_mutex_lock(&x->lock);
	if (x->done != UINT_MAX)
		x->done++;
	pthread_cond_signal(&x->cond);
	pthread_mutex_unlock(&x->lock);
}

static void complete_all(struct completion *x)
{
	pthread_mutex_lock(&x->lock);
	x->done = UINT_MAX;
	pthread_cond_broadcast(&x->cond);
	pthread_mutex_unlock(&x->lock);
}

/* Returns nonzero when completed within MS milliseconds. */
static int wait_for_completion_timeout(struct completion *x, unsigned int ms)
{
	struct timespec deadline = deadline_ms(ms);
	int ret;

	pthread_mutex_lock(&x->lock);
	while (!x->done)
		if (pthread_cond_timedwait(&x->cond, &x->lock, &deadline) == ETIMEDOUT)
			break;
	ret = x->done != 0;
	if (ret && x->done != UINT_MAX)
		x->done--;
	pthread_mutex_unlock(&x->lock);
	return ret;
}

/* Wait until the interrupt thread is outside the handler body. Callers must
 * not hold engine_lock.
 */
static void synchronize_irq(struct gc573_engine *c)
{
	pthread_mutex_lock(&c->irq_mutex);
	pthread_mutex_unlock(&c->irq_mutex);
}

/* ---- Video engine ----------------------------------------------------- */

static uint32_t cap_read(struct gc573_engine *c, unsigned int reg)
{
	return gc573_read32(c->hw, reg);
}

static void cap_write(struct gc573_engine *c, unsigned int reg, uint32_t value)
{
	gc573_write32(c->hw, reg, value);
	c->writes++;
}

static unsigned int cap_input_width(struct gc573_engine *c)
{
	return gc573_input_pixels(cap_read(c, 0x1008), cap_read(c, 0x1088));
}

static unsigned int cap_led_read(void *ctx, unsigned int reg)
{
	return cap_read(ctx, reg);
}

static void cap_led_write(void *ctx, unsigned int reg, unsigned int value)
{
	cap_write(ctx, reg, value);
}

static void cap_led_sleep(void *ctx, unsigned int milliseconds)
{
	(void)ctx;
	sleep_us(milliseconds * 1000UL);
}

static void cap_rgb_locked(struct gc573_engine *c)
{
	const struct gc573_block_io io = {
		.ctx = c, .read = cap_led_read, .write = cap_led_write,
		.sleep_ms = cap_led_sleep,
	};

	c->led_error = gc573_led_set(&io, &c->led, c->led_mode,
				     c->led_color, c->led_brightness);
}

static void cap_rgb(struct gc573_engine *c)
{
	pthread_mutex_lock(&c->led_mutex);
	cap_rgb_locked(c);
	pthread_mutex_unlock(&c->led_mutex);
}

/* On this FPGA, LED control reads keep the programmed animation alive.
 * Idle hardware testing retained RGB for 125 s with reads every 100 ms,
 * then reverted to the red default after a two-second gap. Do not restart
 * the animation or reprogram command RAM on each keepalive.
 */
static void *cap_led_keepalive(void *opaque)
{
	struct gc573_engine *c = opaque;
	struct timespec deadline;

	pthread_mutex_lock(&c->led_wake_mutex);
	for (;;) {
		deadline = deadline_ms(250);
		while (!c->led_stop &&
		       pthread_cond_timedwait(&c->led_wake, &c->led_wake_mutex,
					      &deadline) != ETIMEDOUT)
			;
		if (c->led_stop)
			break;
		pthread_mutex_unlock(&c->led_wake_mutex);
		c->led_observed_divider = cap_read(c, 0x800);
		c->led_observed_enabled = cap_read(c, 0x804);
		c->led_checks++;
		pthread_mutex_lock(&c->led_wake_mutex);
	}
	pthread_mutex_unlock(&c->led_wake_mutex);
	return NULL;
}

/* Exact-target 19b00: request video reset, wait for completion bit 3. */
static int cap_reset(struct gc573_engine *c)
{
	unsigned int i;
	uint32_t packing, mode;
	int ret = -ETIMEDOUT;

	/* Reset clears the input packing too. Serialize its restoration with
	 * HDMI mode changes, so a stream reopen retains the receiver interface.
	 */
	if (c->io.control_lock) c->io.control_lock(c->io.ctx);
	packing = cap_read(c, 0x1088);
	mode = cap_read(c, 0x1040);

	cap_write(c, 0x0c, 1);
	for (i = 0; i < 12; i++) {
		sleep_us(1000);
		if (cap_read(c, 0x0c) & 8) {
			msleep(30);
			cap_write(c, 0x1040, mode);
			cap_write(c, 0x1088, packing);
			ret = cap_read(c, 0x1040) == mode &&
				cap_read(c, 0x1088) == packing ? 0 : -EIO;
			/* This FPGA reset also restores the default flashing-red LED program. */
			cap_rgb(c);
			break;
		}
	}
	if (c->io.control_unlock) c->io.control_unlock(c->io.ctx);
	return ret;
}

static int cap_stop(struct gc573_engine *c)
{
	int ret;

	/* A stream started before the first HDMI signal has never armed DMA. */
	if (!c->started)
		return 0;
	c->streaming = false;
	/* Stop video and its IRQ before removing bus master and resetting DMA. */
	cap_write(c, 0x1000, cap_read(c, 0x1000) & ~1U);
	pthread_mutex_lock(&c->engine_lock);
	cap_write(c, 0x1c, cap_read(c, 0x1c) & ~2U);
	pthread_mutex_unlock(&c->engine_lock);
	if (c->irq_requested)
		synchronize_irq(c);
	c->ring_active = false;
	cap_write(c, 0x304, 0);
	cap_read(c, 0x304);
	if (!c->audio) {
		c->hw->ops->set_master(c->hw, false);
		c->master_cleared = 1;
		c->pending_drained = c->hw->ops->wait_pending(c->hw) ? 1 : 0;
	}
	msleep(100);
	ret = cap_reset(c);
	if (ret)
		c->error = ret;
	/* Keep allocations until destroy, even on timeout. */
	return ret;
}

static void aud_interrupt(struct engine_audio *a);

static void cap_interrupt(struct gc573_engine *c)
{
	uint32_t status = cap_read(c, 0x10), dma_status;

	if (!(status & 0x22))
		return;
	if (status & 0x20) {
		struct engine_audio *audio = c->audio;

		if (audio)
			aud_interrupt(audio);
		else
			gc573_write32(c->hw, 0x10, 0x20);
	}
	if (!(status & 2))
		return;
	c->irq = status;
	c->dma_status = dma_status = cap_read(c, 0x300);
	c->dma_control = cap_read(c, 0x304);
	gc573_write32(c->hw, 0x10, 2);
	c->interrupts++;
	if (c->ring_active) {
		unsigned int completed, i;

		pthread_mutex_lock(&c->engine_lock);
		completed = gc573_dma_ring_complete(&c->ring, dma_status & 7);
		for (i = 0; i < 4; i++)
			if (completed & BIT(i))
				complete(&c->ring_done[i]);
		pthread_mutex_unlock(&c->engine_lock);
	} else if ((dma_status & 7) == c->slot + 1) {
		c->complete = 1;
		complete(&c->done);
	}
}

/* Each wake drains the eventfd counter and runs the handler once: the
 * handler reads the latest DMA status, and the ring logic accounts for
 * several completions reported by one interrupt.
 */
static void *cap_irq_thread(void *opaque)
{
	struct gc573_engine *c = opaque;
	struct pollfd fds[2] = {
		{ .fd = c->irq_fd, .events = POLLIN },
		{ .fd = c->irq_stop_fd, .events = POLLIN },
	};
	uint64_t count;

	for (;;) {
		if (poll(fds, 2, -1) < 0) {
			if (errno == EINTR)
				continue;
			gc573_log(LOG_ERR, "Interrupt poll failed: %s", strerror(errno));
			break;
		}
		if (fds[1].revents)
			break;
		if (!(fds[0].revents & POLLIN)) {
			gc573_log(LOG_ERR, "Interrupt eventfd failed (revents 0x%x)",
				  fds[0].revents);
			break;
		}
		if (read(c->irq_fd, &count, sizeof(count)) != sizeof(count))
			continue;
		pthread_mutex_lock(&c->irq_mutex);
		cap_interrupt(c);
		pthread_mutex_unlock(&c->irq_mutex);
	}
	return NULL;
}

static unsigned int cap_max_fps(struct gc573_engine *c, unsigned int width,
    unsigned int height)
{
	/* Only the scaled HDMI profile lets the source send 2560x1440. */
	if (width == 2560 && height == 1440 && !c->native_1440p)
		return 0;
	return gc573_capture_profile_max_fps(width, height, c->pcie_bandwidth,
		c->experimental_144hz);
}

static bool cap_input_matches(struct gc573_engine *c)
{
	uint32_t period = cap_read(c, 0x1010);

	return (!c->io.ready || c->io.ready(c->io.ctx)) &&
		c->width <= c->input_width && c->height <= c->input_height &&
		(cap_read(c, 0x1004) & 1) && cap_input_width(c) == c->input_width &&
		cap_read(c, 0x100c) == c->input_height &&
		gc573_input_period_supported(c->input_width, c->input_height, period,
			c->experimental_144hz);
}

/* Called with the stream idle, before any DMA is armed. */
static void cap_layout(struct gc573_engine *c)
{
	unsigned int i, bank, off, size, n = 0;

	c->frame_bytes = gc573_mode_bytes(c->width, c->height);
	for (i = 0; i < c->allocated; i++)
		memset(c->banks[i].cpu, 0xa5, BANK_BYTES);
	for (bank = 0; bank < DMA_BANKS; bank++) {
		n = 0;
		for (off = 0; off < c->frame_bytes; off += size) {
			uint64_t address = c->banks[bank].iova + off;

			size = c->frame_bytes - off < 4096U ? c->frame_bytes - off : 4096U;
			c->desc[bank * DESC_BANK_ENTRIES + n++] = (struct gc573_descriptor) {
				htole32(lower_32_bits(address)), htole32(upper_32_bits(address)),
				htole32(size / 4), htole32(0x80008000),
			};
		}
	}
	c->completed_bank = 0;
	c->pending = false;
	c->descriptors = n;
	cap_write(c, 0x1020, 0);
	cap_write(c, 0x1024, c->input_width);
	cap_write(c, 0x1028, 0);
	cap_write(c, 0x102c, c->input_height);
	dma_wmb();
}

static int cap_irq_request(struct gc573_engine *c)
{
	struct sched_param param = { .sched_priority = 50 };
	struct rlimit limit;
	int fd = c->hw->ops->irq_enable(c->hw);

	if (fd < 0)
		return -ENODEV;
	c->irq_fd = fd;
	c->vectors = 1;
	c->irq_stop_fd = eventfd(0, EFD_CLOEXEC);
	if (c->irq_stop_fd < 0)
		return -EBUSY;
	if (pthread_create(&c->irq_thread, NULL, cap_irq_thread, c)) {
		close(c->irq_stop_fd);
		c->irq_stop_fd = -1;
		return -EBUSY;
	}
	if (param.sched_priority > sched_get_priority_max(SCHED_FIFO))
		param.sched_priority = sched_get_priority_max(SCHED_FIFO);
	/* Best effort: without CAP_SYS_NICE the priority is bounded by
	 * RLIMIT_RTPRIO, and with neither the thread stays at normal priority.
	 */
	if (pthread_setschedparam(c->irq_thread, SCHED_FIFO, &param) &&
	    !getrlimit(RLIMIT_RTPRIO, &limit) && limit.rlim_cur > 0 &&
	    limit.rlim_cur < (rlim_t)param.sched_priority) {
		param.sched_priority = limit.rlim_cur;
		pthread_setschedparam(c->irq_thread, SCHED_FIFO, &param);
	}
	c->irq_requested = 1;
	return 0;
}

static void cap_irq_free(struct gc573_engine *c)
{
	uint64_t one = 1;

	if (c->irq_requested) {
		if (write(c->irq_stop_fd, &one, sizeof(one)) != sizeof(one))
			gc573_log(LOG_ERR, "Cannot stop the interrupt thread: %s",
				  strerror(errno));
		pthread_join(c->irq_thread, NULL);
		close(c->irq_stop_fd);
		c->irq_requested = 0;
	}
	if (c->vectors) {
		c->hw->ops->irq_disable(c->hw);
		c->vectors = 0;
	}
}

static int cap_prepare(struct gc573_engine *c)
{
	unsigned int i;
	int ret;

	if (cap_read(c, 0) != 0x20201015 || cap_read(c, 0x64) != 0x57300102)
		return -ENODEV;
	if (cap_read(c, 0x1c) || cap_read(c, 0x304) || (cap_read(c, 8) & 0x22) ||
	    (cap_read(c, 0x1000) & 1))
		return -EBUSY;
	c->width = cap_input_width(c);
	c->height = cap_read(c, 0x100c);
	/* Register an idle device even while the prepared HDMI input is absent.
	 * DMA remains gated by cap_input_matches() on every transfer.
	 */
	if (!gc573_mode_supported(c->width, c->height)) {
		c->width = 1920;
		c->height = 1080;
	}
	c->input_width = c->width;
	c->input_height = c->height;
	c->fps = 60;
	c->pcie_bandwidth = c->hw->ops->bandwidth_mbps(c->hw);
	/* The previous stream's reset can briefly deassert DDR readiness. */
	for (i = 0; i < 50 && !(cap_read(c, 0x107c) & 1); i++)
		msleep(10);
	if (!(cap_read(c, 0x107c) & 1))
		return -ETIMEDOUT;
	if (cap_reset(c))
		return -ETIMEDOUT;
	c->frame = calloc(1, FRAME_BYTES);
	if (!c->frame)
		return -ENOMEM;
	ret = c->hw->ops->dma_alloc(c->hw, DESC_BYTES, &c->desc_dma);
	if (ret)
		return ret;
	c->desc = c->desc_dma.cpu;
	/* Every per-slot list must start on its own 64 KiB boundary. */
	if (c->desc_dma.iova & (CHUNK_BYTES - 1))
		return -EIO;
	for (i = 0; i < DMA_BANKS; i++) {
		ret = c->hw->ops->dma_alloc(c->hw, BANK_BYTES, &c->banks[i]);
		if (ret)
			return ret;
		c->allocated++;
		memset(c->banks[i].cpu, 0xa5, BANK_BYTES);
	}
	cap_layout(c);
	cap_write(c, 0x1040, cap_read(c, 0x1040) & ~0x8002fU);
	cap_write(c, 0x1088, 0);
	cap_write(c, 0x1000, 0x200);
	cap_write(c, 0x10, cap_read(c, 0x10) & 3);
	dma_wmb();
	cap_write(c, 0x308, lower_32_bits(c->desc_dma.iova));
	cap_write(c, 0x30c, upper_32_bits(c->desc_dma.iova));
	cap_write(c, 0x310, c->descriptors);
	reinit_completion(&c->done);
	for (i = 0; i < 4; i++)
		reinit_completion(&c->ring_done[i]);
	return cap_irq_request(c);
}

static uint64_t cap_slot_address(struct gc573_engine *c, unsigned int slot)
{
	return c->desc_dma.iova + (slot % DMA_BANKS) * DESC_BANK_ENTRIES *
		sizeof(struct gc573_descriptor);
}

static int cap_enable(struct gc573_engine *c)
{
	unsigned int slot, timer_period;
	struct gc573_scaler_result scaler;
	int scaler_error;
	const struct gc573_block_io scaler_io = {
		.ctx = c, .read = cap_led_read, .write = cap_led_write,
		.sleep_ms = cap_led_sleep,
	};
	/* Recheck after a link retrain, before arming any large-frame DMA. */
	c->pcie_bandwidth = c->hw->ops->bandwidth_mbps(c->hw);
	if (c->fps > cap_max_fps(c, c->width, c->height))
		return -EOPNOTSUPP;

	scaler_error = gc573_scaler_configure(&scaler_io, &scaler,
		c->input_width, c->input_height, c->width, c->height);
	pthread_mutex_lock(&c->status_lock);
	c->scaler = scaler;
	c->scaler_error = scaler_error;
	pthread_mutex_unlock(&c->status_lock);
	if (scaler_error)
		return scaler_error;
	c->video_control = 0x200 | (scaler.enabled ? 0x80 : 0);
	c->next_frame_ns = 0;
	c->pending = false;
	c->ring_started = 0;
	pthread_mutex_lock(&c->engine_lock);
	c->ring = (struct gc573_dma_ring){0};
	pthread_mutex_unlock(&c->engine_lock);
	c->ring_active = c->width == 2560 && c->fps > 60;
	for (slot = 0; slot < 4; slot++)
		reinit_completion(&c->ring_done[slot]);
	cap_write(c, 0x1000, c->video_control);
	/* The 148.5 MHz capture timer limits DMA even with control bit5 clear.
	 * Reset leaves 2475000 (60 fps); a full queue cannot overcome that cap.
	 * Keep the established 60 fps timer for the paced low-rate path, and
	 * bound the native timer by the source rate and 120 fps. Reapply on
	 * every stream start/recovery because video reset restores the default.
	 */
	timer_period = gc573_capture_timer(c->fps, cap_read(c, 0x1010));
	if (!timer_period)
		return -ENOLINK;
	cap_write(c, 0x103c, timer_period);
	if (cap_read(c, 0x103c) != timer_period)
		return -EIO;
	/* Every hardware slot owns a distinct frame and aligned descriptor list. */
	for (slot = 0; slot < 4; slot++) {
		cap_write(c, 0x308 + slot * 12, lower_32_bits(cap_slot_address(c, slot)));
		cap_write(c, 0x30c + slot * 12, upper_32_bits(cap_slot_address(c, slot)));
		cap_write(c, 0x310 + slot * 12, c->descriptors);
	}
	dma_wmb();
	c->hw->ops->set_master(c->hw, true);
	c->master_cleared = 0;
	c->pending_drained = 0;
	c->started = 1;
	c->streaming = true;
	cap_write(c, 0x10, cap_read(c, 0x10) & 3);
	pthread_mutex_lock(&c->engine_lock);
	cap_write(c, 0x1c, cap_read(c, 0x1c) | 2);
	pthread_mutex_unlock(&c->engine_lock);
	/* Video is enabled by 0x304/0x1000. Global 0x08 bit 1 is audio DMA. */
	return 0;
}

static int cap_arm(struct gc573_engine *c)
{
	uint32_t source_period = cap_read(c, 0x1010);
	unsigned int slot;
	uint64_t now;

	/* Select frames before arming DMA. The FPGA scaler still handles pixels;
	 * unwanted source frames never traverse PCIe or occupy a frame bank.
	 * Arm half a source period before the desired next completion, allowing
	 * the FPGA to choose the next complete frame without a torn snapshot.
	 */
	if (source_period && source_period < 100000000U / c->fps && c->next_frame_ns) {
		uint64_t lead = (uint64_t)source_period * 5;

		now = now_ns();
		if (c->next_frame_ns > now + lead) {
			uint32_t wait_us = (c->next_frame_ns - now - lead) / 1000;

			if (wait_us > 0 && wait_us <= 50000)
				sleep_us(wait_us);
		}
	}
	if (!cap_input_matches(c))
		return -ENOLINK;
	if (c->stopping)
		return -ECANCELED;
	c->complete = 0;
	reinit_completion(&c->done);
	c->slot = slot = (cap_read(c, 0x300) & 7) % 4;
	cap_write(c, 0x308 + slot * 12, lower_32_bits(cap_slot_address(c, slot)));
	cap_write(c, 0x30c + slot * 12, upper_32_bits(cap_slot_address(c, slot)));
	cap_write(c, 0x310 + slot * 12, c->descriptors);
	dma_wmb();
	cap_write(c, 0x304, 1 | BIT(slot + 1));
	cap_write(c, 0x1000, c->video_control | 1);
	c->pending = true;
	return 0;
}

/* Four bounded requests; a completed bank is requeued only after the sink
 * has consumed it. No failed/unknown address is submitted to DMA.
 */
static int cap_ring_transfer(struct gc573_engine *c)
{
	unsigned int slot;

	if (!cap_input_matches(c))
		return -ENOLINK;
	if (c->stopping)
		return -ECANCELED;
	if (!c->ring_started) {
		pthread_mutex_lock(&c->engine_lock);
		c->ring_consume = (cap_read(c, 0x300) & 7) % 4;
		c->ring.next = c->ring_consume;
		c->ring.pending = 15;
		c->ring_started = 1;
		dma_wmb();
		cap_write(c, 0x304, 0x1f);
		cap_write(c, 0x1000, c->video_control | 1);
		pthread_mutex_unlock(&c->engine_lock);
	}
	slot = c->ring_consume;
	c->polls = wait_for_completion_timeout(&c->ring_done[slot], 1500) ? 1 : 0;
	if (c->stopping)
		return -ECANCELED;
	if (!c->polls)
		return cap_input_matches(c) ? -ETIMEDOUT : -ENOLINK;
	dma_rmb();
	c->completed_bank = slot;
	c->ring_consume = (slot + 1) % 4;
	c->complete = 1;
	return 0;
}

static void cap_ring_refill(struct gc573_engine *c)
{
	unsigned int slot = c->completed_bank;

	if (c->stopping || !cap_input_matches(c))
		return;
	pthread_mutex_lock(&c->engine_lock);
	reinit_completion(&c->ring_done[slot]);
	c->ring.pending |= BIT(slot);
	dma_wmb();
	/* Preserve other queued slots and the DMA enable bit. */
	cap_write(c, 0x304, cap_read(c, 0x304) | 1 | BIT(slot + 1));
	pthread_mutex_unlock(&c->engine_lock);
}

static int cap_transfer(struct gc573_engine *c)
{
	uint64_t interval = 1000000000ULL / c->fps, now;
	int ret;

	if (c->ring_active)
		return cap_ring_transfer(c);
	if (!c->pending) {
		ret = cap_arm(c);
		if (ret)
			return ret;
	}
	c->polls = wait_for_completion_timeout(&c->done, 1500) ? 1 : 0;
	if (!c->complete) {
		c->irq = cap_read(c, 0x10);
		c->dma_status = cap_read(c, 0x300);
		c->dma_control = cap_read(c, 0x304);
		if (!cap_input_matches(c))
			return -ENOLINK;
		return -ETIMEDOUT;
	}
	c->pending = false;
	c->completed_bank = c->slot % DMA_BANKS;
	now = now_ns();
	if (!c->next_frame_ns || now > c->next_frame_ns + interval)
		c->next_frame_ns = now;
	c->next_frame_ns += interval;
	dma_rmb();
	return 0;
}

static void cap_copy(struct gc573_engine *c, void *dest)
{
	memcpy(dest, c->banks[c->completed_bank].cpu, c->frame_bytes);
}

static int cap_guard(struct gc573_engine *c)
{
	const unsigned char *bank = c->banks[c->completed_bank].cpu;
	unsigned int i, guard_ok = 1;

	for (i = c->frame_bytes % CHUNK_BYTES; i && i < CHUNK_BYTES; i++)
		if (bank[c->frame_bytes / CHUNK_BYTES * CHUNK_BYTES + i] != 0xa5)
			guard_ok = 0;
	c->guard_ok = guard_ok;
	return guard_ok ? 0 : -EIO;
}

static int cap_once(struct gc573_engine *c)
{
	unsigned int i, changed = 0;
	int ret;

	ret = cap_enable(c);
	if (ret)
		return ret;
	ret = cap_transfer(c);
	cap_stop(c);
	cap_copy(c, c->frame);
	for (i = 0; i < c->frame_bytes; i++)
		changed += ((unsigned char *)c->frame)[i] != 0xa5;
	c->changed_bytes += changed;
	if (cap_guard(c) || !c->pending_drained)
		return -EIO;
	return ret;
}

static void cap_frame_done(struct gc573_engine *c)
{
	const struct gc573_frame frame = {
		.data = c->banks[c->completed_bank].cpu,
		.width = c->width, .height = c->height, .bytes = c->frame_bytes,
		.sequence = c->sequence, .monotonic_ns = now_ns(),
	};

	c->video_sink.frame(c->video_sink.ctx, &frame);
}

static void *cap_worker(void *opaque)
{
	struct gc573_engine *c = opaque;
	int ret;

	while (!c->stopping) {
		ret = cap_transfer(c);
		/* Keep the stream alive across loss of the supported input.
		 * No DMA is armed while geometry is absent or unsupported. Resuming
		 * requires the receiver/FPGA to report the same locked input geometry.
		 */
		if (ret == -ENOLINK && !c->stopping && !cap_stop(c)) {
			if (c->video_sink.source_change)
				c->video_sink.source_change(c->video_sink.ctx);
			c->error = -ENOLINK;
			while (!c->stopping) {
				if ((!c->io.ready || c->io.ready(c->io.ctx)) &&
				    (cap_read(c, 0x1004) & 1) &&
				    gc573_input_supported(cap_input_width(c), cap_read(c, 0x100c))) {
					c->input_width = cap_input_width(c);
					c->input_height = cap_read(c, 0x100c);
					cap_layout(c);
				}
				if (cap_input_matches(c)) {
					ret = cap_enable(c);
					if (!ret)
						ret = cap_transfer(c);
					if (!ret) {
						c->error = 0;
						c->link_recoveries++;
					}
					break;
				}
				msleep(100);
			}
		}
		if (ret || c->stopping || cap_guard(c)) {
			if (!c->stopping) {
				c->error = ret ? ret : -EIO;
				if (c->video_sink.error)
					c->video_sink.error(c->video_sink.ctx, c->error);
			}
			break;
		}
		cap_frame_done(c);
		if (c->ring_active)
			cap_ring_refill(c);
		c->sequence++;
	}
	cap_stop(c);
	return NULL;
}

static int cap_start_streaming(struct gc573_engine *c)
{
	int ret;

	c->stopping = false;
	c->sequence = 0;
	c->error = 0;
	if (gc573_input_supported(cap_input_width(c), cap_read(c, 0x100c))) {
		c->input_width = cap_input_width(c);
		c->input_height = cap_read(c, 0x100c);
	}
	cap_layout(c);
	if (cap_input_matches(c)) {
		ret = cap_enable(c);
		if (ret) {
			c->error = ret;
			return ret;
		}
	}
	ret = -pthread_create(&c->thread, NULL, cap_worker, c);
	if (ret) {
		cap_stop(c);
		return ret;
	}
	c->thread_started = true;
	return 0;
}

static void cap_stop_streaming(struct gc573_engine *c)
{
	unsigned int slot;

	c->stopping = true;
	complete_all(&c->done);
	for (slot = 0; slot < 4; slot++)
		complete_all(&c->ring_done[slot]);
	if (c->thread_started) {
		pthread_join(c->thread, NULL);
		c->thread_started = false;
	}
}

/* ---- Audio engine ----------------------------------------------------- */

static uint32_t aud_read(struct engine_audio *a, unsigned int reg)
{
	return gc573_read32(a->c->hw, reg);
}

static void aud_write(struct engine_audio *a, unsigned int reg, uint32_t value)
{
	gc573_write32(a->c->hw, reg, value);
}

static void aud_disable(struct engine_audio *a)
{
	pthread_mutex_lock(&a->c->engine_lock);
	a->running = false;
	aud_write(a, 8, aud_read(a, 8) & ~2U);
	aud_write(a, 0x1c, aud_read(a, 0x1c) & ~0x20U);
	aud_read(a, 8);
	pthread_mutex_unlock(&a->c->engine_lock);
}

static void aud_close(struct engine_audio *a)
{
	aud_disable(a);
	synchronize_irq(a->c);
	a->stream = NULL;
}

static int aud_prepare(struct engine_audio *a, const struct gc573_audio_sink *sink)
{
	struct gc573_audio_signal signal = { 0 };
	unsigned int i;
	int ret;

	aud_disable(a);
	synchronize_irq(a->c);
	if (a->io.control_lock) a->io.control_lock(a->io.ctx);
	ret = a->io.ready && !a->io.ready(a->io.ctx) ? -ENOLINK :
		gc573_audio_signal_read(&a->io, &signal);
	if (!ret)
		ret = gc573_audio_signal_enable(&a->io, &signal);
	if (a->io.control_unlock) a->io.control_unlock(a->io.ctx);
	pthread_mutex_lock(&a->c->status_lock);
	a->signal = signal;
	pthread_mutex_unlock(&a->c->status_lock);
	a->prepare_error = ret;
	if (ret)
		return ret;
	a->sink = *sink;
	a->stream = &a->sink;
	a->periods = a->nonzero = a->bad_guard = 0;
	for (i = 0; i < 2; i++) {
		memset(a->area[i].cpu, 0, AUDIO_BYTES);
		memset((unsigned char *)a->area[i].cpu + AUDIO_BYTES, 0xa5,
		       AUDIO_ALLOC - AUDIO_BYTES);
	}
	aud_write(a, 0x200, 0); /* 16-bit, two channels. */
	aud_write(a, 0x204, AUDIO_BYTES / 4);
	aud_write(a, 0x21c, 480);
	for (i = 0; i < 2; i++) {
		aud_write(a, 0x208 + 8 * i, lower_32_bits(a->area[i].iova));
		aud_write(a, 0x20c + 8 * i, upper_32_bits(a->area[i].iova));
	}
	aud_write(a, 0x218, 0);
	/* HDMI channel ordering, exact target 16c50 non-0x13 input branch. */
	aud_write(a, 0x2c4, 2);
	aud_write(a, 0x2b4, 0);
	aud_write(a, 0x2b8, 1);
	aud_write(a, 0x2bc, 2);
	aud_write(a, 0x2c0, 3);
	dma_wmb();
	return 0;
}

static void aud_trigger_start(struct engine_audio *a)
{
	pthread_mutex_lock(&a->c->engine_lock);
	a->c->hw->ops->set_master(a->c->hw, true);
	aud_write(a, 0x10, 0x20);
	a->running = true;
	aud_write(a, 0x1c, aud_read(a, 0x1c) | 0x20);
	aud_write(a, 8, aud_read(a, 8) | 2);
	pthread_mutex_unlock(&a->c->engine_lock);
}

static void aud_interrupt(struct engine_audio *a)
{
	const struct gc573_audio_sink *s;
	const unsigned char *area;
	unsigned int slot, i, nonzero = 0;

	if (!a)
		return;
	slot = aud_read(a, 0x14) & 3;
	aud_write(a, 0x10, 0x20);
	s = a->stream;
	if (!a->running || !s || slot < 1 || slot > 2)
		return;
	a->last_slot = slot;
	slot--;
	dma_rmb();
	area = a->area[slot].cpu;
	for (i = AUDIO_BYTES; i < AUDIO_ALLOC; i++)
		if (area[i] != 0xa5) {
			a->bad_guard++;
			aud_disable(a);
			if (s->error)
				s->error(s->ctx, -EIO);
			return;
		}
	for (i = 0; i < AUDIO_BYTES; i++)
		nonzero += !!area[i];
	a->nonzero += nonzero;
	a->periods++;
	s->period(s->ctx, (const int16_t *)area, AUDIO_FRAMES);
}

static struct engine_audio *aud_create(struct gc573_engine *c, int *error)
{
	struct engine_audio *a = calloc(1, sizeof(*a));
	unsigned int i;
	int ret;

	if (!a) {
		*error = -ENOMEM;
		return NULL;
	}
	a->c = c;
	a->io = c->io;
	for (i = 0; i < 2; i++) {
		ret = c->hw->ops->dma_alloc(c->hw, AUDIO_ALLOC, &a->area[i]);
		if (ret)
			goto fail;
		a->allocated++;
	}
	return a;
fail:
	for (i = 0; i < a->allocated; i++)
		c->hw->ops->dma_free(c->hw, &a->area[i]);
	free(a);
	*error = ret;
	return NULL;
}

static bool aud_destroy(struct engine_audio *a)
{
	struct gc573_engine *c;
	unsigned int i;
	bool drained;

	if (!a)
		return true;
	c = a->c;
	aud_disable(a);
	synchronize_irq(c);
	a->stream = NULL;
	/* Capture teardown has disabled the video engine before calling us. */
	c->hw->ops->set_master(c->hw, false);
	drained = c->hw->ops->wait_pending(c->hw);
	msleep(30);
	for (i = 0; i < a->allocated; i++)
		if (drained)
			c->hw->ops->dma_free(c->hw, &a->area[i]);
	if (!drained)
		gc573_log(LOG_ERR, "Retaining audio DMA buffers: PCI drain failed");
	free(a);
	return drained;
}

/* ---- Source operations ------------------------------------------------ */

static unsigned int src_max_fps(void *ctx, unsigned int width, unsigned int height)
{
	struct gc573_engine *c = ctx;

	return c->registered ? cap_max_fps(c, width, height) : 0;
}

/* What G_FMT and G_PARM report: the configured size, and the input rate
 * when it matches, else the configured rate cap.
 */
static void src_preferred(void *ctx, unsigned int *width, unsigned int *height,
			  unsigned int *fps)
{
	struct gc573_engine *c = ctx;
	uint32_t period;

	pthread_mutex_lock(&c->video_mutex);
	if (!c->registered || !c->fps) {
		*width = 1920;
		*height = 1080;
		*fps = 60;
	} else {
		period = cap_read(c, 0x1010);
		*width = c->width;
		*height = c->height;
		*fps = cap_input_matches(c) && period >= 100000000U / c->fps ?
			(100000000U + period / 2) / period : c->fps;
	}
	pthread_mutex_unlock(&c->video_mutex);
}

static int src_video_start(void *ctx, unsigned int width, unsigned int height,
			   unsigned int fps, const struct gc573_video_sink *sink)
{
	struct gc573_engine *c = ctx;
	unsigned int maximum;
	int ret;

	if (!sink || !sink->frame)
		return -EINVAL;
	pthread_mutex_lock(&c->video_mutex);
	if (!c->registered) {
		ret = -ENODEV;
		goto out;
	}
	if (c->video_active) {
		ret = -EBUSY;
		goto out;
	}
	if (!gc573_mode_supported(width, height) &&
	    !(width == 2560 && height == 1440 && cap_max_fps(c, 2560, 1440))) {
		ret = -EINVAL;
		goto out;
	}
	/* S_FMT */
	c->width = width;
	c->height = height;
	c->frame_bytes = gc573_mode_bytes(width, height);
	maximum = cap_max_fps(c, width, height);
	if (c->fps > maximum)
		c->fps = maximum;
	/* S_PARM: quantize to a supported whole-fps cap. */
	if (!maximum) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	c->fps = gc573_capture_rate(fps ? fps : 60, maximum);
	/* STREAMON */
	c->video_sink = *sink;
	ret = cap_start_streaming(c);
	if (!ret)
		c->video_active = true;
out:
	pthread_mutex_unlock(&c->video_mutex);
	return ret;
}

static void src_video_stop(void *ctx)
{
	struct gc573_engine *c = ctx;

	pthread_mutex_lock(&c->video_mutex);
	if (c->video_active) {
		cap_stop_streaming(c);
		c->video_active = false;
	}
	pthread_mutex_unlock(&c->video_mutex);
}

static int src_audio_start(void *ctx, const struct gc573_audio_sink *sink)
{
	struct gc573_engine *c = ctx;
	struct engine_audio *a;
	int ret = 0;

	if (!sink || !sink->period)
		return -EINVAL;
	pthread_mutex_lock(&c->audio_mutex);
	a = c->audio;
	if (!a)
		ret = -ENODEV;
	else if (a->opened)
		ret = -EBUSY;
	if (ret)
		goto out;
	a->opened = true;
	ret = aud_prepare(a, sink);
	if (ret) {
		aud_close(a);
		a->opened = false;
		goto out;
	}
	aud_trigger_start(a);
out:
	pthread_mutex_unlock(&c->audio_mutex);
	return ret;
}

static void src_audio_stop(void *ctx)
{
	struct gc573_engine *c = ctx;
	struct engine_audio *a;

	pthread_mutex_lock(&c->audio_mutex);
	a = c->audio;
	if (a && a->opened) {
		aud_disable(a);
		aud_close(a);
		a->opened = false;
	}
	pthread_mutex_unlock(&c->audio_mutex);
}

static const struct gc573_source_ops engine_source_ops = {
	.max_fps = src_max_fps, .preferred = src_preferred,
	.video_start = src_video_start, .video_stop = src_video_stop,
	.audio_start = src_audio_start, .audio_stop = src_audio_stop,
};

struct gc573_source gc573_engine_source(struct gc573_engine *c)
{
	return (struct gc573_source) { .ctx = c, .ops = &engine_source_ops };
}

/* ---- Lifecycle -------------------------------------------------------- */

int gc573_engine_led(struct gc573_engine *c, unsigned int mode, unsigned int color,
		     unsigned int brightness)
{
	unsigned int old_mode, old_color, old_brightness;
	int ret;

	if (!c || !c->registered)
		return -ENODEV;
	if (mode > 2 || color > 0xffffff || brightness > 100)
		return -EINVAL;
	pthread_mutex_lock(&c->led_mutex);
	old_mode = c->led_mode;
	old_color = c->led_color;
	old_brightness = c->led_brightness;
	c->led_mode = mode;
	c->led_color = color;
	c->led_brightness = brightness;
	cap_rgb_locked(c);
	ret = c->led_error;
	if (ret) {
		c->led_mode = old_mode;
		c->led_color = old_color;
		c->led_brightness = old_brightness;
	}
	pthread_mutex_unlock(&c->led_mutex);
	return ret;
}

struct gc573_engine *gc573_engine_create(struct gc573_hw *hw,
	const struct gc573_block_io *io, bool stream, bool native_1440p,
	bool experimental_144hz)
{
	struct gc573_engine *c = calloc(1, sizeof(*c));
	unsigned int i;

	if (!c)
		return NULL;
	c->hw = hw;
	c->io = *io;
	c->native_1440p = native_1440p;
	c->experimental_144hz = experimental_144hz;
	c->irq_fd = c->irq_stop_fd = -1;
	pthread_mutex_init(&c->engine_lock, NULL);
	pthread_mutex_init(&c->led_mutex, NULL);
	pthread_mutex_init(&c->led_wake_mutex, NULL);
	cond_init(&c->led_wake);
	pthread_mutex_init(&c->irq_mutex, NULL);
	pthread_mutex_init(&c->video_mutex, NULL);
	pthread_mutex_init(&c->audio_mutex, NULL);
	pthread_mutex_init(&c->status_lock, NULL);
	init_completion(&c->done);
	for (i = 0; i < 4; i++)
		init_completion(&c->ring_done[i]);
	c->led_color = 0xffffff;
	c->led_brightness = 100;
	c->error = cap_prepare(c);
	if (c->error)
		return c;
	c->audio_signal_error = io->ready && !io->ready(io->ctx) ? -ENOLINK :
		gc573_audio_signal_read(io, &c->audio_signal);
	if (!c->audio_signal_error)
		c->audio_signal_error = gc573_audio_signal_enable(io, &c->audio_signal);
	if (!c->error) {
		if (stream)
			c->registered = true;
		else
			c->error = cap_once(c);
	}
	if (!c->error && stream)
		c->audio = aud_create(c, &c->audio_error);
	if (!c->error && !c->led_error) {
		if (pthread_create(&c->led_thread, NULL, cap_led_keepalive, c))
			gc573_log(LOG_WARNING, "Cannot start the RGB keepalive thread");
		else
			c->led_thread_started = true;
	}
	return c;
}

bool gc573_engine_registered(struct gc573_engine *c)
{
	return c && c->registered && !c->error;
}

int gc573_engine_error(struct gc573_engine *c)
{
	return c ? c->error : -ENOMEM;
}

void gc573_engine_destroy(struct gc573_engine *c)
{
	struct engine_audio *audio;
	unsigned int i;
	bool leak;

	if (!c)
		return;
	if (c->led_thread_started) {
		pthread_mutex_lock(&c->led_wake_mutex);
		c->led_stop = true;
		pthread_cond_signal(&c->led_wake);
		pthread_mutex_unlock(&c->led_wake_mutex);
		pthread_join(c->led_thread, NULL);
	}
	/* Stop a video stream still running; no further source calls are
	 * allowed. A running audio stream is stopped by aud_destroy().
	 */
	if (c->registered)
		src_video_stop(c);
	if (c->started && !c->master_cleared)
		cap_stop(c);
	audio = c->audio;
	if (audio) {
		/* Detach the IRQ callback and wait for any old pointer users. */
		c->audio = NULL;
		synchronize_irq(c);
		c->pending_drained = aud_destroy(audio);
		c->master_cleared = 1;
	}
	cap_irq_free(c);
	leak = c->started && !c->pending_drained;
	if (leak) {
		gc573_log(LOG_ERR, "Retaining DMA buffers: PCI transactions did not drain");
	} else {
		for (i = 0; i < c->allocated; i++)
			c->hw->ops->dma_free(c->hw, &c->banks[i]);
		if (c->desc)
			c->hw->ops->dma_free(c->hw, &c->desc_dma);
	}
	free(c->frame);
	for (i = 0; i < 4; i++)
		destroy_completion(&c->ring_done[i]);
	destroy_completion(&c->done);
	pthread_mutex_destroy(&c->status_lock);
	pthread_mutex_destroy(&c->audio_mutex);
	pthread_mutex_destroy(&c->video_mutex);
	pthread_mutex_destroy(&c->irq_mutex);
	pthread_cond_destroy(&c->led_wake);
	pthread_mutex_destroy(&c->led_wake_mutex);
	pthread_mutex_destroy(&c->led_mutex);
	pthread_mutex_destroy(&c->engine_lock);
	free(c);
}

long gc573_engine_frame(struct gc573_engine *c, void *buffer, size_t size)
{
	size_t count;

	if (!c || c->registered || !c->started || !c->frame)
		return -ENODATA;
	count = size < c->frame_bytes ? size : c->frame_bytes;
	memcpy(buffer, c->frame, count);
	return count;
}

/* ---- Status ----------------------------------------------------------- */

/* "aa bb cc". */
static void print_hex(FILE *out, const unsigned char *bytes, size_t count)
{
	size_t i;

	for (i = 0; i < count; i++)
		fprintf(out, i ? " %02x" : "%02x", bytes[i]);
}

static void aud_status(struct engine_audio *a, FILE *out)
{
	struct gc573_audio_signal signal;

	if (!a) {
		fprintf(out, "audio_registered=0\n");
		return;
	}
	pthread_mutex_lock(&a->c->status_lock);
	signal = a->signal;
	pthread_mutex_unlock(&a->c->status_lock);
	fprintf(out,
		"audio_registered=1\naudio_running=%u\naudio_periods=%u\naudio_nonzero_bytes=%u\n"
		"audio_guard_errors=%u\naudio_last_slot=%u\naudio_prepare_error=%d\n"
		"audio_prepared_valid=%u\naudio_prepared_status=",
		(unsigned int)a->running, a->periods, a->nonzero,
		a->bad_guard, a->last_slot, a->prepare_error, signal.valid);
	print_hex(out, signal.status, 16);
	fprintf(out, "\naudio_prepared_controls=");
	print_hex(out, signal.controls, 16);
	fprintf(out, "\naudio_prepared_output=0x%02x\n", signal.output);
}

void gc573_engine_status(struct gc573_engine *c, FILE *out)
{
	struct gc573_led_result led;
	struct gc573_scaler_result scaler;
	unsigned int led_mode, led_color, led_brightness;
	int led_error, scaler_error;

	if (!c) {
		fprintf(out, "capture_error=%d\n", -ENOMEM);
		return;
	}
	pthread_mutex_lock(&c->led_mutex);
	led = c->led;
	led_error = c->led_error;
	led_mode = c->led_mode;
	led_color = c->led_color;
	led_brightness = c->led_brightness;
	pthread_mutex_unlock(&c->led_mutex);
	pthread_mutex_lock(&c->status_lock);
	scaler = c->scaler;
	scaler_error = c->scaler_error;
	pthread_mutex_unlock(&c->status_lock);
	{
		uint32_t valid = cap_read(c, 0x1004) & 1, period = cap_read(c, 0x1010);
		uint32_t width = cap_input_width(c) & 0xffff, height = cap_read(c, 0x100c) & 0xffff;

		fprintf(out,
			"input_present=%u\ninput_width=%u\ninput_height=%u\ninput_fps_milli=%llu\n"
			"rgb_mode=%u\nrgb_color=%u\nrgb_brightness=%u\n",
			valid, valid ? width : 0, valid ? height : 0,
			valid && period ? 100000000000ULL / period : 0ULL,
			led_mode, led_color, led_brightness);
	}
	fprintf(out, "audio_signal_error=%d\naudio_signal_valid=%u\naudio_status=",
		c->audio_signal_error, c->audio_signal.valid);
	print_hex(out, c->audio_signal.status, 16);
	fprintf(out, "\naudio_clock=");
	print_hex(out, c->audio_signal.clock, 5);
	fprintf(out, "\naudio_controls=");
	print_hex(out, c->audio_signal.controls, 16);
	fprintf(out, "\naudio_output=0x%02x\n", c->audio_signal.output);
	fprintf(out,
		"led_error=%d\nled_rgb_complete=%u\n"
		"led_controls_verified=%u\nled_commands_written=%u\n"
		"led_divider=0x%08x\nled_enabled=0x%08x\n"
		"led_live_divider=0x%08x\nled_live_enabled=0x%08x\n",
		led_error, led.complete, led.controls_verified,
		led.commands_written, led.divider, led.after,
		cap_read(c, 0x800), cap_read(c, 0x804));
	fprintf(out,
		"led_keepalive_checks=%u\nled_observed_divider=0x%08x\n"
		"led_observed_enabled=0x%08x\n",
		c->led_checks, c->led_observed_divider, c->led_observed_enabled);
	aud_status(c->audio, out);
	fprintf(out, "audio_error=%d\n", c->audio_error);
	fprintf(out,
		"capture_pcie_mbps=%u\ncapture_native_1440p120=%u\ncapture_experimental_144hz=%u\n",
		c->pcie_bandwidth, cap_max_fps(c, 2560, 1440) >= 120, c->experimental_144hz);
	fprintf(out,
		"capture_width=%u\ncapture_height=%u\ncapture_fps_limit=%u\ncapture_timer_period=%u\n"
		"capture_scaler_error=%d\ncapture_scaler_enabled=%u\ncapture_scaler_verified=%u\n"
		"capture_scaler_last_reg=0x%x\ncapture_scaler_expected=0x%x\ncapture_scaler_observed=0x%x\n",
		c->width, c->height, c->fps, cap_read(c, 0x103c), scaler_error, scaler.enabled,
		scaler.verified, scaler.last_reg, scaler.expected, scaler.observed);
	fprintf(out, "capture_video_registered=%u\ncapture_streaming=%u\ncapture_link_recoveries=%u\ncapture_frames=%u\ncapture_interrupts=%u\n",
		c->registered, (unsigned int)c->streaming, c->link_recoveries, c->sequence,
		c->interrupts);
	fprintf(out,
		"capture_error=%d\ncapture_started=%u\ncapture_complete=%u\n"
		"capture_irq=0x%08x\ncapture_dma_status=0x%08x\ncapture_dma_control=0x%08x\n"
		"capture_wait_completed=%u\ncapture_changed_bytes=%u\ncapture_guard_ok=%u\n"
		"capture_master_cleared=%u\ncapture_pending_drained=%u\ncapture_writes=%u\n",
		c->error, c->started, c->complete, c->irq, c->dma_status, c->dma_control,
		c->polls, c->changed_bytes, c->guard_ok, c->master_cleared, c->pending_drained,
		c->writes);
}
