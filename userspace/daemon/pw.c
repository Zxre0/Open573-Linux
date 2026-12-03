// SPDX-License-Identifier: GPL-2.0-only
/* PipeWire video and audio source nodes for the capture source.
 *
 * Threads and locks:
 *   loop thread   one pw_thread_loop; owns the core, streams and all
 *                 reconciliation. Source start/stop calls are made only with
 *                 the loop lock held (from the loop or from set_source), so
 *                 they never overlap.
 *   video thread  the source's sink.frame. It never takes the loop lock: a
 *                 video_stop made under the loop lock waits for frame() to
 *                 return, so frame() taking it would deadlock. It takes
 *                 video.lock instead, which the loop holds only briefly while
 *                 changing what frame() looks at (stream, format, deliver).
 *   audio thread  the source's interrupt thread; lock-free ring writer.
 *   data thread   PipeWire's realtime thread; audio process, ring reader.
 * Lock order: loop lock, then video.lock.
 */
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <time.h>

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/video/format-utils.h>
#include <spa/utils/dll.h>
#include <spa/utils/result.h>
#include <spa/utils/ringbuffer.h>

#include "gc573d.h"

#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "the BGR to BGRx conversion assumes a little-endian CPU"
#endif

#define RETRY_NSEC (2 * SPA_NSEC_PER_SEC)
#define MAX_SIZES 3
#define MAX_RATES 10
#define POD_BYTES 8192

#define AUDIO_RATE 48000U
#define AUDIO_CHANNELS 2U
#define AUDIO_FRAME 4U		/* S16LE stereo */
#define AUDIO_PERIOD 480U	/* the source's 10 ms */
#define RING_FRAMES 16384U	/* 341 ms; power of two */
#define RING_BYTES (RING_FRAMES * AUDIO_FRAME)
#define RING_MASK (RING_BYTES - 1)
#ifndef AUDIO_DLL_BW		/* Hz; overridable for experiments */
#define AUDIO_DLL_BW SPA_DLL_BW_MIN
#endif

/* pw_stream_set_rate() and pw_stream_return_buffer() arrived in 1.4; the
 * CI image (Ubuntu 24.04) has 1.0.5.
 */
#ifndef HAVE_STREAM_SET_RATE
#define HAVE_STREAM_SET_RATE PW_CHECK_VERSION(1, 4, 0)
#endif

#define load(p) __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define store(p, v) __atomic_store_n((p), (v), __ATOMIC_RELEASE)
#define bump(p) __atomic_add_fetch((p), 1, __ATOMIC_RELAXED)

struct size_offer {
	unsigned int width, height, max_fps;
};

struct pw_video {
	struct gc573_pw *pw;
	struct pw_stream *stream;
	struct spa_hook listener;
	enum pw_stream_state state;
	bool recreate;			/* stream hit an error: replace it */

	/* Read by frame() under lock; written by the loop under lock. */
	pthread_mutex_t lock;
	bool deliver;
	bool negotiated;
	uint32_t format;
	unsigned int width, height, bpp, stride;
	struct spa_fraction rate;

	/* Loop-owned. */
	bool running, failed;
	unsigned int run_width, run_height, run_fps;
	uint32_t run_gen;
	struct gc573_video_sink sink;
	char error_text[160];

	/* Atomics. */
	uint32_t error_gen;		/* run_gen reported by sink.error */
	uint64_t frames, dropped, source_changes, start_errors, cycles, follower_frames;
	int error;
};

struct pw_audio {
	struct gc573_pw *pw;
	struct pw_stream *stream;
	struct spa_hook listener;
	enum pw_stream_state state;
	bool recreate;

	bool running, failed;		/* loop-owned */
	uint32_t run_gen;
	struct gc573_audio_sink sink;

	/* Ring: written by the source's interrupt thread, read by process(). */
	struct spa_ringbuffer ring;
	uint8_t *ring_data;
	uint64_t last_write_ns;
	bool live;			/* a source is started: underruns count */
	bool resync;			/* reader discards what is queued */

	/* Data-thread state. */
	struct spa_io_position *position;
	struct spa_io_rate_match *rate_match;	/* pre-1.4 fallback */
	struct spa_dll dll;
	bool synced;
	uint32_t target, sync_size;
	double rate;

	/* Atomics. */
	uint32_t error_gen;
	uint64_t periods, overruns, underruns, resyncs, retargets;
	uint32_t quantum;
	int64_t rate_ppb;		/* (rate - 1) * 1e9 */
	uint32_t fill, fill_target;
	int error, rate_error;
};

struct gc573_pw {
	struct pw_thread_loop *loop;
	struct pw_context *context;
	struct pw_core *core;
	struct spa_hook core_listener;
	struct spa_source *timer, *kick, *trigger;
	bool connected, reset, warned;

	bool has_source;
	struct gc573_source source;
	struct size_offer sizes[MAX_SIZES];
	unsigned int n_sizes;
	unsigned int preferred_fps;
	bool formats_dirty;		/* republish once the consumer lets go */

	struct pw_video video;
	struct pw_audio audio;
};

static const uint32_t video_formats[] = {
	SPA_VIDEO_FORMAT_BGR,	/* the source's own layout: plain copy */
	SPA_VIDEO_FORMAT_BGRx,	/* OBS camera source (formats.c) and most consumers */
	SPA_VIDEO_FORMAT_BGRA,
};

static const char *video_format_name(uint32_t format)
{
	switch (format) {
	case SPA_VIDEO_FORMAT_BGR: return "BGR";
	case SPA_VIDEO_FORMAT_BGRx: return "BGRx";
	case SPA_VIDEO_FORMAT_BGRA: return "BGRA";
	default: return "none";
	}
}

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return SPA_TIMESPEC_TO_NSEC(&ts);
}

static void arm_timer(struct gc573_pw *pw, uint64_t nsec)
{
	struct timespec value = {
		.tv_sec = (time_t)(nsec / SPA_NSEC_PER_SEC),
		.tv_nsec = (long)(nsec % SPA_NSEC_PER_SEC),
	};

	pw_loop_update_timer(pw_thread_loop_get_loop(pw->loop), pw->timer, &value, NULL, false);
}

/* ---- offered sizes and formats ------------------------------------------ */

