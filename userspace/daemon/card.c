// SPDX-License-Identifier: GPL-2.0-only
/* One load of the card: register callbacks for the shared protocol code, the
 * selected diagnostic, or the capture engine with its background HDMI worker.
 * PCI ownership (identity, BAR0 layout, memory decoding) belongs to vfio.c.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <time.h>
#include <sys/resource.h>
#include "card.h"
#include "gc573_modes.h"

#define GC573_I2C_BASE 0x120
#define GC573_PCI_COMMAND_MASTER 0x4
/* A READ START and its first status sample normally complete within a few
 * microseconds. Beyond this, a short I2C transaction may have finished
 * unobserved (see gc573_block_start_read()).
 */
#define GC573_START_READ_TRUSTED_US 100
#define GC573_START_READ_WARN_NS (10ULL * 1000000000ULL)

static uint64_t gc573_now_ns(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return (uint64_t)now.tv_sec * 1000000000ULL + (uint64_t)now.tv_nsec;
}

static void gc573_sleep_ns(uint64_t ns)
{
	uint64_t deadline = gc573_now_ns() + ns;
	struct timespec until = {
		.tv_sec = deadline / 1000000000ULL,
		.tv_nsec = deadline % 1000000000ULL,
	};

	while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &until, NULL) == EINTR)
		;
}

static unsigned long gc573_time_ms(void *ctx)
{
	(void)ctx;
	return gc573_now_ns() / 1000000ULL;
}

static void gc573_sleep_ms(void *ctx, unsigned int milliseconds)
{
	(void)ctx;
	gc573_sleep_ns((uint64_t)milliseconds * 1000000ULL);
}

static unsigned int gc573_block_read(void *ctx, unsigned int offset)
{
	struct gc573_card *card = ctx;

	return card->hw->ops->read32(card->hw, offset);
}

static void gc573_block_write(void *ctx, unsigned int offset, unsigned int value)
{
	struct gc573_card *card = ctx;

	card->hw->ops->write32(card->hw, offset, value);
	__atomic_add_fetch(&card->mmio_writes, 1, __ATOMIC_RELAXED);
}

/* SCHED_FIFO priority for the START/sample pair, or 0 when this process may
 * not use SCHED_FIFO. Decided once by trying it.
 */
static pthread_once_t gc573_fifo_once = PTHREAD_ONCE_INIT;
static int gc573_fifo_priority;

static int gc573_fifo_try(int priority)
{
	struct sched_param saved, fifo = { .sched_priority = priority };
	pthread_t self = pthread_self();
	int policy;

	if (priority <= 0 || pthread_getschedparam(self, &policy, &saved))
		return 0;
	if (pthread_setschedparam(self, SCHED_FIFO, &fifo))
		return 0;
	pthread_setschedparam(self, policy, &saved);
	return 1;
}

static void gc573_fifo_probe(void)
{
	int maximum = sched_get_priority_max(SCHED_FIFO);
	struct rlimit limit;

	if (gc573_fifo_try(maximum)) {
		gc573_fifo_priority = maximum;
	} else if (!getrlimit(RLIMIT_RTPRIO, &limit) && limit.rlim_cur > 0 &&
		   gc573_fifo_try(limit.rlim_cur < (rlim_t)maximum ? (int)limit.rlim_cur : maximum)) {
		gc573_fifo_priority = limit.rlim_cur < (rlim_t)maximum ? (int)limit.rlim_cur : maximum;
	} else {
		gc573_fifo_priority = 0;
		gc573_log(LOG_INFO, "SCHED_FIFO unavailable; block I2C read starts run at normal priority");
	}
}

/* Record the time between READ START and its first status sample. */
static void gc573_start_read_account(struct gc573_card *card, uint64_t gap_ns,
				     unsigned int status)
{
	static uint64_t last_warning;
	unsigned int gap_us = gap_ns / 1000 > 0xffffffffULL ? 0xffffffffU : gap_ns / 1000;
	unsigned int max = __atomic_load_n(&card->start_read_max_us, __ATOMIC_RELAXED);
	uint64_t now, last;

	while (gap_us > max &&
	       !__atomic_compare_exchange_n(&card->start_read_max_us, &max, gap_us, false,
					    __ATOMIC_RELAXED, __ATOMIC_RELAXED))
		;
	if (gap_us <= GC573_START_READ_TRUSTED_US)
		return;
	__atomic_add_fetch(&card->start_read_late, 1, __ATOMIC_RELAXED);
	if (!(status & GC573_BLOCK_READ_DONE) || status == 0xeeeeeeee || status == 0xffffffff)
		return;
	now = gc573_now_ns();
	last = __atomic_load_n(&last_warning, __ATOMIC_RELAXED);
	if (last && now - last < GC573_START_READ_WARN_NS)
		return;
	if (!__atomic_compare_exchange_n(&last_warning, &last, now, false,
					 __ATOMIC_RELAXED, __ATOMIC_RELAXED))
		return;
	gc573_log(LOG_WARNING,
		  "Block I2C read start sampled %u us after START with completion already set; a busy interval may have been missed",
		  gap_us);
}

