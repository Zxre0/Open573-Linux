// SPDX-License-Identifier: GPL-2.0-only
/* gc573d engine against a simulated FPGA (tests/daemon/fake_fpga.h).
 *
 * Built and run by tools/test.sh; it also runs clean under
 * -fsanitize=thread in place of -fsanitize=address,undefined.
 */
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <linux/errno.h>
#include "gc573_block.h"
#include "receiver_fake.h" /* ../tests, shared with the protocol tests */
#include "fake_fpga.h"

/* ---- gc573_log (main.c in the daemon) --------------------------------- */

static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
static char last_log[256];

void gc573_log(int priority, const char *format, ...)
{
	va_list args;

	pthread_mutex_lock(&log_lock);
	va_start(args, format);
	vsnprintf(last_log, sizeof(last_log), format, args);
	va_end(args);
	fprintf(stderr, "<%d>%s\n", priority, last_log);
	pthread_mutex_unlock(&log_lock);
}

/* ---- Receiver I2C (tests/receiver_fake.h) with readiness and lock ------ */

struct rx {
	struct fake f;
	_Atomic int ready;
	pthread_mutex_t lock;
	_Atomic int locked;
	unsigned int locked_ops;
};

static unsigned int rx_read(void *ctx, unsigned int offset)
{
	struct rx *r = ctx;

	r->locked_ops += r->locked;
	return read_reg(&r->f, offset);
}

static void rx_write(void *ctx, unsigned int offset, unsigned int value)
{
	struct rx *r = ctx;

	r->locked_ops += r->locked;
	write_reg(&r->f, offset, value);
}

static int rx_wait(void *ctx, unsigned int *status, unsigned int *armed)
{
	return wait_read(&((struct rx *)ctx)->f, status, armed);
}

static int rx_wait_write(void *ctx, unsigned int *status, unsigned int *armed)
{
	return wait_write(&((struct rx *)ctx)->f, status, armed);
}

static void rx_sleep(void *ctx, unsigned int ms)
{
	sleep_ms(&((struct rx *)ctx)->f, ms);
}

static unsigned long rx_time(void *ctx)
{
	return time_ms(&((struct rx *)ctx)->f);
}

static int rx_ready(void *ctx)
{
	return ((struct rx *)ctx)->ready;
}

static void rx_lock(void *ctx)
{
	struct rx *r = ctx;

	pthread_mutex_lock(&r->lock);
	r->locked = 1;
}

static void rx_unlock(void *ctx)
{
	struct rx *r = ctx;

	r->locked = 0;
	pthread_mutex_unlock(&r->lock);
}

/* HDMI PCM at 48 kHz, as in tests/audio_signal_test.c. */
static void rx_init(struct rx *r)
{
	r->f = baseline();
	r->f.receiver[0][0xb1] = 0x81;
	r->f.receiver[0][0xb2] = 0;
	r->f.receiver[0][0xb5] = 2;
	r->f.receiver[0][0xb6] = 0x0b;
	r->f.receiver[0][0x8c] = 8;
	r->f.receiver[0][0x81] = 0xe0;
	r->ready = 1;
	r->locked = 0;
	r->locked_ops = 0;
	pthread_mutex_init(&r->lock, NULL);
}

/* ---- Sinks -------------------------------------------------------------- */

struct video_log {
	pthread_mutex_t lock;
	pthread_cond_t cond;
	unsigned int frames, changes, errors, gaps, width, height, bytes;
	int error;
	bool content_ok, sequence_ok, order_ok;
	uint64_t first_sequence, last_sequence, first_ns, last_ns;
	uint32_t last_frame_no;
};

static void on_frame(void *ctx, const struct gc573_frame *fr)
{
	struct video_log *v = ctx;
	unsigned int b, blocks = (fr->bytes + 4095) / 4096, off;
	uint32_t header[2], frame_no;
	bool ok = fr->bytes == fr->width * fr->height * 3;

	memcpy(header, fr->data, sizeof(header));
	frame_no = le32toh(header[0]);
	for (b = 0; b < blocks; b++) {
		memcpy(header, fr->data + b * 4096, sizeof(header));
		ok = ok && le32toh(header[0]) == frame_no && le32toh(header[1]) == b;
	}
	for (off = 8; off < fr->bytes; off += 4093)
		if (off % 4096 >= 8)
			ok = ok && fr->data[off] == ((off + frame_no) & 255);
	off = fr->bytes - 1;
	ok = ok && fr->data[off] == ((off + frame_no) & 255);
	pthread_mutex_lock(&v->lock);
	if (v->frames) {
		v->sequence_ok = v->sequence_ok && fr->sequence == v->last_sequence + 1;
		v->order_ok = v->order_ok && frame_no > v->last_frame_no &&
			fr->monotonic_ns > v->last_ns;
		v->gaps += frame_no != v->last_frame_no + 1;
	} else {
		v->first_sequence = fr->sequence;
		v->first_ns = fr->monotonic_ns;
	}
	v->content_ok = v->content_ok && ok;
	v->last_sequence = fr->sequence;
	v->last_frame_no = frame_no;
	v->last_ns = fr->monotonic_ns;
	v->width = fr->width;
	v->height = fr->height;
	v->bytes = fr->bytes;
	v->frames++;
	pthread_cond_broadcast(&v->cond);
	pthread_mutex_unlock(&v->lock);
}