static void compute_sizes(struct gc573_pw *pw, struct size_offer *sizes,
			  unsigned int *count, unsigned int *preferred_fps)
{
	static const struct size_offer all[] = {
		{ 1920, 1080, 60 }, { 1280, 720, 60 }, { 2560, 1440, 0 },
	};
	unsigned int i, n = 0, pw_width = 0, pw_height = 0, pfps = 0;

	if (pw->has_source)
		pw->source.ops->preferred(pw->source.ctx, &pw_width, &pw_height, &pfps);
	for (i = 0; i < SPA_N_ELEMENTS(all); i++) {
		struct size_offer s = all[i];

		if (pw->has_source)
			s.max_fps = pw->source.ops->max_fps(pw->source.ctx, s.width, s.height);
		if (!s.max_fps)
			continue;
		if (s.width == pw_width && s.height == pw_height && n) {
			memmove(&sizes[1], &sizes[0], n * sizeof(*sizes));
			sizes[0] = s;
		} else {
			sizes[n] = s;
		}
		n++;
	}
	*count = n;
	*preferred_fps = pfps;
}

static bool same_sizes(const struct size_offer *a, unsigned int na,
		       const struct size_offer *b, unsigned int nb)
{
	unsigned int i, j;

	if (na != nb)
		return false;
	for (i = 0; i < na; i++) {
		for (j = 0; j < nb; j++)
			if (!memcmp(&a[i], &b[j], sizeof(a[i])))
				break;
		if (j == nb)
			return false;
	}
	return true;
}

static const struct size_offer *find_size(struct gc573_pw *pw, unsigned int width,
					  unsigned int height)
{
	unsigned int i;

	for (i = 0; i < pw->n_sizes; i++)
		if (pw->sizes[i].width == width && pw->sizes[i].height == height)
			return &pw->sizes[i];
	return NULL;
}

/* Frame rates offered per size, capped at max_fps. */
static unsigned int size_rates(const struct size_offer *s, struct spa_fraction *rates)
{
	static const struct spa_fraction high[] = { { 120, 1 }, { 120000, 1001 } };
	static const struct spa_fraction common[] = {
		{ 60, 1 }, { 60000, 1001 }, { 50, 1 }, { 30, 1 }, { 30000, 1001 },
		{ 25, 1 }, { 24, 1 }, { 24000, 1001 },
	};
	unsigned int i, n = 0, count = s->width == 1280 ? 3 : SPA_N_ELEMENTS(common);

	if (s->width == 2560 && s->max_fps > 60)
		for (i = 0; i < SPA_N_ELEMENTS(high); i++)
			rates[n++] = high[i];
	for (i = 0; i < count; i++)
		if ((uint64_t)common[i].num <= (uint64_t)s->max_fps * common[i].denom)
			rates[n++] = common[i];
	if (!n)
		rates[n++] = SPA_FRACTION(s->max_fps, 1);
	return n;
}

/* One EnumFormat per format and size: OBS's camera source reads the format
 * and size as fixed values and the rates as an Enum (camera-portal.c).
 */
static uint32_t build_video_formats(struct gc573_pw *pw, struct spa_pod_builder *b,
				    const struct spa_pod **params)
{
	uint32_t n = 0;
	unsigned int f, i, r;

	for (f = 0; f < SPA_N_ELEMENTS(video_formats); f++) {
		for (i = 0; i < pw->n_sizes; i++) {
			const struct size_offer *s = &pw->sizes[i];
			struct spa_fraction rates[MAX_RATES], def;
			struct spa_pod_frame frame[2];
			unsigned int count = size_rates(s, rates);

			def = rates[0];
			for (r = 0; r < count && i == 0; r++)
				if (rates[r].denom == 1 && rates[r].num == pw->preferred_fps)
					def = rates[r];
			spa_pod_builder_push_object(b, &frame[0], SPA_TYPE_OBJECT_Format,
						    SPA_PARAM_EnumFormat);
			spa_pod_builder_add(b,
				SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
				SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
				SPA_FORMAT_VIDEO_format, SPA_POD_Id(video_formats[f]),
				SPA_FORMAT_VIDEO_size,
				SPA_POD_Rectangle(&SPA_RECTANGLE(s->width, s->height)), 0);
			spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_framerate, 0);
			spa_pod_builder_push_choice(b, &frame[1], SPA_CHOICE_Enum, 0);
			spa_pod_builder_fraction(b, def.num, def.denom);
			for (r = 0; r < count; r++)
				spa_pod_builder_fraction(b, rates[r].num, rates[r].denom);
			spa_pod_builder_pop(b, &frame[1]);
			params[n++] = spa_pod_builder_pop(b, &frame[0]);
		}
	}
	return n;
}

static void publish_video_formats(struct gc573_pw *pw)
{
	uint8_t buffer[POD_BYTES];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
	const struct spa_pod *params[SPA_N_ELEMENTS(video_formats) * MAX_SIZES];
	uint32_t n = build_video_formats(pw, &b, params);

	/* A link holding a format no longer listed renegotiates (impl-link.c). */
	pw->formats_dirty = false;
	pw_stream_update_params(pw->video.stream, params, n);
}

/* ---- video -------------------------------------------------------------- */

static void video_stop_source(struct gc573_pw *pw)
{
	struct pw_video *v = &pw->video;

	if (!v->running)
		return;
	pthread_mutex_lock(&v->lock);
	v->deliver = false;
	pthread_mutex_unlock(&v->lock);
	pw->source.ops->video_stop(pw->source.ctx);
	v->running = false;
	gc573_log(LOG_INFO, "pw: video stopped");
}

static unsigned int video_fps(struct pw_video *v, const struct size_offer *s)
{
	unsigned int fps = s->max_fps;

	if (v->rate.num && v->rate.denom)
		fps = (v->rate.num + v->rate.denom / 2) / v->rate.denom;
	return SPA_CLAMP(fps, 1U, s->max_fps);
}