static unsigned int gc573_block_start_read(void *ctx)
{
	struct gc573_card *card = ctx;
	struct sched_param saved, fifo;
	pthread_t self = pthread_self();
	unsigned int status;
	uint64_t start, end;
	int policy, raised = 0;

	/* Only two MMIO accesses are protected, never the sleeping completion poll.
	 * Otherwise an interrupt/preemption between START and the first sample can
	 * hide the entire busy interval and leave a fresh result looking stale.
	 * Interrupts cannot be disabled here: SCHED_FIFO keeps other threads off
	 * the CPU, and the measured gap shows when that was not enough.
	 */
	pthread_once(&gc573_fifo_once, gc573_fifo_probe);
	if (gc573_fifo_priority && !pthread_getschedparam(self, &policy, &saved) &&
	    !(policy == SCHED_FIFO && saved.sched_priority >= gc573_fifo_priority)) {
		fifo.sched_priority = gc573_fifo_priority;
		raised = !pthread_setschedparam(self, SCHED_FIFO, &fifo);
	}
	start = gc573_now_ns();
	card->hw->ops->write32(card->hw, GC573_BLOCK_COMMAND, 0x08);
	status = card->hw->ops->read32(card->hw, GC573_BLOCK_STATUS);
	end = gc573_now_ns();
	if (raised)
		pthread_setschedparam(self, policy, &saved);
	__atomic_add_fetch(&card->mmio_writes, 1, __ATOMIC_RELAXED);
	gc573_start_read_account(card, end - start, status);
	return status;
}

/* read_poll_timeout(): sample, test, give up only after a sample taken past
 * the deadline, sleep between samples.
 */
static int gc573_block_poll(struct gc573_card *card,
			    int (*observe)(unsigned int status, unsigned int *saw_clear),
			    unsigned int *status, unsigned int *saw_clear)
{
	uint64_t deadline = gc573_now_ns() + 2000000ULL * 1000ULL;
	unsigned int sample;
	int ret, observed, expired;

	for (;;) {
		expired = gc573_now_ns() > deadline;
		sample = card->hw->ops->read32(card->hw, GC573_BLOCK_STATUS);
		observed = observe(sample, saw_clear);
		if (observed != 0) {
			ret = 0;
			break;
		}
		if (expired) {
			ret = -ETIMEDOUT;
			break;
		}
		gc573_sleep_ns(((50 >> 2) + 1) * 1000ULL);
	}
	*status = sample;
	return ret ? ret : (observed < 0 ? observed : 0);
}

static int gc573_block_wait(void *ctx, unsigned int *status,
			    unsigned int *saw_clear)
{
	return gc573_block_poll(ctx, gc573_block_observe, status, saw_clear);
}

static int gc573_block_wait_write(void *ctx, unsigned int *status,
				  unsigned int *saw_clear)
{
	return gc573_block_poll(ctx, gc573_block_observe_write, status, saw_clear);
}

static int gc573_hdmi_ready(void *ctx)
{
	struct gc573_card *card = ctx;

	return __atomic_load_n(&card->hdmi_ready, __ATOMIC_ACQUIRE);
}

static void gc573_set_ready(struct gc573_card *card, bool ready)
{
	__atomic_store_n(&card->hdmi_ready, ready, __ATOMIC_RELEASE);
}

static void gc573_control_lock(void *ctx)
{ pthread_mutex_lock(&((struct gc573_card *)ctx)->control_mutex); }
static void gc573_control_unlock(void *ctx)
{ pthread_mutex_unlock(&((struct gc573_card *)ctx)->control_mutex); }

