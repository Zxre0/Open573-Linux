// SPDX-License-Identifier: GPL-2.0-only
/* Control socket: requests, replies, argument checking, and status staying
 * answerable while a mode request is still running. Built by tools/test.sh.
 */
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "gc573d.h"

static unsigned int rgb_calls, last_mode, last_color, last_brightness;
static int rgb_result, mode_result;
static enum gc573_mode requested_mode;

static void test_status(void *ctx, FILE *out)
{
	(void)ctx;
	fputs("daemon_state=ready\ninput_present=1\n", out);
}

static int test_rgb(void *ctx, unsigned int mode, unsigned int color, unsigned int brightness)
{
	(void)ctx;
	rgb_calls++;
	last_mode = mode;
	last_color = color;
	last_brightness = brightness;
	return rgb_result;
}

static sem_t mode_entered, mode_release;
static bool mode_blocks;

static int test_mode(void *ctx, enum gc573_mode mode, char *message, size_t size)
{
	(void)ctx;
	requested_mode = mode;
	if (mode_blocks) {
		sem_post(&mode_entered);
		sem_wait(&mode_release);
	}
	if (mode_result < 0)
		snprintf(message, size, "refused for the test");
	return mode_result;
}

int gc573_mode_parse(const char *name, enum gc573_mode *mode)
{
	if (!strcmp(name, "capture"))
		*mode = GC573_MODE_CAPTURE;
	else if (!strcmp(name, "scaled"))
		*mode = GC573_MODE_SCALED;
	else
		return -EINVAL;
	return 0;
}

/* The listening socket is non-blocking, so give the client time to connect. */
static void *serve_one(void *control)
{
	const struct timespec pause = { .tv_nsec = 20000000 };

	nanosleep(&pause, NULL);
	gc573_control_serve(control);
	return NULL;
}

/* One request against a server thread; returns the reply text. */
static char *ask(struct gc573_control *control, const char *path, const char *line)
{
	pthread_t server;
	char *reply = NULL;
	size_t length = 0;
	FILE *memory = open_memstream(&reply, &length);

	assert(memory);
	assert(!pthread_create(&server, NULL, serve_one, control));
	assert(!gc573_control_request(path, line, memory));
	pthread_join(server, NULL);
	fclose(memory);
	return reply;
}

static const char *slow_path;

static void *slow_mode_client(void *unused)
{
	char *reply = NULL;
	size_t length = 0;
	FILE *memory = open_memstream(&reply, &length);

	(void)unused;
	assert(memory && !gc573_control_request(slow_path, "mode scaled", memory));
	fclose(memory);
	return reply;
}

int main(void)
{
	const struct gc573_control_handlers handlers = {
		.status = test_status, .rgb = test_rgb, .mode = test_mode,
	};
	char directory[] = "/tmp/gc573-control-XXXXXX", path[128], *reply;
	struct gc573_control *control;
	struct stat info;
	FILE *sink;

	assert(mkdtemp(directory));
	snprintf(path, sizeof(path), "%s/control.sock", directory);
	assert(!gc573_control_create(&control, path, &handlers));
	assert(!stat(path, &info) && (info.st_mode & 0777) == 0600);

	reply = ask(control, path, "status");
	assert(!strcmp(reply, "daemon_state=ready\ninput_present=1\n"));
	free(reply);
	reply = ask(control, path, "version");
	assert(!strcmp(reply, "ok " GC573D_VERSION "\n"));
	free(reply);

	reply = ask(control, path, "rgb 1 0xff8000 75");
	assert(!strcmp(reply, "ok\n") && rgb_calls == 1 && last_mode == 1 &&
	       last_color == 0xff8000 && last_brightness == 75);
	free(reply);
	reply = ask(control, path, "rgb 0 16777215 100");
	assert(!strcmp(reply, "ok\n") && last_color == 0xffffff);
	free(reply);
	/* Out-of-range and malformed arguments never reach the handler. */
	{
		static const char * const bad[] = {
			"rgb 3 0 0", "rgb 0 0x1000000 0", "rgb 0 0 101", "rgb 0 0", "rgb 0 0 0 0",
			"rgb -1 0 0", "rgb x 0 0", "rgb",
		};
		unsigned int i;

		for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
			reply = ask(control, path, bad[i]);
			assert(!strncmp(reply, "error: ", 7) && rgb_calls == 2);
			free(reply);
		}
	}
	rgb_result = -ENODEV;
	reply = ask(control, path, "rgb 2 0 0");
	assert(!strncmp(reply, "error: ", 7) && rgb_calls == 3);
	free(reply);

	reply = ask(control, path, "mode scaled");
	assert(!strcmp(reply, "ok\n") && requested_mode == GC573_MODE_SCALED);
	free(reply);
	mode_result = GC573_STARTUP_WAITING;
	reply = ask(control, path, "mode capture");
	assert(!strncmp(reply, "ok waiting: ", 12) && requested_mode == GC573_MODE_CAPTURE);
	free(reply);
	mode_result = -EIO;
	reply = ask(control, path, "mode capture");
	assert(!strcmp(reply, "error: refused for the test\n"));
	free(reply);
	reply = ask(control, path, "mode sideways");
	assert(!strncmp(reply, "error: ", 7));
	free(reply);
	reply = ask(control, path, "mode");
	assert(!strncmp(reply, "error: ", 7));
	free(reply);
	reply = ask(control, path, "reboot");
	assert(!strcmp(reply, "error: unknown request\n"));
	free(reply);
	reply = ask(control, path, "");
	assert(!strncmp(reply, "error: ", 7));
	free(reply);

	/* A mode switch takes as long as the checked startup; status must
	 * still be answered meanwhile, and destroy waits for the slow client.
	 */
	{
		pthread_t client;
		void *slow_reply;

		mode_result = 0;
		mode_blocks = true;
		slow_path = path;
		sem_init(&mode_entered, 0, 0);
		sem_init(&mode_release, 0, 0);
		assert(!pthread_create(&client, NULL, slow_mode_client, NULL));
		while (sem_trywait(&mode_entered)) {
			const struct timespec pause = { .tv_nsec = 5000000 };

			gc573_control_serve(control);
			nanosleep(&pause, NULL);
		}
		reply = ask(control, path, "status");
		assert(!strcmp(reply, "daemon_state=ready\ninput_present=1\n"));
		free(reply);
		sem_post(&mode_release);
		pthread_join(client, &slow_reply);
		assert(!strcmp(slow_reply, "ok\n"));
		free(slow_reply);
		mode_blocks = false;
	}

	gc573_control_destroy(control);
	assert(stat(path, &info) && errno == ENOENT);
	sink = fopen("/dev/null", "w");
	assert(gc573_control_request(path, "status", sink) == -ENOENT);
	fclose(sink);
	rmdir(directory);
	puts("control_test: ok");
	return 0;
}