static void video_reconcile(struct gc573_pw *pw)
{
	struct pw_video *v = &pw->video;
	const struct size_offer *s = NULL;
	unsigned int fps = 0;
	bool want;
	int ret;

	want = v->stream && v->state == PW_STREAM_STATE_STREAMING && v->negotiated &&
		pw->has_source && !v->failed;
	if (want) {
		s = find_size(pw, v->width, v->height);
		want = s != NULL;
	}
	if (want)
		fps = video_fps(v, s);
	if (v->running && (!want || v->run_width != v->width ||
			   v->run_height != v->height || v->run_fps != fps))
		video_stop_source(pw);
	if (!want || v->running)
		return;

	v->run_gen = v->run_gen + 1 ? v->run_gen + 1 : 1;
	pthread_mutex_lock(&v->lock);
	v->deliver = true;
	pthread_mutex_unlock(&v->lock);
	ret = pw->source.ops->video_start(pw->source.ctx, v->width, v->height, fps, &v->sink);
	if (ret < 0) {
		pthread_mutex_lock(&v->lock);
		v->deliver = false;
		pthread_mutex_unlock(&v->lock);
		bump(&v->start_errors);
		store(&v->error, ret);
		v->failed = true;
		snprintf(v->error_text, sizeof(v->error_text),
			 "GC573 capture could not start at %ux%u %u fps: %s",
			 v->width, v->height, fps, strerror(-ret));
		gc573_log(LOG_ERR, "pw: %s", v->error_text);
		pw_stream_set_error(v->stream, ret, "%s", v->error_text);
		return;
	}
	v->running = true;
	v->run_width = v->width;
	v->run_height = v->height;
	v->run_fps = fps;
	gc573_log(LOG_INFO, "pw: video started %ux%u %s at %u fps", v->width, v->height,
		  video_format_name(v->format), fps);
}

/* Four pixels per step from three 32-bit loads: the loop runs at up
 * to 2560x1440 at 120 fps, so avoid byte stores.
 */
static void bgr_to_bgrx(uint32_t *restrict dst, const uint8_t *restrict src, unsigned int n)
{
	unsigned int i = 0;

	for (; i + 4 <= n; i += 4, src += 12) {
		uint32_t a, b, c;

		memcpy(&a, src, 4);
		memcpy(&b, src + 4, 4);
		memcpy(&c, src + 8, 4);
		dst[i] = a | 0xff000000U;
		dst[i + 1] = (a >> 24) | (b << 8) | 0xff000000U;
		dst[i + 2] = (b >> 16) | (c << 16) | 0xff000000U;
		dst[i + 3] = (c >> 8) | 0xff000000U;
	}
	for (; i < n; i++, src += 3)
		dst[i] = src[0] | (uint32_t)src[1] << 8 | (uint32_t)src[2] << 16 | 0xff000000U;
}

static void on_video_frame(void *ctx, const struct gc573_frame *frame)
{
	struct pw_video *v = ctx;
	struct pw_buffer *b;
	struct spa_data *d;
	struct spa_meta_header *h;
	unsigned int y, in_stride = frame->width * 3;

	pthread_mutex_lock(&v->lock);
	if (!v->deliver)
		goto unlock;
	if (frame->width != v->width || frame->height != v->height ||
	    frame->bytes < in_stride * frame->height)
		goto drop;
	b = pw_stream_dequeue_buffer(v->stream);
	if (!b)
		goto drop;
	d = &b->buffer->datas[0];
	if (!d->data || d->maxsize < v->stride * v->height) {
#if HAVE_STREAM_SET_RATE
		pw_stream_return_buffer(v->stream, b);
#else
		d->chunk->size = 0;	/* consumers skip empty buffers */
		pw_stream_queue_buffer(v->stream, b);
#endif
		goto drop;
	}
	if (v->bpp == 3 && v->stride == in_stride) {
		memcpy(d->data, frame->data, (size_t)in_stride * v->height);
	} else {
		for (y = 0; y < v->height; y++) {
			uint8_t *dst = SPA_PTROFF(d->data, (size_t)y * v->stride, uint8_t);
			const uint8_t *src = frame->data + (size_t)y * in_stride;

			if (v->bpp == 3)
				memcpy(dst, src, in_stride);
			else
				bgr_to_bgrx((uint32_t *)dst, src, v->width);
		}
	}
	d->chunk->offset = 0;
	d->chunk->size = v->stride * v->height;
	d->chunk->stride = (int32_t)v->stride;
	d->chunk->flags = 0;
	h = spa_buffer_find_meta_data(b->buffer, SPA_META_Header, sizeof(*h));
	if (h) {
		h->flags = 0;
		h->offset = 0;
		h->pts = (int64_t)frame->monotonic_ns;
		h->dts_offset = 0;
		h->seq = frame->sequence;
	}
	pw_stream_queue_buffer(v->stream, b);
	/* The cycle is started on the loop: pw_stream_trigger_process() from
	 * here would be a cross-thread invoke made while holding the lock the
	 * loop takes in remove_buffer. An eventfd write never blocks.
	 */
	pw_loop_signal_event(pw_thread_loop_get_loop(v->pw->loop), v->pw->trigger);
	bump(&v->frames);
	goto unlock;
drop:
	bump(&v->dropped);
	/* Keep the graph ticking at the source's rate even without a free
	 * buffer: buffers only come back during a cycle, so a driver that
	 * waits for a free buffer before triggering can wait forever.
	 */
	pw_loop_signal_event(pw_thread_loop_get_loop(v->pw->loop), v->pw->trigger);
unlock:
	pthread_mutex_unlock(&v->lock);
}

static void on_video_source_change(void *ctx)
{
	struct pw_video *v = ctx;

	bump(&v->source_changes);
}

static void on_video_error(void *ctx, int error)
{
	struct pw_video *v = ctx;

	store(&v->error, error);
	/* run_gen is stable while the source runs; the loop compares it so a
	 * late report never stops a later start.
	 */
	store(&v->error_gen, v->run_gen);
	pw_loop_signal_event(pw_thread_loop_get_loop(v->pw->loop), v->pw->kick);
}

/* As the graph driver, run one cycle per queued frame to hand it on; as a
 * follower, the driver's next cycle picks the buffer up by itself.
 */
static void on_video_trigger(void *data, uint64_t count)
{
	struct gc573_pw *pw = data;
	struct pw_video *v = &pw->video;

	if (!v->stream || v->state != PW_STREAM_STATE_STREAMING ||
	    !pw_stream_is_driving(v->stream)) {
		bump(&v->follower_frames);
		return;
	}
	for (count = SPA_MIN(count, 2U); count; count--) {
		pw_stream_trigger_process(v->stream);
		bump(&v->cycles);
	}
}