/* Called while holding the same control-bus mutex as audio prepare. */
static int gc573_combined_poll(struct gc573_card *card)
{
	struct gc573_passthrough_state *p = &card->external;
	struct gc573_hdmi *h = &card->hdmi;
	const struct gc573_block_io *io = &card->hdmi_io;
	bool experimental_144hz = card->options.experimental_144hz;
	int ret;

	if (card->combined_error) return card->combined_error;
	if (!experimental_144hz) {
		ret = gc573_passthrough_poll(io, p);
		if (ret) goto fail;
		/* Legacy combined mode follows its external monitor's EDID/state. */
		if (!p->stable || p->format_rejected || card->combined_changes != p->changes) {
			gc573_set_ready(card, false);
			card->combined_phase = 0;
			h->video.waiting_link = 0;
			card->combined_changes = p->changes;
		}
		if (!p->stable || p->format_rejected) return 0;
	}
	/* The opt-in input-only profile keeps the resident EDID. HDMI OUT/TX2
	 * need not have a monitor; fresh TX1/receiver/FPGA checks gate capture.
	 */
	switch (card->combined_phase) {
	case 0:
		ret = gc573_splitter_video_internal_profile(io, &h->identity, &h->link,
			&h->video, experimental_144hz);
		if (ret == -EAGAIN) return 0;
		if (gc573_splitter_video_link_wait(&h->video, ret)) return 0;
		if (gc573_splitter_video_format_wait(&h->video, ret)) {
			card->combined_format_waits++;
			return 0;
		}
		if (ret) goto fail;
		card->combined_phase = 1;
		break;
	case 1:
		ret = gc573_receiver_video(io, &h->signal, &h->receiver_video,
			experimental_144hz ? 3 : 2);
		if (gc573_receiver_video_retryable(&h->receiver_video, ret)) return 0;
		if (ret == -EOPNOTSUPP && h->receiver_video.phase == 5 &&
		    h->receiver_video.bank_verified && !h->receiver_video.bank &&
		    h->receiver_video.last.status == GC573_BLOCK_READ_DONE) {
			card->combined_format_waits++;
			return 0;
		}
		if (ret) goto fail;
		card->combined_phase = 2;
		break;
	case 2: {
		unsigned int dual = h->receiver_video.width > 1920 ||
			h->receiver_video.pixel_max_khz > 150000;
		unsigned int packing = dual ? 3 : 0;
		unsigned int mode = io->read(io->ctx, 0x1040);
		unsigned int target = (mode & ~0x20U) | (dual ? 0x20U : 0);
		unsigned int period = io->read(io->ctx, 0x1010);

		/* Match the traced RGB single SDR / dual DDR receiver interface. Do not
		 * change packing while a previous capture transfer is stopping.
		 */
		if ((io->read(io->ctx, 0x1000) & 1) || io->read(io->ctx, 0x304))
			return 0;
		if (mode != target || io->read(io->ctx, 0x1088) != packing) {
			io->write(io->ctx, 0x1040, target);
			io->write(io->ctx, 0x1088, packing);
			if (io->read(io->ctx, 0x1040) != target ||
			    io->read(io->ctx, 0x1088) != packing) {
				ret = -EIO;
				goto fail;
			}
			return 0;
		}
		if (!(io->read(io->ctx, 0x1004) & 1) ||
		    gc573_input_pixels(io->read(io->ctx, 0x1008), packing) != h->receiver_video.width ||
		    io->read(io->ctx, 0x100c) != h->receiver_video.height ||
		    !gc573_input_period_supported(h->receiver_video.width,
			h->receiver_video.height, period, experimental_144hz))
			return 0;
		card->combined_phase = 3;
		card->combined_period = period;
		gc573_set_ready(card, true);
		break;
	}
	case 3: {
		unsigned int period = io->read(io->ctx, 0x1010);
		unsigned int packing = io->read(io->ctx, 0x1088);

		/* Also detect rate-only changes while the external monitor is idle.
		 * Reconfigure TX1/SCDC before capture resumes on the new source mode.
		 */
		if (!(io->read(io->ctx, 0x1004) & 1) ||
		    gc573_input_pixels(io->read(io->ctx, 0x1008), packing) != h->receiver_video.width ||
		    io->read(io->ctx, 0x100c) != h->receiver_video.height ||
		    (experimental_144hz && !gc573_input_period_supported(
			h->receiver_video.width, h->receiver_video.height, period, 1)) ||
		    period < card->combined_period * 9 / 10 ||
		    period > card->combined_period * 11 / 10) {
			gc573_set_ready(card, false);
			card->combined_phase = 0;
			h->video.waiting_link = 0;
		}
		break;
	}
	}
	return 0;
fail:
	gc573_set_ready(card, false);
	return card->combined_error = ret;
}

/* One run of the HDMI worker. Returns the delay before the next run in
 * milliseconds, or 0 when the worker is finished.
 */
static unsigned int gc573_hdmi_work(struct gc573_card *card)
{
	int ret;

	if (card->options.scaled_capture) {
		gc573_control_lock(card);
		/* A cold start finishes the checked HDMI phases 6..13 here,
		 * then enables the scaled profile without reloading.
		 */
		ret = card->options.hdmi_start_phase ?
			gc573_hdmi_prepare_capture(&card->hdmi_io, &card->hdmi) : 1;
		if (ret == 1)
			ret = gc573_combined_poll(card);
		gc573_control_unlock(card);
		if (ret) {
			gc573_log(LOG_ERR, "Scaled capture phase %u stopped: %d",
				  card->combined_phase, ret);
			return 0;
		}
		return 500;
	}
	if (card->options.passthrough_only) {
		ret = gc573_passthrough_poll(&card->hdmi_io, &card->external);
		if (ret) {
			gc573_log(LOG_ERR, "External HDMI phase %u stopped: %d",
				  card->external.phase, ret);
			return 0;
		}
		return 500;
	}
	ret = gc573_hdmi_poll(&card->hdmi_io, &card->hdmi);

	if (ret) {
		gc573_log(LOG_ERR, "HDMI startup stopped at phase %u: %d; capture device remains registered",
			  card->hdmi.phase, ret);
		return 0;
	}
	if (card->hdmi.complete) {
		card->passthrough = card->hdmi.passthrough;
		card->passthrough_error = card->hdmi.passthrough_error;
		/* No further worker I2C accesses after publishing readiness. Audio
		 * prepare may now take exclusive ownership of the shared bus.
		 */
		gc573_set_ready(card, true);
		return 0;
	}
	return card->hdmi.waiting ? 500 : 10;
}