static void on_change(void *ctx)
{
	struct video_log *v = ctx;

	pthread_mutex_lock(&v->lock);
	v->changes++;
	pthread_cond_broadcast(&v->cond);
	pthread_mutex_unlock(&v->lock);
}

static void on_video_error(void *ctx, int error)
{
	struct video_log *v = ctx;

	pthread_mutex_lock(&v->lock);
	v->errors++;
	v->error = error;
	pthread_cond_broadcast(&v->cond);
	pthread_mutex_unlock(&v->lock);
}

static void video_log_init(struct video_log *v, struct gc573_video_sink *sink)
{
	memset(v, 0, sizeof(*v));
	pthread_mutex_init(&v->lock, NULL);
	pthread_cond_init(&v->cond, NULL);
	v->content_ok = v->sequence_ok = v->order_ok = true;
	*sink = (struct gc573_video_sink) {
		.ctx = v, .frame = on_frame, .source_change = on_change, .error = on_video_error,
	};
}

/* Wait until *FIELD >= COUNT; false after TIMEOUT_MS. */
#define WAIT_FOR(log, field, count, timeout_ms) ({ \
	struct timespec until_; \
	bool reached_; \
	clock_gettime(CLOCK_REALTIME, &until_); \
	until_.tv_sec += (timeout_ms) / 1000; \
	until_.tv_nsec += (long)((timeout_ms) % 1000) * 1000000L; \
	if (until_.tv_nsec >= 1000000000L) { until_.tv_sec++; until_.tv_nsec -= 1000000000L; } \
	pthread_mutex_lock(&(log)->lock); \
	while ((log)->field < (count) && \
	       pthread_cond_timedwait(&(log)->cond, &(log)->lock, &until_) != ETIMEDOUT) \
		; \
	reached_ = (log)->field >= (count); \
	pthread_mutex_unlock(&(log)->lock); \
	reached_; })

#define LOG_GET(log, field) ({ \
	__typeof__((log)->field) value_; \
	pthread_mutex_lock(&(log)->lock); \
	value_ = (log)->field; \
	pthread_mutex_unlock(&(log)->lock); \
	value_; })

struct audio_log {
	pthread_mutex_t lock;
	pthread_cond_t cond;
	unsigned int periods, errors;
	int error;
	bool samples_ok;
};

static void on_period(void *ctx, const int16_t *samples, unsigned int frames)
{
	struct audio_log *a = ctx;
	bool ok = frames == 480;
	unsigned int i;

	for (i = 1; i < frames * 2; i++)
		ok = ok && samples[i] == (int16_t)(samples[0] + i);
	pthread_mutex_lock(&a->lock);
	a->samples_ok = a->samples_ok && ok;
	a->periods++;
	pthread_cond_broadcast(&a->cond);
	pthread_mutex_unlock(&a->lock);
}

static void on_audio_error(void *ctx, int error)
{
	struct audio_log *a = ctx;

	pthread_mutex_lock(&a->lock);
	a->errors++;
	a->error = error;
	pthread_cond_broadcast(&a->cond);
	pthread_mutex_unlock(&a->lock);
}

static void audio_log_init(struct audio_log *a, struct gc573_audio_sink *sink)
{
	memset(a, 0, sizeof(*a));
	pthread_mutex_init(&a->lock, NULL);
	pthread_cond_init(&a->cond, NULL);
	a->samples_ok = true;
	*sink = (struct gc573_audio_sink) { .ctx = a, .period = on_period, .error = on_audio_error };
}

/* ---- Harness ------------------------------------------------------------ */

struct bench {
	struct fpga *f;
	struct rx rx;
	struct gc573_block_io io;
	struct gc573_engine *e;
	struct gc573_source src;
	bool capture_profile; /* plain capture mode: no native 1440p */
};

static void bench_open(struct bench *t, unsigned int bandwidth)
{
	t->f = fpga_create(bandwidth);
	rx_init(&t->rx);
	t->io = (struct gc573_block_io) {
		.ctx = &t->rx, .read = rx_read, .write = rx_write, .wait = rx_wait,
		.wait_write = rx_wait_write, .sleep_ms = rx_sleep, .time_ms = rx_time,
		.ready = rx_ready, .control_lock = rx_lock, .control_unlock = rx_unlock,
		.owned_irq_mask = 0x22,
	};
	t->e = NULL;
	t->capture_profile = false;
}