static void on_video_state(void *data, enum pw_stream_state old,
			   enum pw_stream_state state, const char *error)
{
	struct gc573_pw *pw = data;
	struct pw_video *v = &pw->video;

	(void)old;
	v->state = state;
	gc573_log(LOG_INFO, "pw: video stream %s%s%s", pw_stream_state_as_string(state),
		  error ? ": " : "", error ? error : "");
	/* A consumer that pauses or goes away is a restart: forget a failure. */
	if (state != PW_STREAM_STATE_STREAMING && state != PW_STREAM_STATE_ERROR)
		v->failed = false;
	if (state == PW_STREAM_STATE_ERROR) {
		v->recreate = true;
		arm_timer(pw, RETRY_NSEC);
	}
	video_reconcile(pw);
}

static void on_video_param(void *data, uint32_t id, const struct spa_pod *param)
{
	struct gc573_pw *pw = data;
	struct pw_video *v = &pw->video;
	struct spa_video_info_raw info = { 0 };
	uint32_t media_type, media_subtype, n = 0;
	uint8_t buffer[1024];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
	const struct spa_pod *params[2];
	unsigned int bpp, stride;

	if (id != SPA_PARAM_Format)
		return;
	if (!param || spa_format_parse(param, &media_type, &media_subtype) < 0 ||
	    media_type != SPA_MEDIA_TYPE_video || media_subtype != SPA_MEDIA_SUBTYPE_raw ||
	    spa_format_video_raw_parse(param, &info) < 0) {
		if (v->negotiated)
			gc573_log(LOG_INFO, "pw: video format cleared");
		pthread_mutex_lock(&v->lock);
		v->negotiated = false;
		v->deliver = false;
		pthread_mutex_unlock(&v->lock);
		video_reconcile(pw);
		if (pw->formats_dirty) {
			pw->formats_dirty = false;
			publish_video_formats(pw);
		}
		return;
	}
	bpp = info.format == SPA_VIDEO_FORMAT_BGR ? 3 : 4;
	stride = SPA_ROUND_UP_N(info.size.width * bpp, 4);

	/* Stop first if the running capture no longer matches. */
	pthread_mutex_lock(&v->lock);
	v->negotiated = false;
	pthread_mutex_unlock(&v->lock);
	video_reconcile(pw);

	pthread_mutex_lock(&v->lock);
	v->format = info.format;
	v->width = info.size.width;
	v->height = info.size.height;
	v->rate = info.framerate;
	v->bpp = bpp;
	v->stride = stride;
	v->negotiated = true;
	pthread_mutex_unlock(&v->lock);
	gc573_log(LOG_INFO, "pw: video format %s %ux%u %u/%u", video_format_name(info.format),
		  info.size.width, info.size.height, info.framerate.num, info.framerate.denom);

	params[n++] = spa_pod_builder_add_object(&b,
		SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
		SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 2, 8),
		SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1),
		SPA_PARAM_BUFFERS_size, SPA_POD_Int(stride * info.size.height),
		SPA_PARAM_BUFFERS_stride, SPA_POD_Int(stride));
	params[n++] = spa_pod_builder_add_object(&b,
		SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
		SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header),
		SPA_PARAM_META_size, SPA_POD_Int(sizeof(struct spa_meta_header)));
	pw_stream_update_params(v->stream, params, n);
	video_reconcile(pw);
}

/* Barriers: frame() must not be inside a buffer that is going away. */
static void on_video_buffer(void *data, struct pw_buffer *buffer)
{
	struct gc573_pw *pw = data;

	(void)buffer;
	pthread_mutex_lock(&pw->video.lock);
	pthread_mutex_unlock(&pw->video.lock);
}

static const struct pw_stream_events video_events = {
	PW_VERSION_STREAM_EVENTS,
	.state_changed = on_video_state,
	.param_changed = on_video_param,
	.add_buffer = on_video_buffer,
	.remove_buffer = on_video_buffer,
};

static int video_create(struct gc573_pw *pw)
{
	struct pw_video *v = &pw->video;
	uint8_t buffer[POD_BYTES];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
	const struct spa_pod *params[SPA_N_ELEMENTS(video_formats) * MAX_SIZES];
	struct pw_properties *props;
	struct pw_stream *stream;
	uint32_t n;
	int ret;

	/* media.role Camera with Video/Source is what xdg-desktop-portal and
	 * WirePlumber's portal access treat as a camera.
	 */
	props = pw_properties_new(
		PW_KEY_MEDIA_CLASS, "Video/Source",
		PW_KEY_MEDIA_TYPE, "Video",
		PW_KEY_MEDIA_CATEGORY, "Capture",
		PW_KEY_MEDIA_ROLE, "Camera",
		PW_KEY_NODE_NAME, "gc573_video",
		PW_KEY_NODE_DESCRIPTION, "AVerMedia GC573",
		PW_KEY_NODE_NICK, "GC573",
		PW_KEY_DEVICE_ICON_NAME, "camera-video",
		NULL);
	if (!props)
		return -errno;
	stream = pw_stream_new(pw->core, "gc573_video", props);
	if (!stream)
		return -errno;
	pthread_mutex_lock(&v->lock);
	v->stream = stream;
	v->negotiated = false;
	pthread_mutex_unlock(&v->lock);
	v->state = PW_STREAM_STATE_UNCONNECTED;
	v->recreate = false;
	pw->formats_dirty = false;
	pw_stream_add_listener(stream, &v->listener, &video_events, pw);
	n = build_video_formats(pw, &b, params);
	/* No RT_PROCESS: the node runs on this loop, and buffers are queued from
	 * frame() and handed on with pw_stream_trigger_process().
	 */
	ret = pw_stream_connect(stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
				PW_STREAM_FLAG_DRIVER | PW_STREAM_FLAG_MAP_BUFFERS,
				params, n);
	if (ret < 0)
		gc573_log(LOG_ERR, "pw: video stream connect: %s", spa_strerror(ret));
	return ret;
}

static void video_destroy(struct gc573_pw *pw)
{
	struct pw_video *v = &pw->video;
	struct pw_stream *stream = v->stream;

	if (!stream)
		return;
	v->state = PW_STREAM_STATE_UNCONNECTED;
	pthread_mutex_lock(&v->lock);
	v->negotiated = false;
	v->deliver = false;
	pthread_mutex_unlock(&v->lock);
	video_reconcile(pw);
	spa_hook_remove(&v->listener);
	pthread_mutex_lock(&v->lock);
	v->stream = NULL;
	pthread_mutex_unlock(&v->lock);
	pw_stream_destroy(stream);
}