/* Wait MILLISECONDS unless unload asks the worker to stop; true to go on. */
static bool gc573_hdmi_delay(struct gc573_card *card, unsigned int milliseconds)
{
	uint64_t deadline = gc573_now_ns() + (uint64_t)milliseconds * 1000000ULL;
	struct timespec until = {
		.tv_sec = deadline / 1000000000ULL,
		.tv_nsec = deadline % 1000000000ULL,
	};
	bool stop;
	int ret = 0;

	pthread_mutex_lock(&card->hdmi_wake_mutex);
	while (!card->hdmi_stop && !ret)
		ret = pthread_cond_timedwait(&card->hdmi_wake, &card->hdmi_wake_mutex, &until);
	stop = card->hdmi_stop;
	pthread_mutex_unlock(&card->hdmi_wake_mutex);
	return !stop;
}

static void *gc573_hdmi_thread(void *arg)
{
	struct gc573_card *card = arg;
	unsigned int delay = 100;

	while (gc573_hdmi_delay(card, delay)) {
		delay = gc573_hdmi_work(card);
		if (!delay)
			break;
	}
	return NULL;
}

static unsigned char gc573_read_i2c(void *ctx, unsigned int reg)
{
	struct gc573_card *card = ctx;

	return card->hw->ops->read8(card->hw, GC573_I2C_BASE + reg * 4);
}

static void gc573_write_i2c(void *ctx, unsigned int reg, unsigned char value)
{
	struct gc573_card *card = ctx;

	card->hw->ops->write8(card->hw, GC573_I2C_BASE + reg * 4, value);
	__atomic_add_fetch(&card->mmio_writes, 1, __ATOMIC_RELAXED);
}

static int gc573_wait_i2c(void *ctx, unsigned char mask, unsigned char value,
			  unsigned char *status)
{
	struct gc573_card *card = ctx;
	uint64_t deadline = gc573_now_ns() + 20000ULL * 1000ULL;
	unsigned char sample;
	int expired;

	for (;;) {
		expired = gc573_now_ns() > deadline;
		sample = card->hw->ops->read8(card->hw,
			GC573_I2C_BASE + GC573_I2C_COMMAND * 4);
		if ((sample & mask) == value) {
			*status = sample;
			return 0;
		}
		if (expired)
			break;
		gc573_sleep_ns(((10 >> 2) + 1) * 1000ULL);
	}
	*status = sample;
	return -ETIMEDOUT;
}

static void gc573_card_free(struct gc573_card *card)
{
	pthread_cond_destroy(&card->hdmi_wake);
	pthread_mutex_destroy(&card->hdmi_wake_mutex);
	pthread_mutex_destroy(&card->control_mutex);
	free(card);
}

static int gc573_action_count(const struct gc573_options *o)
{
	int count = 0;

#define GC573_COUNT_ACTION(name) count += o->name;
	GC573_ACTIONS(GC573_COUNT_ACTION)
#undef GC573_COUNT_ACTION
	return count;
}

int gc573_card_load(struct gc573_hw *hw, const struct gc573_options *options,
		    struct gc573_card **out)
{
	static const unsigned int access_offsets[] = GC573_ACCESS_OFFSETS;
	struct gc573_options o = *options;
	pthread_condattr_t attributes;
	struct gc573_card *card;
	uint16_t command;
	unsigned int i;
	int ret;