static void bench_create(struct bench *t, bool stream)
{
	t->e = gc573_engine_create(&t->f->hw, &t->io, stream, !t->capture_profile, false);
	assert(t->e);
	t->src = gc573_engine_source(t->e);
}

static void bench_close(struct bench *t, unsigned int retained)
{
	gc573_engine_destroy(t->e);
	assert(fpga_live_allocs(t->f) == retained);
	assert(!FPGA_GET(t->f, master) || retained);
	fpga_destroy(t->f);
	pthread_mutex_destroy(&t->rx.lock);
}

static char *status_text(struct gc573_engine *e)
{
	char *text = NULL;
	size_t size = 0;
	FILE *out = open_memstream(&text, &size);

	assert(out);
	gc573_engine_status(e, out);
	fclose(out);
	return text;
}

static const char *status_find(const char *text, const char *key)
{
	size_t length = strlen(key);
	const char *p = text;

	while (p && *p) {
		if (!strncmp(p, key, length) && p[length] == '=')
			return p + length + 1;
		p = strchr(p, '\n');
		if (p)
			p++;
	}
	return NULL;
}

static long status_long(struct gc573_engine *e, const char *key)
{
	char *text = status_text(e);
	const char *value = status_find(text, key);
	long result;

	if (!value) {
		fprintf(stderr, "missing status key %s\n%s", key, text);
		assert(value);
	}
	result = strtol(value, NULL, 0);
	free(text);
	return result;
}

static void nap_ms(unsigned int ms)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };

	nanosleep(&ts, NULL);
}

static double average_interval_ms(struct video_log *v)
{
	double span;
	unsigned int frames;

	pthread_mutex_lock(&v->lock);
	span = (double)(v->last_ns - v->first_ns) / 1e6;
	frames = v->frames;
	pthread_mutex_unlock(&v->lock);
	return frames > 1 ? span / (frames - 1) : 0;
}

/* ---- Tests -------------------------------------------------------------- */

static void test_paced(void)
{
	struct bench t;
	struct video_log v;
	struct gc573_video_sink sink;
	unsigned int w, h, fps;
	double interval;

	bench_open(&t, 8000);
	bench_create(&t, true);
	assert(!gc573_engine_error(t.e) && gc573_engine_registered(t.e));
	assert(status_long(t.e, "audio_signal_error") == 0);
	assert(status_long(t.e, "audio_signal_valid") == 1);
	assert(status_long(t.e, "led_rgb_complete") == 1);
	assert(t.src.ops->max_fps(t.src.ctx, 1920, 1080) == 60);
	assert(t.src.ops->max_fps(t.src.ctx, 1280, 720) == 60);
	assert(t.src.ops->max_fps(t.src.ctx, 2560, 1440) == 0);
	t.src.ops->preferred(t.src.ctx, &w, &h, &fps);
	assert(w == 1920 && h == 1080 && fps == 60);

	video_log_init(&v, &sink);
	assert(t.src.ops->video_start(t.src.ctx, 2560, 1440, 60, &sink) == -EINVAL);
	assert(t.src.ops->video_start(t.src.ctx, 1600, 900, 60, &sink) == -EINVAL);
	assert(t.src.ops->video_start(t.src.ctx, 1920, 1080, 60, &sink) == 0);
	assert(t.src.ops->video_start(t.src.ctx, 1920, 1080, 60, &sink) == -EBUSY);
	assert(WAIT_FOR(&v, frames, 15, 3000));
	assert(fpga_reg(t.f, 0x103c) == 2475000);
	assert(status_long(t.e, "capture_streaming") == 1);
	t.src.ops->video_stop(t.src.ctx);
	interval = average_interval_ms(&v);
	printf("paced 1080p60: %u frames, %.2f ms average interval\n", v.frames, interval);
	assert(interval > 14 && interval < 22);
	assert(v.content_ok && v.sequence_ok && v.order_ok && !v.gaps);
	assert(v.first_sequence == 0 && v.width == 1920 && v.height == 1080 && v.bytes == 6220800);
	assert(!v.errors && !v.changes);
	assert(status_long(t.e, "capture_streaming") == 0);
	assert(status_long(t.e, "capture_guard_ok") == 1);
	assert(status_long(t.e, "capture_frames") == (long)v.frames);

	/* A 30 fps cap selects every other source frame before arming DMA. */
	video_log_init(&v, &sink);
	assert(t.src.ops->video_start(t.src.ctx, 1920, 1080, 30, &sink) == 0);
	assert(status_long(t.e, "capture_fps_limit") == 30);
	assert(WAIT_FOR(&v, frames, 10, 3000));
	t.src.ops->video_stop(t.src.ctx);
	interval = average_interval_ms(&v);
	printf("paced 1080p30: %u frames, %.2f ms average interval\n", v.frames, interval);
	assert(interval > 30 && interval < 40);
	assert(v.content_ok && v.sequence_ok && v.order_ok && !v.errors);
	/* fps 0 means the default rate; 59.94-class requests round to 60. */
	video_log_init(&v, &sink);
	assert(t.src.ops->video_start(t.src.ctx, 1920, 1080, 0, &sink) == 0);
	assert(status_long(t.e, "capture_fps_limit") == 60);
	t.src.ops->video_stop(t.src.ctx);
	assert(FPGA_GET(t.f, armed_without_input) == 0);
	bench_close(&t, 0);
}