/* ---- audio -------------------------------------------------------------- */

static void audio_stop_source(struct gc573_pw *pw)
{
	struct pw_audio *a = &pw->audio;

	if (!a->running)
		return;
	pw->source.ops->audio_stop(pw->source.ctx);
	store(&a->live, false);
	a->running = false;
	gc573_log(LOG_INFO, "pw: audio stopped");
}

static void audio_reconcile(struct gc573_pw *pw)
{
	struct pw_audio *a = &pw->audio;
	bool want = a->stream && a->state == PW_STREAM_STATE_STREAMING &&
		pw->has_source && !a->failed;
	int ret;

	if (a->running && !want)
		audio_stop_source(pw);
	if (!want || a->running)
		return;
	a->run_gen = a->run_gen + 1 ? a->run_gen + 1 : 1;
	/* The writer is idle here; the reader drops whatever is left. */
	store(&a->resync, true);
	store(&a->live, true);
	ret = pw->source.ops->audio_start(pw->source.ctx, &a->sink);
	if (ret < 0) {
		store(&a->live, false);
		store(&a->error, ret);
		a->failed = true;
		gc573_log(LOG_ERR, "pw: audio capture could not start: %s", strerror(-ret));
		pw_stream_set_error(a->stream, ret, "GC573 audio capture could not start: %s",
				    strerror(-ret));
		return;
	}
	a->running = true;
	gc573_log(LOG_INFO, "pw: audio started");
}

/* Interrupt thread: never block. A full ring drops the whole period. */
static void on_audio_period(void *ctx, const int16_t *samples, unsigned int frames)
{
	struct pw_audio *a = ctx;
	uint32_t index, bytes = frames * AUDIO_FRAME;
	int32_t filled = spa_ringbuffer_get_write_index(&a->ring, &index);

	bump(&a->periods);
	if (filled < 0 || (uint32_t)filled + bytes > RING_BYTES) {
		bump(&a->overruns);
		return;
	}
	spa_ringbuffer_write_data(&a->ring, a->ring_data, RING_BYTES, index & RING_MASK,
				  samples, bytes);
	store(&a->last_write_ns, now_ns());
	spa_ringbuffer_write_update(&a->ring, (int32_t)(index + bytes));
}

static void on_audio_error(void *ctx, int error)
{
	struct pw_audio *a = ctx;

	store(&a->error, error);
	store(&a->error_gen, a->run_gen);
	pw_loop_signal_event(pw_thread_loop_get_loop(a->pw->loop), a->pw->kick);
}

/* Rate matching.
 *
 * The HDMI audio clock is not the graph clock, so the ring slowly fills or
 * drains. The stream's adapter resamples between our port and the graph;
 * its SPA_IO_RateMatch area sets the ratio, and pw_buffer.requested then
 * says how many input frames a cycle consumes. pw_stream_set_rate() (1.4+)
 * writes that area; on older PipeWire we write it ourselves from the pointer
 * io_changed hands over, as module-pipe-tunnel did in 1.0. A spa_dll turns
 * the fill error into a smooth correction, as module-pipe-tunnel,
 * module-pulse-tunnel and module-rtp (when following the graph) do. Being a
 * follower is deliberate: the graph clock stays the sound card's, and only
 * this node pays for the mismatch.
 *
 * The fill seen at process() jumps by 480 frames whenever a period lands;
 * adding the frames the source has produced since its last period (from
 * CLOCK_MONOTONIC) removes that sawtooth, so the loop sees the drift and not
 * the delivery phase. The target leaves one period plus 10 ms of jitter
 * margin above what a cycle takes.
 */
static void audio_silence(struct spa_data *d, uint32_t from, uint32_t to)
{
	if (to > from)
		memset(SPA_PTROFF(d->data, from, void), 0, to - from);
}

static void audio_set_rate(struct pw_audio *a)
{
#if HAVE_STREAM_SET_RATE
	if (pw_stream_set_rate(a->stream, a->rate) < 0)
		store(&a->rate_error, 1);
#else
	/* What pw_stream_set_rate() does, on the io area io_changed handed us. */
	if (!a->rate_match) {
		store(&a->rate_error, 1);
		return;
	}
	a->rate_match->rate = a->rate;
	SPA_FLAG_SET(a->rate_match->flags, SPA_IO_RATE_MATCH_FLAG_ACTIVE);
#endif
}