	*out = NULL;
	if (!o.splitter_tx_port)
		o.splitter_tx_port = 1;
	if (o.experimental_144hz && (!o.scaled_capture || !o.capture_video ||
	    (o.hdmi_start_phase && o.hdmi_start_phase != GC573_HDMI_FIRST)))
		return -EINVAL;
	/* Scaled capture may continue a cold start from the phase-6 handoff. */
	if ((o.passthrough_only || o.scaled_capture) && (!o.capture_video ||
	    (o.hdmi_start_phase && (o.passthrough_only || o.hdmi_start_phase != GC573_HDMI_FIRST)) ||
	    (o.passthrough_only && o.scaled_capture)))
		return -EINVAL;
	if (o.hdmi_start_phase && (!o.capture_video || o.hdmi_start_phase < GC573_HDMI_FIRST ||
				   o.hdmi_start_phase >= GC573_HDMI_DONE))
		return -EINVAL;
	if (gc573_action_count(&o) > 1)
		return -EINVAL;
	if (o.read_count > GC573_MAX_READS)
		return -EINVAL;
	for (i = 0; i < o.read_count; i++) {
		if ((o.read_offsets[i] & 3) ||
		    o.read_offsets[i] > GC573_BAR_BYTES - sizeof(uint32_t)) {
			gc573_log(LOG_ERR, "Invalid 32-bit read offset %#x", o.read_offsets[i]);
			return -EINVAL;
		}
	}
	command = hw->ops->initial_command(hw);
	/* Do not take over a possibly running DMA engine from another driver. */
	if (command & GC573_PCI_COMMAND_MASTER) {
		gc573_log(LOG_ERR, "Bus mastering already enabled; refusing takeover");
		return -EBUSY;
	}
	card = calloc(1, sizeof(*card));
	if (!card)
		return -ENOMEM;
	card->hw = hw;
	card->options = o;
	card->initial_command = command;
	pthread_mutex_init(&card->control_mutex, NULL);
	pthread_mutex_init(&card->hdmi_wake_mutex, NULL);
	pthread_condattr_init(&attributes);
	pthread_condattr_setclock(&attributes, CLOCK_MONOTONIC);
	pthread_cond_init(&card->hdmi_wake, &attributes);
	pthread_condattr_destroy(&attributes);
	card->external.scaled = o.scaled_capture;

