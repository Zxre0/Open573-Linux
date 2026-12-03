// SPDX-License-Identifier: GPL-2.0-only
/* Publish the test source through pw.c for SECONDS, then print the status.
 *
 *   pw_demo SECONDS [--status-every S] [--swap S] [--fail-start]
 *                   [--swap-same] [--error-after FRAMES] [--no-source]
 *
 * --swap S cycles the attached source every S seconds through: a fresh test
 * source, a 720p-only wrapper (forces renegotiation of 1080p consumers),
 * no source, and back. Each replaced test source is destroyed right after
 * gc573_pw_set_source() returns, as the daemon does.
 * --swap-same swaps between fresh full test sources only (pure carry-over).
 * --fail-start makes video_start fail; --error-after reports sink.error from
 * the source thread after FRAMES frames.
 */
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "gc573d.h"

static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;

void gc573_log(int priority, const char *format, ...)
{
	struct timespec ts;
	va_list args;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	pthread_mutex_lock(&log_lock);
	fprintf(stderr, "<%d>%ld.%03ld ", priority, (long)ts.tv_sec, ts.tv_nsec / 1000000);
	va_start(args, format);
	vfprintf(stderr, format, args);
	va_end(args);
	fputc('\n', stderr);
	pthread_mutex_unlock(&log_lock);
}

/* A source wrapper that can restrict sizes and inject failures. */
struct wrap {
	struct gc573_source inner;
	bool only_720p, fail_start;
	unsigned long error_after, frames;
	struct gc573_video_sink sink;
};

static unsigned int wrap_max_fps(void *ctx, unsigned int width, unsigned int height)
{
	struct wrap *w = ctx;

	if (w->only_720p && width != 1280)
		return 0;
	return w->inner.ops->max_fps(w->inner.ctx, width, height);
}

static void wrap_preferred(void *ctx, unsigned int *width, unsigned int *height,
			   unsigned int *fps)
{
	struct wrap *w = ctx;

	w->inner.ops->preferred(w->inner.ctx, width, height, fps);
	if (w->only_720p) {
		*width = 1280;
		*height = 720;
	}
}

static void wrap_frame(void *ctx, const struct gc573_frame *frame)
{
	struct wrap *w = ctx;

	w->sink.frame(w->sink.ctx, frame);
	if (w->error_after && ++w->frames == w->error_after)
		w->sink.error(w->sink.ctx, -EIO);
}

static void wrap_source_change(void *ctx)
{
	struct wrap *w = ctx;

	w->sink.source_change(w->sink.ctx);
}

static void wrap_error(void *ctx, int error)
{
	struct wrap *w = ctx;

	w->sink.error(w->sink.ctx, error);
}

static int wrap_video_start(void *ctx, unsigned int width, unsigned int height,
			    unsigned int fps, const struct gc573_video_sink *sink)
{
	static const struct gc573_video_sink inner_sink = {
		.frame = wrap_frame, .source_change = wrap_source_change, .error = wrap_error,
	};
	struct gc573_video_sink s = inner_sink;
	struct wrap *w = ctx;

	if (w->fail_start)
		return -EIO;
	if (!wrap_max_fps(ctx, width, height))
		return -EINVAL;
	w->sink = *sink;
	w->frames = 0;
	s.ctx = w;
	return w->inner.ops->video_start(w->inner.ctx, width, height, fps, &s);
}

static void wrap_video_stop(void *ctx)
{
	struct wrap *w = ctx;

	w->inner.ops->video_stop(w->inner.ctx);
}

static int wrap_audio_start(void *ctx, const struct gc573_audio_sink *sink)
{
	struct wrap *w = ctx;

	return w->inner.ops->audio_start(w->inner.ctx, sink);
}

static void wrap_audio_stop(void *ctx)
{
	struct wrap *w = ctx;

	w->inner.ops->audio_stop(w->inner.ctx);
}

static const struct gc573_source_ops wrap_ops = {
	.max_fps = wrap_max_fps, .preferred = wrap_preferred,
	.video_start = wrap_video_start, .video_stop = wrap_video_stop,
	.audio_start = wrap_audio_start, .audio_stop = wrap_audio_stop,
};