static void on_audio_process(void *data)
{
	struct gc573_pw *pw = data;
	struct pw_audio *a = &pw->audio;
	struct pw_buffer *b;
	struct spa_data *d;
	uint32_t size, index, want, avail_frames;
	int32_t avail;
	double estimate, error;

	b = pw_stream_dequeue_buffer(a->stream);
	if (!b)
		return;
	d = &b->buffer->datas[0];
	if (!d->data) {
		pw_stream_queue_buffer(a->stream, b);
		return;
	}
	want = (uint32_t)b->requested;
	if (!want)
		want = a->position ? (uint32_t)a->position->clock.duration : 1024;
	want = SPA_MIN(want, d->maxsize / AUDIO_FRAME);
	size = want * AUDIO_FRAME;

	avail = spa_ringbuffer_get_read_index(&a->ring, &index);
	if (__atomic_exchange_n(&a->resync, false, __ATOMIC_ACQ_REL) || avail < 0) {
		index += (uint32_t)SPA_MAX(avail, 0);
		spa_ringbuffer_read_update(&a->ring, (int32_t)index);
		avail = 0;
		a->synced = false;
	}
	if (!load(&a->live)) {
		audio_silence(d, 0, size);
		a->synced = false;
		goto done;
	}
	avail_frames = (uint32_t)avail / AUDIO_FRAME;

	store(&a->quantum, want);
	/* The graph quantum changed (another client asked for a different
	 * latency): move the target and let the loop walk there, rather than
	 * dropping or inserting audio. A shortfall is caught as an underrun.
	 */
	if (a->synced && (want > a->sync_size + 128 || want + 128 < a->sync_size)) {
		a->target = want + 2 * AUDIO_PERIOD;
		a->sync_size = want;
		spa_dll_set_bw(&a->dll, AUDIO_DLL_BW, want, AUDIO_RATE);
		store(&a->fill_target, a->target);
		bump(&a->retargets);
	}
	/* Far too much queued (the consumer stalled): drop back to the target. */
	if (a->synced && avail_frames > 2 * a->target + AUDIO_PERIOD)
		a->synced = false;
	if (!a->synced) {
		uint32_t target = want + 2 * AUDIO_PERIOD;

		/* Prefill to the target before playing, without counting underruns. */
		if (avail_frames < target) {
			audio_silence(d, 0, size);
			store(&a->fill, avail_frames);
			goto done;
		}
		index += (avail_frames - target) * AUDIO_FRAME;
		spa_ringbuffer_read_update(&a->ring, (int32_t)index);
		avail_frames = target;
		a->target = target;
		a->sync_size = want;
		spa_dll_init(&a->dll);
		spa_dll_set_bw(&a->dll, AUDIO_DLL_BW, want, AUDIO_RATE);
		a->rate = 1.0;
		a->synced = true;
		store(&a->fill_target, target);
		bump(&a->resyncs);
	}

	if (avail_frames < want) {
		/* Underrun: play what is there and prefill again. */
		bump(&a->underruns);
		spa_ringbuffer_read_data(&a->ring, a->ring_data, RING_BYTES, index & RING_MASK,
					 d->data, avail_frames * AUDIO_FRAME);
		audio_silence(d, avail_frames * AUDIO_FRAME, size);
		spa_ringbuffer_read_update(&a->ring, (int32_t)(index + avail_frames * AUDIO_FRAME));
		a->synced = false;
		store(&a->fill, 0U);
		goto done;
	}

	{
		uint64_t since = now_ns() - load(&a->last_write_ns);
		double pending = (double)since * AUDIO_RATE / SPA_NSEC_PER_SEC;

		estimate = avail_frames + SPA_MIN(pending, (double)AUDIO_PERIOD);
		/* Same reference point for the target: mid-period. */
		error = (double)a->target + AUDIO_PERIOD / 2.0 - estimate;
		error = SPA_CLAMP(error, -(double)AUDIO_PERIOD, (double)AUDIO_PERIOD);
		a->rate = 1.0 / spa_dll_update(&a->dll, error);
		audio_set_rate(a);
		store(&a->fill, (uint32_t)estimate);
		store(&a->rate_ppb, (int64_t)llround((a->rate - 1.0) * 1e9));
	}
	spa_ringbuffer_read_data(&a->ring, a->ring_data, RING_BYTES, index & RING_MASK,
				 d->data, size);
	spa_ringbuffer_read_update(&a->ring, (int32_t)(index + size));
done:
	d->chunk->offset = 0;
	d->chunk->size = size;
	d->chunk->stride = AUDIO_FRAME;
	b->size = want;
	pw_stream_queue_buffer(a->stream, b);
}

static void on_audio_io(void *data, uint32_t id, void *area, uint32_t size)
{
	struct gc573_pw *pw = data;

	if (id == SPA_IO_Position)
		pw->audio.position = size >= sizeof(struct spa_io_position) ? area : NULL;
	else if (id == SPA_IO_RateMatch)
		pw->audio.rate_match = size >= sizeof(struct spa_io_rate_match) ? area : NULL;
}

static void on_audio_state(void *data, enum pw_stream_state old,
			   enum pw_stream_state state, const char *error)
{
	struct gc573_pw *pw = data;
	struct pw_audio *a = &pw->audio;

	(void)old;
	a->state = state;
	gc573_log(LOG_INFO, "pw: audio stream %s%s%s", pw_stream_state_as_string(state),
		  error ? ": " : "", error ? error : "");
	if (state != PW_STREAM_STATE_STREAMING && state != PW_STREAM_STATE_ERROR)
		a->failed = false;
	if (state == PW_STREAM_STATE_ERROR) {
		a->recreate = true;
		arm_timer(pw, RETRY_NSEC);
	}
	audio_reconcile(pw);
}

static const struct pw_stream_events audio_events = {
	PW_VERSION_STREAM_EVENTS,
	.state_changed = on_audio_state,
	.io_changed = on_audio_io,
	.process = on_audio_process,
};

static int audio_create(struct gc573_pw *pw)
{
	struct pw_audio *a = &pw->audio;
	uint8_t buffer[1024];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
	struct spa_audio_info_raw info = {
		.format = SPA_AUDIO_FORMAT_S16_LE, .rate = AUDIO_RATE, .channels = AUDIO_CHANNELS,
		.position = { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR },
	};
	const struct spa_pod *params[1];
	struct pw_properties *props;
	struct pw_stream *stream;
	int ret;

	/* A capture card is not a microphone: stay below real sources when
	 * WirePlumber picks the default.
	 */
	props = pw_properties_new(
		PW_KEY_MEDIA_CLASS, "Audio/Source",
		PW_KEY_MEDIA_TYPE, "Audio",
		PW_KEY_MEDIA_CATEGORY, "Capture",
		PW_KEY_NODE_NAME, "gc573_audio",
		PW_KEY_NODE_DESCRIPTION, "AVerMedia GC573 HDMI Audio",
		PW_KEY_NODE_NICK, "GC573",
		PW_KEY_PRIORITY_SESSION, "100",
		PW_KEY_DEVICE_ICON_NAME, "audio-card",
		NULL);
	if (!props)
		return -errno;
	stream = pw_stream_new(pw->core, "gc573_audio", props);
	if (!stream)
		return -errno;
	a->stream = stream;
	a->state = PW_STREAM_STATE_UNCONNECTED;
	a->recreate = false;
	a->position = NULL;
	a->rate_match = NULL;
	pw_stream_add_listener(stream, &a->listener, &audio_events, pw);
	params[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info);
	ret = pw_stream_connect(stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
				PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS,
				params, 1);
	if (ret < 0)
		gc573_log(LOG_ERR, "pw: audio stream connect: %s", spa_strerror(ret));
	return ret;
}

static void audio_destroy(struct gc573_pw *pw)
{
	struct pw_audio *a = &pw->audio;
	struct pw_stream *stream = a->stream;

	if (!stream)
		return;
	a->state = PW_STREAM_STATE_UNCONNECTED;
	audio_reconcile(pw);
	spa_hook_remove(&a->listener);
	a->stream = NULL;
	pw_stream_destroy(stream);
}