	/* No implicit BAR sweep: unknown registers may have read side effects. */
	for (i = 0; i < o.read_count; i++)
		card->samples[i] = hw->ops->read32(hw, o.read_offsets[i]);
	if (o.inspect_access) {
		for (i = 0; i < GC573_ACCESS_COUNT; i++) {
			card->access_byte[i] = hw->ops->read8(hw, access_offsets[i]);
			card->access_word[i] = hw->ops->read32(hw, access_offsets[i]);
		}
	}
	if (o.probe_i2c) {
		const struct gc573_i2c_io io = {
			.ctx = card,
			.read = gc573_read_i2c,
			.write = gc573_write_i2c,
			.wait = gc573_wait_i2c,
		};

		/* Restrict first write experiments to the observed FPGA image. */
		if (hw->ops->read32(hw, 0) != GC573_FPGA_ID)
			card->i2c_error = -ENODEV;
		else
			card->i2c_error = gc573_i2c_identify(&io, &card->i2c);
	}
	if (o.restore_capture_profile || o.probe_sink || o.probe_block || o.prepare_gpio ||
	    o.probe_receiver || o.probe_signal || o.probe_write || o.initialize_receiver ||
	    o.calibrate_receiver || o.probe_clock || o.program_timing || o.probe_edid ||
	    o.configure_edid || o.start_input || o.probe_splitter || o.start_splitter ||
	    o.prepare_splitter || o.probe_splitter_clock || o.program_splitter_timing ||
	    o.configure_splitter_map || o.calibrate_splitter_rx || o.setup_splitter_rx ||
	    o.finish_splitter_rx || o.prepare_splitter_tx || o.initialize_splitter_ports ||
	    o.initialize_splitter_tx || o.finish_splitter_tx || o.probe_splitter_link ||
	    o.request_splitter_hpd || o.probe_splitter_edid || o.enable_splitter_edid ||
	    o.activate_splitter_port1 || o.measure_splitter_video || o.configure_splitter_video ||
	    o.output_splitter_video || o.probe_receiver_video || o.output_receiver_video) {
		const struct gc573_block_io io = {
			.ctx = card,
			.read = gc573_block_read,
			.write = gc573_block_write,
			.start_read = gc573_block_start_read,
			.wait = gc573_block_wait,
			.sleep_ms = gc573_sleep_ms,
			.wait_write = gc573_block_wait_write,
			.time_ms = gc573_time_ms,
		};

		if (o.restore_capture_profile) {
			struct gc573_passthrough_state *p = &card->external;
			p->error = gc573_splitter_link_status(&io, &p->identity, &p->link);
			if (!p->error) {
				gc573_capture_edid(p->advertised.data);
				p->error = gc573_passthrough_program_edid(&io, p, p->advertised.data);
			}
		} else if (o.probe_sink) {
			card->sink_error = gc573_sink_read(&io, &card->sink);
		} else if (o.probe_receiver_video || o.output_receiver_video) {
			card->receiver_video_error = gc573_receiver_video(&io, &card->signal, &card->receiver_video, o.output_receiver_video);
		} else if (o.measure_splitter_video || o.configure_splitter_video || o.output_splitter_video) {
			card->splitter_video_error = gc573_splitter_video_clock(&io, &card->splitter,
				&card->splitter_link, &card->splitter_video, o.output_splitter_video ? 2 : o.configure_splitter_video, o.splitter_tx_port);
			card->splitter_link_error = card->splitter_video.prerequisite_error;
			card->splitter_error = card->splitter_link.prerequisite_error;
		} else if (o.activate_splitter_port1) {
			card->splitter_hpd_error = gc573_splitter_port_activate(&io, &card->splitter,
				&card->splitter_link, &card->splitter_hpd, o.splitter_tx_port);
			card->splitter_link_error = card->splitter_hpd.prerequisite_error;
			card->splitter_error = card->splitter_link.prerequisite_error;
		} else if (o.enable_splitter_edid) {
			card->splitter_hpd_error = gc573_splitter_edid_enable(&io, &card->splitter,
				&card->splitter_link, &card->splitter_edid, &card->splitter_hpd);
			card->splitter_edid_error = card->splitter_hpd.prerequisite_error;
			card->splitter_link_error = card->splitter_edid.prerequisite_error;
			card->splitter_error = card->splitter_link.prerequisite_error;
		} else if (o.probe_splitter_edid) {
			card->splitter_edid_error = gc573_splitter_edid_read(&io, &card->splitter,
				&card->splitter_link, &card->splitter_edid);
			card->splitter_link_error = card->splitter_edid.prerequisite_error;
			card->splitter_error = card->splitter_link.prerequisite_error;
		} else if (o.request_splitter_hpd) {
			card->splitter_hpd_error = gc573_splitter_input_hpd(&io, &card->splitter,
				&card->splitter_link, &card->splitter_hpd);
			card->splitter_link_error = card->splitter_hpd.prerequisite_error;
			card->splitter_error = card->splitter_link.prerequisite_error;
		} else if (o.probe_splitter_link) {
			card->splitter_link_error = gc573_splitter_link_status(&io, &card->splitter,
				&card->splitter_link);
			card->splitter_error = card->splitter_link.prerequisite_error;
		} else if (o.initialize_splitter_ports || o.initialize_splitter_tx || o.finish_splitter_tx) {
			card->splitter_ports_error = gc573_splitter_tx_ports(&io, &card->splitter,
				&card->splitter_clock, &card->splitter_timing, &card->splitter_map,
				&card->splitter_cal, &card->splitter_setup, &card->splitter_finish,
				&card->splitter_tx, &card->splitter_ports, o.finish_splitter_tx ? 2 : o.initialize_splitter_tx);
			card->splitter_tx_error = card->splitter_ports.prerequisite_error;
			card->splitter_finish_error = card->splitter_tx.prerequisite_error;
			card->splitter_setup_error = card->splitter_finish.prerequisite_error;
			card->splitter_cal_error = card->splitter_setup.prerequisite_error;
			card->splitter_map_error = card->splitter_cal.prerequisite_error;
			card->splitter_timing_error = card->splitter_map.timing_error;
			card->splitter_clock_error = card->splitter_timing.clock_error;
			card->splitter_error = card->splitter_clock.ops.prerequisite_error;
		} else if (o.prepare_splitter_tx) {
			card->splitter_tx_error = gc573_splitter_tx_prepare(&io, &card->splitter,
				&card->splitter_clock, &card->splitter_timing, &card->splitter_map,
				&card->splitter_cal, &card->splitter_setup, &card->splitter_finish,
				&card->splitter_tx);
			card->splitter_finish_error = card->splitter_tx.prerequisite_error;
			card->splitter_setup_error = card->splitter_finish.prerequisite_error;
			card->splitter_cal_error = card->splitter_setup.prerequisite_error;
			card->splitter_map_error = card->splitter_cal.prerequisite_error;
			card->splitter_timing_error = card->splitter_map.timing_error;
			card->splitter_clock_error = card->splitter_timing.clock_error;
			card->splitter_error = card->splitter_clock.ops.prerequisite_error;
		} else if (o.finish_splitter_rx) {
			card->splitter_finish_error = gc573_splitter_finish(&io, &card->splitter,
				&card->splitter_clock, &card->splitter_timing, &card->splitter_map,
				&card->splitter_cal, &card->splitter_setup, &card->splitter_finish);
			card->splitter_setup_error = card->splitter_finish.prerequisite_error;
			card->splitter_cal_error = card->splitter_setup.prerequisite_error;
			card->splitter_map_error = card->splitter_cal.prerequisite_error;
			card->splitter_timing_error = card->splitter_map.timing_error;
			card->splitter_clock_error = card->splitter_timing.clock_error;
			card->splitter_error = card->splitter_clock.ops.prerequisite_error;
		} else if (o.setup_splitter_rx) {
			card->splitter_setup_error = gc573_splitter_setup(&io, &card->splitter,
				&card->splitter_clock, &card->splitter_timing, &card->splitter_map,
				&card->splitter_cal, &card->splitter_setup);
			card->splitter_cal_error = card->splitter_setup.prerequisite_error;
			card->splitter_map_error = card->splitter_cal.prerequisite_error;
			card->splitter_timing_error = card->splitter_map.timing_error;
			card->splitter_clock_error = card->splitter_timing.clock_error;
			card->splitter_error = card->splitter_clock.ops.prerequisite_error;
		} else if (o.calibrate_splitter_rx) {
			card->splitter_cal_error = gc573_splitter_calibrate(&io, &card->splitter,
				&card->splitter_clock, &card->splitter_timing, &card->splitter_map,
				&card->splitter_cal);
			card->splitter_map_error = card->splitter_cal.prerequisite_error;
			card->splitter_timing_error = card->splitter_map.timing_error;
			card->splitter_clock_error = card->splitter_timing.clock_error;
			card->splitter_error = card->splitter_clock.ops.prerequisite_error;
		} else if (o.configure_splitter_map) {
			card->splitter_map_error = gc573_splitter_map(&io, &card->splitter,
				&card->splitter_clock, &card->splitter_timing, &card->splitter_map);
			card->splitter_timing_error = card->splitter_map.timing_error;
			card->splitter_clock_error = card->splitter_timing.clock_error;
			card->splitter_error = card->splitter_clock.ops.prerequisite_error;
		} else if (o.program_splitter_timing) {
			card->splitter_timing_error = gc573_splitter_timing(&io, &card->splitter,
						&card->splitter_clock, &card->splitter_timing);
			card->splitter_clock_error = card->splitter_timing.clock_error;
			card->splitter_error = card->splitter_clock.ops.prerequisite_error;
		} else if (o.probe_splitter_clock) {
			card->splitter_clock_error = gc573_splitter_clock(&io, &card->splitter,
									&card->splitter_clock);
			card->splitter_error = card->splitter_clock.ops.prerequisite_error;
		} else if (o.prepare_splitter) {
			card->splitter_prepare_error = gc573_splitter_prepare(&io, &card->splitter,
									    &card->splitter_prepare);
			card->splitter_error = card->splitter_prepare.prerequisite_error;
		} else if (o.start_splitter) {
			card->splitter_error = gc573_splitter_startup(&io, &card->splitter_start,
								    &card->splitter);
		} else if (o.probe_splitter) {
			card->splitter_error = gc573_splitter_identify(&io, &card->splitter);
		} else if (o.start_input) {
			card->input_error = gc573_receiver_input(&io, &card->signal, &card->clock,
				&card->timing, &card->edid, &card->ddc, &card->input);
			card->signal_error = card->input.post_attempted ? card->input.post_error :
				(card->ddc.post_attempted ? card->ddc.post_error :
				 (card->edid.post_attempted ? card->edid.post_error :
				  (card->timing.post_attempted ? card->timing.post_error :
				   (card->clock.post_attempted ? card->clock.post_error :
				    (card->signal.valid == 0xfff ? 0 : card->input_error)))));
		} else if (o.configure_edid) {
			card->ddc_error = gc573_receiver_ddc(&io, &card->signal, &card->clock,
							   &card->timing, &card->edid, &card->ddc);
			card->edid_error = card->ddc.prerequisite_error;
			card->signal_error = card->ddc.post_attempted ? card->ddc.post_error :
				(card->edid.post_attempted ? card->edid.post_error :
				 (card->timing.post_attempted ? card->timing.post_error :
				  (card->clock.post_attempted ? card->clock.post_error :
				   (card->signal.valid == 0xfff ? 0 : card->ddc_error))));
		} else if (o.probe_edid) {
			card->edid_error = gc573_receiver_edid_read(&io, &card->signal, &card->clock,
								    &card->timing, &card->edid);
			card->timing_error = card->edid.prerequisite_error;
			card->clock_error = card->timing.clock_error;
			card->signal_error = card->edid.post_attempted ? card->edid.post_error :
				(card->timing.post_attempted ? card->timing.post_error :
				 (card->clock.post_attempted ? card->clock.post_error :
				  (card->signal.valid == 0xfff ? 0 : card->clock_error)));
		} else if (o.program_timing) {
			card->timing_error = gc573_receiver_timing(&io, &card->signal,
								 &card->clock, &card->timing);
			card->clock_error = card->timing.clock_error;
			card->signal_error = card->timing.post_attempted ? card->timing.post_error :
				(card->clock.post_attempted ? card->clock.post_error :
				 (card->signal.valid == 0xfff ? 0 : card->clock_error));
		} else if (o.probe_clock) {
			card->clock_error = gc573_receiver_clock(&io, &card->signal, &card->clock);
			card->signal_error = card->clock.post_attempted ? card->clock.post_error :
				(card->signal.valid == 0xfff ? 0 : card->clock_error);
		} else if (o.calibrate_receiver) {
			card->cal_error = gc573_receiver_calibrate(&io, &card->signal, &card->cal);
			card->signal_error = card->cal.post_attempted ? card->cal.post_error :
				(card->signal.valid == 0xfff ? 0 : card->cal_error);
		} else if (o.initialize_receiver) {
			card->init_error = gc573_receiver_init(&io, &card->signal, &card->init);
			card->signal_error = card->init.post_attempted ? card->init.post_error :
				(card->signal.valid == 0xfff ? 0 : card->init_error);
		} else if (o.probe_write) {
			card->write_test_error = gc573_receiver_write_test(&io, &card->signal,
								 &card->write_test);
			/* In this mode the signal fields describe the pre-write snapshot. */
			card->signal_error = card->signal.valid == 0xfff ? 0 :
				card->write_test_error;
		} else if (o.probe_signal)
			card->signal_error = gc573_receiver_status(&io, &card->signal);
		else if (o.probe_receiver)
			card->block_error = gc573_receiver_identify(&io, &card->receiver,
							   &card->block);
		else if (o.prepare_gpio)
			card->gpio_error = gc573_block_prepare_gpio(&io, &card->gpio);
		else if (hw->ops->read32(hw, 0) != GC573_FPGA_ID)
			card->block_error = -ENODEV;
		else
			card->block_error = gc573_block_identify(&io, &card->block);
	}
	if (o.capture_once || o.capture_video) {
		const struct gc573_block_io io = {
			.ctx = card, .read = gc573_block_read, .write = gc573_block_write,
			.start_read = gc573_block_start_read,
			.wait = gc573_block_wait, .sleep_ms = gc573_sleep_ms,
			.wait_write = gc573_block_wait_write, .time_ms = gc573_time_ms,
			.ready = gc573_hdmi_ready,
			.control_lock = gc573_control_lock, .control_unlock = gc573_control_unlock,
			.owned_irq_mask = 0x22,
		};
		bool deferred = o.hdmi_start_phase || o.passthrough_only || o.scaled_capture;

		/* The engine and the worker share one copy that outlives this call. */
		card->hdmi_io = io;
		card->hdmi_ready = !deferred;
		if (o.capture_video && !deferred)
			card->passthrough_error = gc573_splitter_passthrough(&card->hdmi_io, &card->passthrough);
		card->capture = gc573_engine_create(hw, &card->hdmi_io, o.capture_video,
			o.scaled_capture, o.experimental_144hz);
		/* Diagnostic capture_once errors stay readable in the status text;
		 * a stream device that failed to register must not stay loaded.
		 */
		if (!card->capture || (o.capture_video && !gc573_engine_registered(card->capture))) {
			ret = card->capture ? gc573_engine_error(card->capture) : -ENOMEM;
			if (ret >= 0)
				ret = -EIO;
			gc573_log(LOG_ERR, "Capture setup failed: %d", ret);
			if (card->capture)
				gc573_engine_destroy(card->capture);
			gc573_card_free(card);
			return ret;
		}
		if (deferred && gc573_engine_registered(card->capture)) {
			card->hdmi.phase = o.hdmi_start_phase;
			ret = pthread_create(&card->hdmi_thread, NULL, gc573_hdmi_thread, card);
			if (ret) {
				gc573_log(LOG_ERR, "HDMI worker start failed: %d", -ret);
				gc573_set_ready(card, false);
				gc573_engine_destroy(card->capture);
				gc573_card_free(card);
				return -ret;
			}
			card->hdmi_thread_started = true;
		}
	}
	gc573_log(LOG_INFO, "%s ready; %u explicit reads",
		  o.capture_video ? "Capture" : "PCI diagnostics", o.read_count);
	*out = card;
	return 0;
}