static volatile sig_atomic_t quit;

static void on_signal(int sig)
{
	(void)sig;
	quit = 1;
}

static double now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void usage(void)
{
	fprintf(stderr, "usage: pw_demo SECONDS [--status-every S] [--swap S] "
		"[--swap-same] [--fail-start] [--error-after FRAMES] [--no-source]\n");
	exit(2);
}

int main(int argc, char **argv)
{
	double seconds, status_every = 0, swap_every = 0, start, next_status, next_swap;
	bool no_source = false, fail_start = false, swap_same = false;
	unsigned long error_after = 0;
	struct gc573_testsrc *testsrc;
	struct gc573_source source;
	struct gc573_pw *pw;
	struct wrap wraps[2] = { 0 }, *wrap = &wraps[0];
	unsigned int phase = 0;
	int i, ret;

	if (argc < 2)
		usage();
	seconds = atof(argv[1]);
	for (i = 2; i < argc; i++) {
		if (!strcmp(argv[i], "--status-every") && i + 1 < argc)
			status_every = atof(argv[++i]);
		else if (!strcmp(argv[i], "--swap") && i + 1 < argc)
			swap_every = atof(argv[++i]);
		else if (!strcmp(argv[i], "--error-after") && i + 1 < argc)
			error_after = strtoul(argv[++i], NULL, 0);
		else if (!strcmp(argv[i], "--swap-same"))
			swap_same = true;
		else if (!strcmp(argv[i], "--fail-start"))
			fail_start = true;
		else if (!strcmp(argv[i], "--no-source"))
			no_source = true;
		else
			usage();
	}
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);

	testsrc = gc573_testsrc_create();
	if (!testsrc) {
		fprintf(stderr, "pw_demo: testsrc: out of memory\n");
		return 1;
	}
	ret = gc573_pw_create(&pw);
	if (ret < 0) {
		fprintf(stderr, "pw_demo: gc573_pw_create: %s\n", strerror(-ret));
		gc573_testsrc_destroy(testsrc);
		return 1;
	}
	source = gc573_testsrc_source(testsrc);
	wrap->inner = source;
	wrap->fail_start = fail_start;
	wrap->error_after = error_after;
	if (fail_start || error_after)
		source = (struct gc573_source) { .ctx = wrap, .ops = &wrap_ops };
	if (!no_source)
		gc573_pw_set_source(pw, &source);

	start = now_s();
	next_status = status_every ? start + status_every : 1e300;
	next_swap = swap_every ? start + swap_every : 1e300;
	while (!quit && now_s() - start < seconds) {
		struct timespec tick = { 0, 50 * 1000 * 1000 };

		nanosleep(&tick, NULL);
		if (now_s() >= next_status) {
			printf("--- t=%.1f\n", now_s() - start);
			gc573_pw_status(pw, stdout);
			fflush(stdout);
			next_status += status_every;
		}
		if (now_s() >= next_swap) {
			struct gc573_testsrc *old = testsrc;

			/* 0: 720p-only wrapper, 1: none, 2: fresh full source. */
			if (swap_same)
				phase = 2;
			testsrc = gc573_testsrc_create();
			if (!testsrc) {
				testsrc = old;
				break;
			}
			/* The attached wrapper stays intact until set_source returns. */
			wrap = wrap == &wraps[0] ? &wraps[1] : &wraps[0];
			*wrap = (struct wrap) {
				.inner = gc573_testsrc_source(testsrc), .only_720p = true,
			};
			source = phase == 0 ? (struct gc573_source) { .ctx = wrap, .ops = &wrap_ops } :
				gc573_testsrc_source(testsrc);
			gc573_log(6, "demo: swap to %s", phase == 0 ? "720p-only source" :
				  phase == 1 ? "no source" : "full source");
			gc573_pw_set_source(pw, phase == 1 ? NULL : &source);
			gc573_testsrc_destroy(old);
			phase = (phase + 1) % 3;
			next_swap += swap_every;
		}
	}
	gc573_pw_status(pw, stdout);
	gc573_pw_set_source(pw, NULL);
	gc573_pw_destroy(pw);
	gc573_testsrc_destroy(testsrc);
	return 0;
}