/* ---- connection --------------------------------------------------------- */

static void on_core_info(void *data, const struct pw_core_info *info)
{
	struct gc573_pw *pw = data;

	if (!pw->connected)
		gc573_log(LOG_INFO, "pw: connected to PipeWire %s", info->version);
	pw->connected = true;
	pw->warned = false;
}

static void on_core_error(void *data, uint32_t id, int seq, int res, const char *message)
{
	struct gc573_pw *pw = data;

	(void)seq;
	if (id != PW_ID_CORE) {
		gc573_log(LOG_WARNING, "pw: object %u error: %s", id, message);
		return;
	}
	gc573_log(res == -EPIPE ? LOG_INFO : LOG_WARNING, "pw: core error: %s (%s)",
		  message, spa_strerror(res));
	/* Not from inside the core's own callback: tear down from the timer. */
	pw->reset = true;
	arm_timer(pw, 1);
}

static const struct pw_core_events core_events = {
	PW_VERSION_CORE_EVENTS,
	.info = on_core_info,
	.error = on_core_error,
};

static void teardown(struct gc573_pw *pw)
{
	video_destroy(pw);
	audio_destroy(pw);
	if (pw->core) {
		spa_hook_remove(&pw->core_listener);
		pw_core_disconnect(pw->core);
		pw->core = NULL;
	}
	if (pw->connected)
		gc573_log(LOG_INFO, "pw: disconnected from PipeWire");
	pw->connected = false;
}

/* Bring the connection and both streams to where they should be. */
static void maintain(struct gc573_pw *pw)
{
	if (pw->reset) {
		pw->reset = false;
		teardown(pw);
		arm_timer(pw, RETRY_NSEC);
		return;
	}
	if (!pw->core) {
		pw->core = pw_context_connect(pw->context, NULL, 0);
		if (!pw->core) {
			if (!pw->warned)
				gc573_log(LOG_INFO, "pw: PipeWire not available (%s), retrying",
					  strerror(errno));
			pw->warned = true;
			arm_timer(pw, RETRY_NSEC);
			return;
		}
		pw_core_add_listener(pw->core, &pw->core_listener, &core_events, pw);
	}
	if (pw->video.recreate)
		video_destroy(pw);
	if (pw->audio.recreate)
		audio_destroy(pw);
	if ((!pw->video.stream && video_create(pw) < 0) ||
	    (!pw->audio.stream && audio_create(pw) < 0)) {
		pw->reset = true;
		arm_timer(pw, RETRY_NSEC);
	}
}

static void on_timer(void *data, uint64_t expirations)
{
	(void)expirations;
	maintain(data);
}

/* Errors reported from the source's threads, handled on the loop. */
static void on_kick(void *data, uint64_t count)
{
	struct gc573_pw *pw = data;
	struct pw_video *v = &pw->video;
	struct pw_audio *a = &pw->audio;
	uint32_t gen;

	(void)count;
	gen = __atomic_exchange_n(&v->error_gen, 0, __ATOMIC_ACQ_REL);
	if (gen && v->running && gen == v->run_gen) {
		gc573_log(LOG_ERR, "pw: video source error: %s", strerror(-load(&v->error)));
		v->failed = true;
		video_reconcile(pw);
	}
	gen = __atomic_exchange_n(&a->error_gen, 0, __ATOMIC_ACQ_REL);
	if (gen && a->running && gen == a->run_gen) {
		gc573_log(LOG_ERR, "pw: audio source error: %s", strerror(-load(&a->error)));
		a->failed = true;
		audio_reconcile(pw);
	}
}

/* ---- public ------------------------------------------------------------- */

int gc573_pw_create(struct gc573_pw **out)
{
	struct gc573_pw *pw;
	struct pw_loop *loop;
	int ret = -ENOMEM;

	pw_init(NULL, NULL);
	pw = calloc(1, sizeof(*pw));
	if (!pw)
		goto fail;
	pthread_mutex_init(&pw->video.lock, NULL);
	pw->video.pw = pw;
	pw->audio.pw = pw;
	pw->video.sink = (struct gc573_video_sink) {
		.ctx = &pw->video, .frame = on_video_frame,
		.source_change = on_video_source_change, .error = on_video_error,
	};
	pw->audio.sink = (struct gc573_audio_sink) {
		.ctx = &pw->audio, .period = on_audio_period, .error = on_audio_error,
	};
	pw->audio.ring_data = calloc(1, RING_BYTES);
	if (!pw->audio.ring_data)
		goto fail;
	spa_ringbuffer_init(&pw->audio.ring);
	pw->audio.rate = 1.0;
	compute_sizes(pw, pw->sizes, &pw->n_sizes, &pw->preferred_fps);

	pw->loop = pw_thread_loop_new("gc573-pw", NULL);
	if (!pw->loop)
		goto fail_errno;
	loop = pw_thread_loop_get_loop(pw->loop);
	pw->context = pw_context_new(loop, NULL, 0);
	if (!pw->context)
		goto fail_errno;
	pw->timer = pw_loop_add_timer(loop, on_timer, pw);
	pw->kick = pw_loop_add_event(loop, on_kick, pw);
	pw->trigger = pw_loop_add_event(loop, on_video_trigger, pw);
	if (!pw->timer || !pw->kick || !pw->trigger)
		goto fail_errno;
	ret = pw_thread_loop_start(pw->loop);
	if (ret < 0)
		goto fail;
	pw_thread_loop_lock(pw->loop);
	maintain(pw);
	pw_thread_loop_unlock(pw->loop);
	*out = pw;
	return 0;

fail_errno:
	ret = errno ? -errno : -ENOMEM;
fail:
	gc573_log(LOG_ERR, "pw: setup failed: %s", strerror(-ret));
	if (pw) {
		if (pw->context)
			pw_context_destroy(pw->context);
		if (pw->loop)
			pw_thread_loop_destroy(pw->loop);
		free(pw->audio.ring_data);
		pthread_mutex_destroy(&pw->video.lock);
		free(pw);
	}
	pw_deinit();
	return ret;
}