static void test_scaled(void)
{
	struct bench t;
	struct video_log v;
	struct gc573_video_sink sink;

	bench_open(&t, 8000);
	bench_create(&t, true);
	video_log_init(&v, &sink);
	assert(t.src.ops->video_start(t.src.ctx, 1280, 720, 60, &sink) == 0);
	assert(WAIT_FOR(&v, frames, 8, 3000));
	assert(fpga_reg(t.f, 0x1000) & 0x80);
	t.src.ops->video_stop(t.src.ctx);
	assert(v.content_ok && v.sequence_ok && !v.gaps && !v.errors);
	assert(v.width == 1280 && v.height == 720 && v.bytes == 2764800);
	assert(FPGA_GET(t.f, last_frame_bytes) == 2764800);
	assert(status_long(t.e, "capture_scaler_enabled") == 1);
	assert(status_long(t.e, "capture_scaler_error") == 0);
	assert(status_long(t.e, "capture_scaler_verified") > 0);
	printf("scaled 720p60: %u frames\n", v.frames);
	bench_close(&t, 0);
}

static void test_ring(void)
{
	struct bench t;
	struct video_log v;
	struct gc573_video_sink sink;
	double interval;

	/* A fast link is not enough: the plain capture profile never gets a
	 * 1440p source, so it must not offer or accept that size.
	 */
	bench_open(&t, 16000);
	t.capture_profile = true;
	bench_create(&t, true);
	assert(t.src.ops->max_fps(t.src.ctx, 2560, 1440) == 0);
	assert(t.src.ops->max_fps(t.src.ctx, 1920, 1080) == 60);
	assert(status_long(t.e, "capture_native_1440p120") == 0);
	video_log_init(&v, &sink);
	assert(t.src.ops->video_start(t.src.ctx, 2560, 1440, 60, &sink) == -EINVAL);
	bench_close(&t, 0);

	bench_open(&t, 16000);
	fpga_set_input(t.f, 2560, 1440, 833333);
	bench_create(&t, true);
	assert(t.src.ops->max_fps(t.src.ctx, 2560, 1440) == 120);
	assert(status_long(t.e, "capture_native_1440p120") == 1);
	video_log_init(&v, &sink);
	assert(t.src.ops->video_start(t.src.ctx, 2560, 1440, 120, &sink) == 0);
	assert(WAIT_FOR(&v, frames, 40, 4000));
	assert(fpga_reg(t.f, 0x103c) == 1237500);
	t.src.ops->video_stop(t.src.ctx);
	interval = average_interval_ms(&v);
	printf("ring 1440p120: %u frames, %.2f ms average interval, %u slots armed at once\n",
	       v.frames, interval, FPGA_GET(t.f, max_armed));
	assert(FPGA_GET(t.f, max_armed) == 4);
	assert(v.content_ok && v.sequence_ok && v.order_ok && !v.errors);
	assert(v.bytes == 11059200);
	assert(interval < 15);

	/* 90 fps is not a ring rate: the paced path runs at 60 instead. */
	FPGA_SET(t.f, max_armed, 0);
	video_log_init(&v, &sink);
	assert(t.src.ops->video_start(t.src.ctx, 2560, 1440, 90, &sink) == 0);
	assert(status_long(t.e, "capture_fps_limit") == 60);
	assert(WAIT_FOR(&v, frames, 10, 3000));
	t.src.ops->video_stop(t.src.ctx);
	interval = average_interval_ms(&v);
	printf("paced 1440p60 from a 120 Hz source: %.2f ms average interval\n", interval);
	assert(FPGA_GET(t.f, max_armed) == 1);
	assert(interval > 14 && interval < 22);
	assert(v.content_ok && v.sequence_ok && !v.gaps && !v.errors);
	bench_close(&t, 0);
}

