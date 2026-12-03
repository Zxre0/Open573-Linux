// SPDX-License-Identifier: GPL-2.0-only
/* Hardware-free capture source: moving colour bars with a frame counter and
 * a quiet 440 Hz tone. Used for development, CI and "gc573d --test-pattern".
 * Paced on CLOCK_MONOTONIC, so against the graph clock it drifts like a real
 * HDMI input does.
 */
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "gc573d.h"

#define TS_RATE 48000U
#define TS_PERIOD 480U		/* 10 ms, as the card's audio engine */
#define TS_TONE_FRAMES 4800U	/* 0.1 s holds exactly 44 cycles of 440 Hz */
#define TS_TONE_AMPLITUDE 3277.0	/* -20 dBFS */
#define TS_BAR_STEP 4U		/* pixels the bars move per frame */
#define NSEC 1000000000ULL

struct ts_thread {
	pthread_t thread;
	pthread_mutex_t lock;
	pthread_cond_t cond;	/* CLOCK_MONOTONIC, signalled to stop early */
	bool running, stop;
};

struct gc573_testsrc {
	struct ts_thread video, audio;
	struct gc573_video_sink vsink;
	struct gc573_audio_sink asink;
	unsigned int width, height, fps;
	uint8_t *frame;		/* width * height * 3 */
	uint8_t *pattern;	/* two bar periods of one row, so any offset is one memcpy */
	int16_t tone[TS_TONE_FRAMES * 2];
};

/* 100% bars, B, G, R: white yellow cyan green magenta red blue black. */
static const uint8_t ts_bars[8][3] = {
	{ 255, 255, 255 }, { 0, 255, 255 }, { 255, 255, 0 }, { 0, 255, 0 },
	{ 255, 0, 255 }, { 0, 0, 255 }, { 255, 0, 0 }, { 0, 0, 0 },
};

/* 5x7 digits, one byte per row, bit 4 leftmost. */
static const uint8_t ts_font[10][7] = {
	{ 0x0e, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0e },
	{ 0x04, 0x0c, 0x04, 0x04, 0x04, 0x04, 0x0e },
	{ 0x0e, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1f },
	{ 0x1f, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0e },
	{ 0x02, 0x06, 0x0a, 0x12, 0x1f, 0x02, 0x02 },
	{ 0x1f, 0x10, 0x1e, 0x01, 0x01, 0x11, 0x0e },
	{ 0x06, 0x08, 0x10, 0x1e, 0x11, 0x11, 0x0e },
	{ 0x1f, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08 },
	{ 0x0e, 0x11, 0x11, 0x0e, 0x11, 0x11, 0x0e },
	{ 0x0e, 0x11, 0x11, 0x0f, 0x01, 0x02, 0x0c },
};

#define TS_DIGITS 8U

static unsigned int ts_max_fps(void *ctx, unsigned int width, unsigned int height)
{
	(void)ctx;
	if ((width == 1920 && height == 1080) || (width == 1280 && height == 720))
		return 60;
	if (width == 2560 && height == 1440)
		return 120;
	return 0;
}

static void ts_preferred(void *ctx, unsigned int *width, unsigned int *height,
			 unsigned int *fps)
{
	(void)ctx;
	*width = 1920;
	*height = 1080;
	*fps = 60;
}

static uint64_t ts_now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * NSEC + (uint64_t)ts.tv_nsec;
}

/* Sleep until DEADLINE or until stop is requested; true when stopping. */
static bool ts_wait(struct ts_thread *t, uint64_t deadline)
{
	struct timespec ts = {
		.tv_sec = (time_t)(deadline / NSEC), .tv_nsec = (long)(deadline % NSEC),
	};
	bool stop;

	pthread_mutex_lock(&t->lock);
	while (!t->stop && ts_now() < deadline)
		if (pthread_cond_timedwait(&t->cond, &t->lock, &ts) == ETIMEDOUT)
			break;
	stop = t->stop;
	pthread_mutex_unlock(&t->lock);
	return stop;
}

static void ts_draw_counter(struct gc573_testsrc *s, uint64_t value)
{
	unsigned int scale = s->height / 120, stride = s->width * 3;
	unsigned int cell = 6 * scale, x0 = 2 * scale, y0 = 2 * scale;
	unsigned int box_w = TS_DIGITS * cell + 2 * scale, box_h = 9 * scale;
	unsigned int d, row, col, y;

	for (y = 0; y < box_h; y++)
		memset(s->frame + (y0 - scale + y) * stride + (x0 - scale) * 3, 0, box_w * 3);
	for (d = TS_DIGITS; d-- > 0; value /= 10) {
		const uint8_t *glyph = ts_font[value % 10];

		for (row = 0; row < 7 * scale; row++) {
			uint8_t *p = s->frame + (y0 + row) * stride + (x0 + d * cell) * 3;

			for (col = 0; col < 5 * scale; col++, p += 3)
				if (glyph[row / scale] & (0x10 >> (col / scale)))
					memset(p, 255, 3);
		}
	}
}

static void *ts_video_thread(void *arg)
{
	struct gc573_testsrc *s = arg;
	unsigned int stride = s->width * 3, y;
	uint64_t period = NSEC / s->fps, start = ts_now(), sequence = 0, deadline;

	for (;;) {
		struct gc573_frame frame;
		unsigned int offset = (unsigned int)(sequence * TS_BAR_STEP % s->width);

		deadline = start + (sequence + 1) * period;
		if (ts_wait(&s->video, deadline))
			break;
		for (y = 0; y < s->height; y++)
			memcpy(s->frame + y * stride, s->pattern + offset * 3, stride);
		ts_draw_counter(s, sequence);
		frame = (struct gc573_frame) {
			.data = s->frame, .width = s->width, .height = s->height,
			.bytes = stride * s->height, .sequence = sequence,
			.monotonic_ns = ts_now(),
		};
		s->vsink.frame(s->vsink.ctx, &frame);
		sequence++;
		/* After a long stall, restart the cadence rather than burst. */
		if (ts_now() > start + (sequence + 4) * period)
			start = ts_now() - sequence * period;
	}
	return NULL;
}