void gc573_card_unload(struct gc573_card *card)
{
	if (!card)
		return;
	if (card->options.capture_once || card->options.capture_video) {
		if (card->hdmi_thread_started) {
			pthread_mutex_lock(&card->hdmi_wake_mutex);
			card->hdmi_stop = true;
			pthread_cond_signal(&card->hdmi_wake);
			pthread_mutex_unlock(&card->hdmi_wake_mutex);
			pthread_join(card->hdmi_thread, NULL);
			card->hdmi_thread_started = false;
		}
		/* Refuse new audio prepares before the engine goes away. */
		gc573_set_ready(card, false);
	}
	/* Stop capture/audio users and DMA before the I2C restore sequence. */
	if (card->capture)
		gc573_engine_destroy(card->capture);
	card->capture = NULL;
	if ((card->options.passthrough_only || card->options.scaled_capture) &&
	    card->external.prior_valid) {
		int ret;

		pthread_mutex_lock(&card->control_mutex);
		ret = gc573_passthrough_restore(&card->hdmi_io, &card->external);
		pthread_mutex_unlock(&card->control_mutex);
		if (ret)
			gc573_log(LOG_WARNING, "HDMI profile restoration stopped: %d", ret);
	}
	gc573_card_free(card);
}

struct gc573_engine *gc573_card_engine(struct gc573_card *card)
{
	return card && card->options.capture_video ? card->capture : NULL;
}