static void test_absent_input(void)
{
	struct bench t;
	struct video_log v;
	struct gc573_video_sink sink;
	unsigned int w, h, fps;

	bench_open(&t, 8000);
	fpga_drop_input(t.f);
	bench_create(&t, true);
	assert(gc573_engine_registered(t.e));
	t.src.ops->preferred(t.src.ctx, &w, &h, &fps);
	assert(w == 1920 && h == 1080 && fps == 60);
	video_log_init(&v, &sink);
	assert(t.src.ops->video_start(t.src.ctx, 1920, 1080, 60, &sink) == 0);
	assert(WAIT_FOR(&v, changes, 1, 2000));
	nap_ms(400);
	assert(LOG_GET(&v, frames) == 0 && FPGA_GET(t.f, arms) == 0);
	assert(status_long(t.e, "capture_started") == 0);
	assert(status_long(t.e, "input_present") == 0);
	fpga_set_input(t.f, 1920, 1080, 1666666);
	assert(WAIT_FOR(&v, frames, 5, 3000));
	assert(status_long(t.e, "capture_link_recoveries") == 1);
	assert(status_long(t.e, "capture_error") == 0);
	t.src.ops->video_stop(t.src.ctx);
	assert(v.content_ok && v.sequence_ok && !v.errors && v.changes == 1);
	assert(FPGA_GET(t.f, armed_without_input) == 0);
	printf("absent input: no DMA armed, %u frames after the input appeared\n", v.frames);
	bench_close(&t, 0);
}

static void test_input_loss(void)
{
	struct bench t;
	struct video_log v;
	struct gc573_video_sink sink;
	unsigned int frames, resets;

	bench_open(&t, 8000);
	bench_create(&t, true);
	video_log_init(&v, &sink);
	assert(t.src.ops->video_start(t.src.ctx, 1920, 1080, 60, &sink) == 0);
	assert(WAIT_FOR(&v, frames, 5, 3000));
	resets = FPGA_GET(t.f, resets);
	fpga_drop_input(t.f);
	assert(WAIT_FOR(&v, changes, 1, 3000));
	frames = LOG_GET(&v, frames);
	nap_ms(300);
	assert(LOG_GET(&v, frames) == frames);
	assert(FPGA_GET(t.f, resets) == resets + 1);
	assert(status_long(t.e, "capture_error") == -ENOLINK);
	assert(status_long(t.e, "capture_streaming") == 0);
	assert(!gc573_engine_registered(t.e));
	fpga_set_input(t.f, 1920, 1080, 1666666);
	assert(WAIT_FOR(&v, frames, frames + 5, 3000));
	assert(status_long(t.e, "capture_link_recoveries") == 1);
	assert(status_long(t.e, "capture_error") == 0);
	assert(gc573_engine_registered(t.e));
	t.src.ops->video_stop(t.src.ctx);
	assert(v.content_ok && v.sequence_ok && v.order_ok && !v.errors && v.changes == 1);
	assert(FPGA_GET(t.f, armed_without_input) == 0);
	printf("input loss: source_change after %u frames, recovered to %u\n", frames, v.frames);
	bench_close(&t, 0);
}

static void test_guard(void)
{
	struct bench t;
	struct video_log v;
	struct gc573_video_sink sink;

	bench_open(&t, 8000);
	bench_create(&t, true);
	video_log_init(&v, &sink);
	assert(t.src.ops->video_start(t.src.ctx, 1920, 1080, 60, &sink) == 0);
	assert(WAIT_FOR(&v, frames, 3, 3000));
	FPGA_SET(t.f, overrun, 16);
	assert(WAIT_FOR(&v, errors, 1, 3000));
	nap_ms(200);
	assert(v.error == -EIO && v.errors == 1);
	/* The overrun frame is never delivered. */
	assert(LOG_GET(&v, frames) == FPGA_GET(t.f, frames) - 1);
	assert(status_long(t.e, "capture_guard_ok") == 0);
	assert(status_long(t.e, "capture_error") == -EIO);
	assert(status_long(t.e, "capture_streaming") == 0);
	assert(t.src.ops->video_start(t.src.ctx, 1920, 1080, 60, &sink) == -EBUSY);
	t.src.ops->video_stop(t.src.ctx);
	video_log_init(&v, &sink);
	assert(t.src.ops->video_start(t.src.ctx, 1920, 1080, 60, &sink) == 0);
	assert(WAIT_FOR(&v, frames, 3, 3000));
	t.src.ops->video_stop(t.src.ctx);
	assert(v.content_ok && !v.errors);
	assert(status_long(t.e, "capture_guard_ok") == 1);
	printf("video guard: overrun reported as %d, restart clean\n", -EIO);
	bench_close(&t, 0);
}