static void *ts_audio_thread(void *arg)
{
	struct gc573_testsrc *s = arg;
	uint64_t start = ts_now(), periods = 0;
	unsigned int position = 0;

	for (;;) {
		/* Periods are delivered when complete, as the card's interrupt does. */
		if (ts_wait(&s->audio, start + (periods + 1) * (NSEC / 100)))
			break;
		s->asink.period(s->asink.ctx, s->tone + position * 2, TS_PERIOD);
		position = (position + TS_PERIOD) % TS_TONE_FRAMES;
		periods++;
	}
	return NULL;
}

static int ts_thread_start(struct ts_thread *t, void *(*fn)(void *), void *arg)
{
	int ret;

	if (t->running)
		return -EBUSY;
	t->stop = false;
	ret = pthread_create(&t->thread, NULL, fn, arg);
	if (ret)
		return -ret;
	t->running = true;
	return 0;
}

static void ts_thread_stop(struct ts_thread *t)
{
	if (!t->running)
		return;
	pthread_mutex_lock(&t->lock);
	t->stop = true;
	pthread_cond_signal(&t->cond);
	pthread_mutex_unlock(&t->lock);
	pthread_join(t->thread, NULL);
	t->running = false;
}

static int ts_video_start(void *ctx, unsigned int width, unsigned int height,
			  unsigned int fps, const struct gc573_video_sink *sink)
{
	struct gc573_testsrc *s = ctx;
	unsigned int maximum = ts_max_fps(ctx, width, height), x;
	int ret;

	if (!maximum || !fps || fps > maximum)
		return -EINVAL;
	if (s->video.running)
		return -EBUSY;
	s->frame = malloc((size_t)width * height * 3);
	s->pattern = malloc((size_t)width * 2 * 3);
	if (!s->frame || !s->pattern) {
		free(s->frame);
		free(s->pattern);
		s->frame = s->pattern = NULL;
		return -ENOMEM;
	}
	for (x = 0; x < width * 2; x++)
		memcpy(s->pattern + x * 3, ts_bars[(x % width) / (width / 8)], 3);
	s->width = width;
	s->height = height;
	s->fps = fps;
	s->vsink = *sink;
	ret = ts_thread_start(&s->video, ts_video_thread, s);
	if (ret) {
		free(s->frame);
		free(s->pattern);
		s->frame = s->pattern = NULL;
	}
	return ret;
}

static void ts_video_stop(void *ctx)
{
	struct gc573_testsrc *s = ctx;

	ts_thread_stop(&s->video);
	free(s->frame);
	free(s->pattern);
	s->frame = s->pattern = NULL;
}

static int ts_audio_start(void *ctx, const struct gc573_audio_sink *sink)
{
	struct gc573_testsrc *s = ctx;

	if (s->audio.running)
		return -EBUSY;
	s->asink = *sink;
	return ts_thread_start(&s->audio, ts_audio_thread, s);
}

static void ts_audio_stop(void *ctx)
{
	ts_thread_stop(&((struct gc573_testsrc *)ctx)->audio);
}

static const struct gc573_source_ops ts_ops = {
	.max_fps = ts_max_fps,
	.preferred = ts_preferred,
	.video_start = ts_video_start,
	.video_stop = ts_video_stop,
	.audio_start = ts_audio_start,
	.audio_stop = ts_audio_stop,
};

static int ts_thread_init(struct ts_thread *t)
{
	pthread_condattr_t attr;
	int ret;

	ret = pthread_condattr_init(&attr);
	if (ret)
		return -ret;
	ret = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
	if (!ret)
		ret = pthread_cond_init(&t->cond, &attr);
	pthread_condattr_destroy(&attr);
	if (ret)
		return -ret;
	pthread_mutex_init(&t->lock, NULL);
	return 0;
}

struct gc573_testsrc *gc573_testsrc_create(void)
{
	struct gc573_testsrc *s = calloc(1, sizeof(*s));
	unsigned int i;

	if (!s)
		return NULL;
	if (ts_thread_init(&s->video)) {
		free(s);
		return NULL;
	}
	if (ts_thread_init(&s->audio)) {
		pthread_cond_destroy(&s->video.cond);
		pthread_mutex_destroy(&s->video.lock);
		free(s);
		return NULL;
	}
	for (i = 0; i < TS_TONE_FRAMES; i++) {
		int16_t v = (int16_t)lrint(TS_TONE_AMPLITUDE *
					   sin(2.0 * M_PI * 440.0 * i / TS_RATE));

		s->tone[i * 2] = v;
		s->tone[i * 2 + 1] = v;
	}
	return s;
}

void gc573_testsrc_destroy(struct gc573_testsrc *s)
{
	if (!s)
		return;
	ts_video_stop(s);
	ts_audio_stop(s);
	pthread_cond_destroy(&s->video.cond);
	pthread_mutex_destroy(&s->video.lock);
	pthread_cond_destroy(&s->audio.cond);
	pthread_mutex_destroy(&s->audio.lock);
	free(s);
}

struct gc573_source gc573_testsrc_source(struct gc573_testsrc *s)
{
	return (struct gc573_source) { .ctx = s, .ops = &ts_ops };
}