void gc573_pw_set_source(struct gc573_pw *pw, const struct gc573_source *source)
{
	struct size_offer sizes[MAX_SIZES];
	unsigned int n, pfps;

	pw_thread_loop_lock(pw->loop);
	video_stop_source(pw);
	audio_stop_source(pw);
	pw->has_source = source != NULL;
	if (source)
		pw->source = *source;
	else
		memset(&pw->source, 0, sizeof(pw->source));
	/* A failure belonged to the old source. */
	pw->video.failed = false;
	pw->audio.failed = false;

	compute_sizes(pw, sizes, &n, &pfps);
	if (!same_sizes(sizes, n, pw->sizes, pw->n_sizes)) {
		memcpy(pw->sizes, sizes, sizeof(sizes));
		pw->n_sizes = n;
		pw->preferred_fps = pfps;
		gc573_log(LOG_INFO, "pw: offered sizes changed (%u)", n);
		/* A consumer whose format is still offered carries over: a new
		 * list now would make its link renegotiate (impl-link.c) and
		 * interrupt it for nothing. Publish once it lets go.
		 */
		if (pw->video.stream && pw->video.negotiated &&
		    find_size(pw, pw->video.width, pw->video.height))
			pw->formats_dirty = true;
		else if (pw->video.stream)
			publish_video_formats(pw);
	}
	/* Starts on the new source if the negotiated size is still offered;
	 * otherwise the republished list makes the consumer renegotiate.
	 */
	video_reconcile(pw);
	audio_reconcile(pw);
	pw_thread_loop_unlock(pw->loop);
}

static const char *stream_state(struct pw_stream *stream, enum pw_stream_state state)
{
	return stream ? pw_stream_state_as_string(state) : "none";
}

void gc573_pw_status(struct gc573_pw *pw, FILE *out)
{
	struct pw_video *v = &pw->video;
	struct pw_audio *a = &pw->audio;

	pw_thread_loop_lock(pw->loop);
	fprintf(out, "pw_connected=%d\n", pw->connected);
	fprintf(out, "pw_source=%d\n", pw->has_source);
	fprintf(out, "pw_video_state=%s\n", stream_state(v->stream, v->state));
	fprintf(out, "pw_video_node_id=%d\n",
		v->stream ? (int)pw_stream_get_node_id(v->stream) : -1);
	pthread_mutex_lock(&v->lock);
	fprintf(out, "pw_video_format=%s\n", v->negotiated ? video_format_name(v->format) : "none");
	fprintf(out, "pw_video_width=%u\n", v->negotiated ? v->width : 0);
	fprintf(out, "pw_video_height=%u\n", v->negotiated ? v->height : 0);
	fprintf(out, "pw_video_rate=%u/%u\n", v->negotiated ? v->rate.num : 0,
		v->negotiated ? v->rate.denom : 1);
	pthread_mutex_unlock(&v->lock);
	fprintf(out, "pw_video_fps=%u\n", v->running ? v->run_fps : 0);
	fprintf(out, "pw_video_running=%d\n", v->running);
	fprintf(out, "pw_video_driving=%d\n",
		v->stream && v->state == PW_STREAM_STATE_STREAMING ?
		pw_stream_is_driving(v->stream) : 0);
	fprintf(out, "pw_video_frames=%llu\n", (unsigned long long)load(&v->frames));
	fprintf(out, "pw_video_dropped=%llu\n", (unsigned long long)load(&v->dropped));
	fprintf(out, "pw_video_cycles=%llu\n", (unsigned long long)load(&v->cycles));
	fprintf(out, "pw_video_follower_frames=%llu\n",
		(unsigned long long)load(&v->follower_frames));
	fprintf(out, "pw_video_source_changes=%llu\n",
		(unsigned long long)load(&v->source_changes));
	fprintf(out, "pw_video_start_errors=%llu\n", (unsigned long long)load(&v->start_errors));
	fprintf(out, "pw_video_error=%d\n", load(&v->error));
	fprintf(out, "pw_video_failed=%d\n", v->failed);
	fprintf(out, "pw_audio_state=%s\n", stream_state(a->stream, a->state));
	fprintf(out, "pw_audio_node_id=%d\n",
		a->stream ? (int)pw_stream_get_node_id(a->stream) : -1);
	fprintf(out, "pw_audio_running=%d\n", a->running);
	fprintf(out, "pw_audio_periods=%llu\n", (unsigned long long)load(&a->periods));
	fprintf(out, "pw_audio_overruns=%llu\n", (unsigned long long)load(&a->overruns));
	fprintf(out, "pw_audio_underruns=%llu\n", (unsigned long long)load(&a->underruns));
	fprintf(out, "pw_audio_resyncs=%llu\n", (unsigned long long)load(&a->resyncs));
	fprintf(out, "pw_audio_retargets=%llu\n", (unsigned long long)load(&a->retargets));
	fprintf(out, "pw_audio_quantum=%u\n", load(&a->quantum));
	fprintf(out, "pw_audio_fill=%u\n", load(&a->fill));
	fprintf(out, "pw_audio_fill_target=%u\n", load(&a->fill_target) + AUDIO_PERIOD / 2);
	fprintf(out, "pw_audio_rate_correction=%.6f\n", 1.0 + load(&a->rate_ppb) / 1e9);
	fprintf(out, "pw_audio_rate_match=%s\n", load(&a->rate_error) ? "unsupported" : "ok");
	fprintf(out, "pw_audio_error=%d\n", load(&a->error));
	pw_thread_loop_unlock(pw->loop);
}

void gc573_pw_destroy(struct gc573_pw *pw)
{
	if (!pw)
		return;
	pw_thread_loop_lock(pw->loop);
	video_stop_source(pw);
	audio_stop_source(pw);
	pw->has_source = false;
	teardown(pw);
	pw_thread_loop_unlock(pw->loop);
	pw_thread_loop_stop(pw->loop);
	pw_loop_destroy_source(pw_thread_loop_get_loop(pw->loop), pw->timer);
	pw_loop_destroy_source(pw_thread_loop_get_loop(pw->loop), pw->kick);
	pw_loop_destroy_source(pw_thread_loop_get_loop(pw->loop), pw->trigger);
	pw_context_destroy(pw->context);
	pw_thread_loop_destroy(pw->loop);
	free(pw->audio.ring_data);
	pthread_mutex_destroy(&pw->video.lock);
	free(pw);
	pw_deinit();
}