static void test_audio(void)
{
	struct bench t;
	struct audio_log a;
	struct gc573_audio_sink sink;
	unsigned int periods;

	bench_open(&t, 8000);
	bench_create(&t, true);
	assert(status_long(t.e, "audio_registered") == 1);
	audio_log_init(&a, &sink);
	t.rx.f.writes = 0;
	t.rx.locked_ops = 0;
	assert(t.src.ops->audio_start(t.src.ctx, &sink) == 0);
	assert(t.rx.locked_ops > 0);
	assert(t.src.ops->audio_start(t.src.ctx, &sink) == -EBUSY);
	assert(WAIT_FOR(&a, periods, 10, 2000));
	assert(fpga_reg(t.f, 0x204) == 480 && fpga_reg(t.f, 0x21c) == 480);
	assert(status_long(t.e, "audio_running") == 1);
	assert(status_long(t.e, "audio_prepared_valid") == 1);
	assert(status_long(t.e, "audio_prepare_error") == 0);
	assert(status_long(t.e, "audio_nonzero_bytes") > 0);
	assert(status_long(t.e, "audio_last_slot") >= 1);
	t.src.ops->audio_stop(t.src.ctx);
	periods = LOG_GET(&a, periods);
	nap_ms(50);
	assert(LOG_GET(&a, periods) == periods && a.samples_ok && !a.errors);
	assert(!(fpga_reg(t.f, 8) & 2) && !(fpga_reg(t.f, 0x1c) & 0x20));
	assert(status_long(t.e, "audio_running") == 0);
	printf("audio: %u periods of 480 frames\n", periods);

	/* A write past the 1920-byte period is caught by the guard bytes. */
	audio_log_init(&a, &sink);
	t.rx.f.writes = 0;
	assert(t.src.ops->audio_start(t.src.ctx, &sink) == 0);
	assert(WAIT_FOR(&a, periods, 2, 2000));
	FPGA_SET(t.f, audio_overrun, 2);
	assert(WAIT_FOR(&a, errors, 1, 2000));
	nap_ms(50);
	assert(a.error == -EIO && a.errors == 1);
	assert(status_long(t.e, "audio_guard_errors") == 1);
	assert(status_long(t.e, "audio_running") == 0);
	t.src.ops->audio_stop(t.src.ctx);

	/* HDMI setup still running: no receiver access, no DMA. */
	t.rx.ready = 0;
	assert(t.src.ops->audio_start(t.src.ctx, &sink) == -ENOLINK);
	assert(status_long(t.e, "audio_prepare_error") == -ENOLINK);
	assert(!(fpga_reg(t.f, 8) & 2));
	t.rx.ready = 1;
	t.rx.f.writes = 0;
	assert(t.src.ops->audio_start(t.src.ctx, &sink) == 0);
	t.src.ops->audio_stop(t.src.ctx);
	bench_close(&t, 0);
}

static void test_cycles(void)
{
	struct bench t;
	struct video_log v;
	struct audio_log a;
	struct gc573_video_sink sink;
	struct gc573_audio_sink audio_sink;
	unsigned int i;

	bench_open(&t, 8000);
	bench_create(&t, true);
	for (i = 0; i < 3; i++) {
		video_log_init(&v, &sink);
		assert(t.src.ops->video_start(t.src.ctx, i == 1 ? 1280 : 1920,
					      i == 1 ? 720 : 1080, 60, &sink) == 0);
		assert(WAIT_FOR(&v, frames, 2, 3000));
		t.src.ops->video_stop(t.src.ctx);
		assert(v.content_ok && v.sequence_ok && v.first_sequence == 0 && !v.errors);
		assert(!(fpga_reg(t.f, 0x1000) & 1) && !fpga_reg(t.f, 0x304));
	}
	/* Stopping twice is harmless. */
	t.src.ops->video_stop(t.src.ctx);
	video_log_init(&v, &sink);
	audio_log_init(&a, &audio_sink);
	t.rx.f.writes = 0;
	assert(t.src.ops->audio_start(t.src.ctx, &audio_sink) == 0);
	assert(t.src.ops->video_start(t.src.ctx, 1920, 1080, 60, &sink) == 0);
	assert(WAIT_FOR(&v, frames, 3, 3000));
	assert(WAIT_FOR(&a, periods, 3, 3000));
	/* Status readers and RGB changes race the worker and interrupt thread. */
	for (i = 0; i < 40; i++) {
		free(status_text(t.e));
		if (!(i % 10))
			assert(gc573_engine_led(t.e, i % 3, (0x102030 * i) & 0xffffff, i) == 0);
		nap_ms(5);
	}
	assert(LOG_GET(&v, content_ok) && !LOG_GET(&v, errors) && !LOG_GET(&a, errors));
	gc573_engine_destroy(t.e);
	assert(!FPGA_GET(t.f, master));
	assert(!(fpga_reg(t.f, 0x1000) & 1) && !fpga_reg(t.f, 0x304));
	assert(!(fpga_reg(t.f, 8) & 2) && !(fpga_reg(t.f, 0x1c) & 0x22));
	assert(fpga_live_allocs(t.f) == 0);
	assert(FPGA_GET(t.f, irq_fd) < 0);
	fpga_destroy(t.f);
	pthread_mutex_destroy(&t.rx.lock);
	printf("stop/start cycles and destroy while streaming video and audio\n");
}

static void test_led(void)
{
	struct bench t;
	struct video_log v;
	struct gc573_video_sink sink;
	unsigned int resets;

	bench_open(&t, 8000);
	bench_create(&t, true);
	assert(fpga_reg(t.f, 0x804) == 0x1f && fpga_reg(t.f, 0x800) == 0x3af);
	assert(gc573_engine_led(t.e, 1, 0xff0000, 50) == 0);
	assert(fpga_reg(t.f, 0x200c) == 0x86307f7f);
	assert(fpga_reg(t.f, 0x2010) == 0x86300000 && fpga_reg(t.f, 0x2014) == 0x86300000);
	assert(status_long(t.e, "rgb_mode") == 1);
	assert(status_long(t.e, "rgb_color") == 0xff0000);
	assert(status_long(t.e, "rgb_brightness") == 50);
	FPGA_SET(t.f, led_fail, true);
	assert(gc573_engine_led(t.e, 2, 0x123456, 10) == -EIO);
	assert(status_long(t.e, "rgb_mode") == 1);
	assert(status_long(t.e, "rgb_color") == 0xff0000);
	assert(status_long(t.e, "rgb_brightness") == 50);
	assert(status_long(t.e, "led_error") == -EIO);
	FPGA_SET(t.f, led_fail, false);
	assert(gc573_engine_led(t.e, 3, 0, 100) == -EINVAL);
	assert(gc573_engine_led(t.e, 0, 0, 101) == -EINVAL);
	assert(gc573_engine_led(t.e, 0, 0x1000000, 100) == -EINVAL);
	assert(gc573_engine_led(t.e, 1, 0x00ff00, 100) == 0);
	assert(status_long(t.e, "led_error") == 0);
	/* A video reset restores the red default; the engine reprograms. */
	resets = FPGA_GET(t.f, resets);
	video_log_init(&v, &sink);
	assert(t.src.ops->video_start(t.src.ctx, 1920, 1080, 60, &sink) == 0);
	assert(WAIT_FOR(&v, frames, 1, 3000));
	t.src.ops->video_stop(t.src.ctx);
	assert(FPGA_GET(t.f, resets) == resets + 1);
	assert(fpga_reg(t.f, 0x804) == 0x1f && fpga_reg(t.f, 0x2010) == 0x8630ffff);
	nap_ms(600);
	assert(status_long(t.e, "led_keepalive_checks") >= 2);
	assert(status_long(t.e, "led_observed_enabled") == 0x1f);
	assert(status_long(t.e, "led_observed_divider") == 0x3af);
	printf("RGB: set, rollback on failure, reprogram after reset, keepalive\n");
	bench_close(&t, 0);
}

static void test_status(void)
{
	static const char *const keys[] = {
		"input_present", "input_width", "input_height", "input_fps_milli",
		"rgb_mode", "rgb_color", "rgb_brightness",
		"audio_signal_error", "audio_signal_valid", "audio_status",
		"audio_clock", "audio_controls", "audio_output",
		"led_error", "led_rgb_complete", "led_controls_verified", "led_commands_written",
		"led_divider", "led_enabled", "led_live_divider", "led_live_enabled",
		"led_keepalive_checks", "led_observed_divider", "led_observed_enabled",
		"audio_registered", "audio_running", "audio_periods", "audio_nonzero_bytes",
		"audio_guard_errors", "audio_last_slot", "audio_prepare_error",
		"audio_prepared_valid", "audio_prepared_status", "audio_prepared_controls",
		"audio_prepared_output", "audio_error",
		"capture_pcie_mbps", "capture_native_1440p120", "capture_experimental_144hz",
		"capture_width", "capture_height", "capture_fps_limit", "capture_timer_period",
		"capture_scaler_error", "capture_scaler_enabled", "capture_scaler_verified",
		"capture_scaler_last_reg", "capture_scaler_expected", "capture_scaler_observed",
		"capture_video_registered", "capture_streaming", "capture_link_recoveries",
		"capture_frames", "capture_interrupts",
		"capture_error", "capture_started", "capture_complete",
		"capture_irq", "capture_dma_status", "capture_dma_control",
		"capture_wait_completed", "capture_changed_bytes", "capture_guard_ok",
		"capture_master_cleared", "capture_pending_drained", "capture_writes",
	};
	struct bench t;
	char *text, *line, *save;
	const char *status;
	unsigned int i = 0;

	text = status_text(NULL);
	assert(!strcmp(text, "capture_error=-12\n"));
	free(text);
	bench_open(&t, 8000);
	bench_create(&t, true);
	text = status_text(t.e);
	/* Exactly these keys, in this order. */
	for (line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save), i++) {
		assert(i < sizeof(keys) / sizeof(keys[0]));
		assert(!strncmp(line, keys[i], strlen(keys[i])) && line[strlen(keys[i])] == '=');
	}
	assert(i == sizeof(keys) / sizeof(keys[0]));
	free(text);
	text = status_text(t.e);
	status = status_find(text, "audio_status");
	/* %16ph: sixteen space-separated lowercase byte pairs. */
	assert(status && strlen(status) > 47 && status[47] == '\n' && status[2] == ' ' &&
	       !strncmp(status, "92 81 00", 8));
	assert(!strncmp(status_find(text, "audio_clock"), "92 92 92 92 92\n", 15));
	assert(!strncmp(status_find(text, "input_fps_milli"), "60000\n", 6));
	assert(!strncmp(status_find(text, "led_live_enabled"), "0x0000001f\n", 11));
	assert(!strncmp(status_find(text, "audio_registered"), "1\n", 2));
	free(text);
	printf("status: %u keys in order, NULL engine tolerated\n", i);
	bench_close(&t, 0);
}

static void test_once(void)
{
	struct bench t;
	static unsigned char frame[6220800];
	uint32_t header[2];
	unsigned int i;

	bench_open(&t, 8000);
	bench_create(&t, false);
	assert(gc573_engine_error(t.e) == 0 && !gc573_engine_registered(t.e));
	assert(gc573_engine_frame(t.e, frame, 100) == 100);
	assert(gc573_engine_frame(t.e, frame, sizeof(frame)) == (long)sizeof(frame));
	memcpy(header, frame, sizeof(header));
	for (i = 8; i < sizeof(frame); i += 4093)
		if (i % 4096 >= 8)
			assert(frame[i] == ((i + le32toh(header[0])) & 255));
	assert(status_long(t.e, "capture_changed_bytes") > 6000000);
	assert(status_long(t.e, "capture_guard_ok") == 1);
	assert(status_long(t.e, "capture_master_cleared") == 1);
	assert(status_long(t.e, "capture_pending_drained") == 1);
	assert(status_long(t.e, "audio_registered") == 0);
	assert(t.src.ops->video_start(t.src.ctx, 1920, 1080, 60, &(struct gc573_video_sink) {
		.frame = on_frame }) == -ENODEV);
	bench_close(&t, 0);

	bench_open(&t, 8000);
	fpga_drop_input(t.f);
	bench_create(&t, false);
	assert(gc573_engine_error(t.e) == -ENOLINK);
	assert(gc573_engine_frame(t.e, frame, sizeof(frame)) == (long)sizeof(frame));
	assert(frame[0] == 0xa5 && frame[sizeof(frame) - 1] == 0xa5);
	assert(FPGA_GET(t.f, arms) == 0);
	bench_close(&t, 0);
	printf("capture_once: diagnostic frame read back, absent input reported\n");
}

static void test_failures(void)
{
	struct bench t;
	struct video_log v;
	struct gc573_video_sink sink;

	/* A busy FPGA is refused before any allocation. */
	bench_open(&t, 8000);
	fpga_poke(t.f, 0x1c, 2);
	bench_create(&t, true);
	assert(gc573_engine_error(t.e) == -EBUSY && !gc573_engine_registered(t.e));
	assert(t.src.ops->video_start(t.src.ctx, 1920, 1080, 60, &(struct gc573_video_sink) {
		.frame = on_frame }) == -ENODEV);
	assert(gc573_engine_led(t.e, 0, 0, 0) == -ENODEV);
	assert(fpga_live_allocs(t.f) == 0);
	assert(status_long(t.e, "capture_error") == -EBUSY);
	bench_close(&t, 0);

	bench_open(&t, 8000);
	fpga_poke(t.f, 0, 0x12345678);
	bench_create(&t, true);
	assert(gc573_engine_error(t.e) == -ENODEV);
	bench_close(&t, 0);

	bench_open(&t, 8000);
	FPGA_SET(t.f, reset_hang, true);
	bench_create(&t, true);
	assert(gc573_engine_error(t.e) == -ETIMEDOUT);
	assert(fpga_live_allocs(t.f) == 0);
	bench_close(&t, 0);

	/* DMA memory stays allocated when PCI transactions do not drain. */
	bench_open(&t, 8000);
	FPGA_SET(t.f, drain, 0);
	bench_create(&t, true);
	video_log_init(&v, &sink);
	assert(t.src.ops->video_start(t.src.ctx, 1920, 1080, 60, &sink) == 0);
	assert(WAIT_FOR(&v, frames, 2, 3000));
	t.src.ops->video_stop(t.src.ctx);
	gc573_engine_destroy(t.e);
	assert(fpga_live_allocs(t.f) == 7);
	pthread_mutex_lock(&log_lock);
	assert(strstr(last_log, "Retaining DMA buffers"));
	pthread_mutex_unlock(&log_lock);
	fpga_destroy(t.f);
	pthread_mutex_destroy(&t.rx.lock);
	printf("failures: busy, wrong identity, reset timeout, undrained teardown\n");
}

int main(void)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	test_status();
	test_led();
	test_paced();
	test_scaled();
	test_ring();
	test_absent_input();
	test_input_loss();
	test_guard();
	test_audio();
	test_cycles();
	test_once();
	test_failures();
	printf("PASS: gc573d engine\n");
	return 0;
}
