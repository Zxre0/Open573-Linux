// SPDX-License-Identifier: GPL-2.0-only
/* Control socket: one request line per connection, reply until EOF.
 * The socket has mode 0600, so only the account running the daemon can
 * reach it. Each client is answered on its own thread, because a mode
 * switch replies only once the checked startup has run and status readers
 * must not wait behind it.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#include "gc573d.h"

#define LINE_BYTES 256
#define MAX_CLIENTS 16

struct gc573_control {
	int fd;
	char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
	struct gc573_control_handlers handlers;
	pthread_mutex_t lock;
	pthread_cond_t idle;
	unsigned int clients; /* threads still answering */
};

struct control_client {
	struct gc573_control *control;
	int fd;
};

int gc573_control_path(char *path, size_t size)
{
	const char *service = getenv("RUNTIME_DIRECTORY"), *runtime = getenv("XDG_RUNTIME_DIR");
	int used;

	/* systemd passes RuntimeDirectory= as a colon-separated list. */
	if (service && service[0] == '/')
		used = snprintf(path, size, "%.*s/control.sock", (int)strcspn(service, ":"), service);
	else if (runtime && runtime[0] == '/')
		used = snprintf(path, size, "%s/gc573/control.sock", runtime);
	else
		return -ENOENT;
	return (size_t)used >= size ? -ENAMETOOLONG : 0;
}

static int control_address(const char *path, struct sockaddr_un *address)
{
	if (strlen(path) >= sizeof(address->sun_path))
		return -ENAMETOOLONG;
	memset(address, 0, sizeof(*address));
	address->sun_family = AF_UNIX;
	strcpy(address->sun_path, path);
	return 0;
}

int gc573_control_create(struct gc573_control **out, const char *path,
			 const struct gc573_control_handlers *handlers)
{
	struct gc573_control *control;
	struct sockaddr_un address;
	mode_t previous;
	int ret;

	ret = control_address(path, &address);
	if (ret)
		return ret;
	control = calloc(1, sizeof(*control));
	if (!control)
		return -ENOMEM;
	control->handlers = *handlers;
	strcpy(control->path, path);
	pthread_mutex_init(&control->lock, NULL);
	pthread_cond_init(&control->idle, NULL);
	control->fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (control->fd < 0) {
		ret = -errno;
		goto fail;
	}
	/* The caller holds the single-instance lock, so a socket left at this
	 * path belongs to a daemon that is gone.
	 */
	unlink(path);
	previous = umask(0177);
	ret = bind(control->fd, (struct sockaddr *)&address, sizeof(address)) ? -errno : 0;
	umask(previous);
	if (!ret && listen(control->fd, 8))
		ret = -errno;
	if (ret) {
		close(control->fd);
		goto fail;
	}
	*out = control;
	return 0;
fail:
	free(control);
	return ret;
}

int gc573_control_fd(struct gc573_control *control)
{
	return control->fd;
}

/* Read one line without its terminator; -1 on timeout, overflow or EOF. */
static int control_read_line(int fd, char *line, size_t size)
{
	size_t used = 0;

	while (used < size - 1) {
		ssize_t got = read(fd, line + used, size - 1 - used);
		char *end;

		if (got < 0 && errno == EINTR)
			continue;
		if (got <= 0)
			break;
		used += got;
		line[used] = 0;
		end = strpbrk(line, "\r\n");
		if (end) {
			*end = 0;
			return 0;
		}
	}
	line[used] = 0;
	/* A client that closed its writing side without a newline is fine. */
	return used && used < size - 1 ? 0 : -1;
}

static int control_number(const char *text, unsigned int limit, unsigned int *value)
{
	char *end;
	unsigned long parsed;

	if (!text || !*text || *text == '-')
		return -1;
	errno = 0;
	parsed = strtoul(text, &end, 0);
	if (errno || *end || parsed > limit)
		return -1;
	*value = parsed;
	return 0;
}

static void control_dispatch(struct gc573_control *control, char *line, FILE *out)
{
	const struct gc573_control_handlers *h = &control->handlers;
	char *save = NULL, *command = strtok_r(line, " \t", &save);

	if (!command) {
		fputs("error: empty request\n", out);
	} else if (!strcmp(command, "status")) {
		h->status(h->ctx, out);
	} else if (!strcmp(command, "version")) {
		fputs("ok " GC573D_VERSION "\n", out);
	} else if (!strcmp(command, "rgb")) {
		unsigned int mode, color, brightness;
		int ret;

		if (control_number(strtok_r(NULL, " \t", &save), 2, &mode) ||
		    control_number(strtok_r(NULL, " \t", &save), 0xffffff, &color) ||
		    control_number(strtok_r(NULL, " \t", &save), 100, &brightness) ||
		    strtok_r(NULL, " \t", &save)) {
			fputs("error: expected rgb MODE(0-2) COLOR(0-0xffffff) BRIGHTNESS(0-100)\n", out);
			return;
		}
		ret = h->rgb(h->ctx, mode, color, brightness);
		if (ret == -ENODEV)
			fputs("error: the capture device is not loaded\n", out);
		else if (ret == -EBUSY)
			fputs("error: the card is starting; try again shortly\n", out);
		else if (ret)
			fprintf(out, "error: %s\n", strerror(-ret));
		else
			fputs("ok\n", out);
	} else if (!strcmp(command, "mode")) {
		char message[256] = "";
		enum gc573_mode mode;
		const char *name = strtok_r(NULL, " \t", &save);
		int ret;

		if (!name || strtok_r(NULL, " \t", &save) || gc573_mode_parse(name, &mode)) {
			fputs("error: expected mode capture|scaled|passthrough|experimental-144hz\n", out);
			return;
		}
		ret = h->mode(h->ctx, mode, message, sizeof(message));
		if (ret == GC573_STARTUP_WAITING)
			fprintf(out, "ok waiting: %s\n", message[0] ? message : "HDMI signal");
		else if (ret)
			fprintf(out, "error: %s\n", message[0] ? message : strerror(-ret));
		else
			fputs("ok\n", out);
	} else {
		fputs("error: unknown request\n", out);
	}
}

static void *control_client_thread(void *opaque)
{
	struct control_client *client = opaque;
	struct gc573_control *control = client->control;
	char line[LINE_BYTES];
	FILE *out = fdopen(client->fd, "w");

	if (!out) {
		close(client->fd);
	} else {
		if (control_read_line(client->fd, line, sizeof(line)))
			fputs("error: malformed request\n", out);
		else
			control_dispatch(control, line, out);
		fclose(out);
	}
	free(client);
	pthread_mutex_lock(&control->lock);
	if (!--control->clients)
		pthread_cond_broadcast(&control->idle);
	pthread_mutex_unlock(&control->lock);
	return NULL;
}

void gc573_control_serve(struct gc573_control *control)
{
	const struct timeval patience = { .tv_sec = 2 };
	struct control_client *client;
	pthread_attr_t detached;
	pthread_t thread;
	bool room;
	int fd;

	fd = accept4(control->fd, NULL, NULL, SOCK_CLOEXEC);
	if (fd < 0)
		return;
	/* A stalled client must not hold its thread for long. */
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &patience, sizeof(patience));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &patience, sizeof(patience));
	pthread_mutex_lock(&control->lock);
	room = control->clients < MAX_CLIENTS;
	control->clients += room;
	pthread_mutex_unlock(&control->lock);
	client = room ? malloc(sizeof(*client)) : NULL;
	if (client) {
		client->control = control;
		client->fd = fd;
		pthread_attr_init(&detached);
		pthread_attr_setdetachstate(&detached, PTHREAD_CREATE_DETACHED);
		if (!pthread_create(&thread, &detached, control_client_thread, client)) {
			pthread_attr_destroy(&detached);
			return;
		}
		pthread_attr_destroy(&detached);
		free(client);
	}
	if (room) {
		pthread_mutex_lock(&control->lock);
		control->clients--;
		pthread_mutex_unlock(&control->lock);
	}
	if (write(fd, "error: busy\n", 12) < 0) {
		/* Nothing more to tell a client that is already gone. */
	}
	close(fd);
}

/* The caller must first make blocked handlers return (the daemon sets its
 * quit flag); this then waits for the client threads to finish.
 */
void gc573_control_destroy(struct gc573_control *control)
{
	if (!control)
		return;
	close(control->fd);
	unlink(control->path);
	pthread_mutex_lock(&control->lock);
	while (control->clients)
		pthread_cond_wait(&control->idle, &control->lock);
	pthread_mutex_unlock(&control->lock);
	free(control);
}

int gc573_control_request(const char *path, const char *line, FILE *out)
{
	struct sockaddr_un address;
	char buffer[4096];
	ssize_t got;
	int fd, ret;

	ret = control_address(path, &address);
	if (ret)
		return ret;
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -errno;
	if (connect(fd, (struct sockaddr *)&address, sizeof(address))) {
		ret = -errno;
		close(fd);
		return ret;
	}
	if (dprintf(fd, "%s\n", line) < 0) {
		ret = -errno;
		close(fd);
		return ret;
	}
	shutdown(fd, SHUT_WR);
	/* A mode switch replies only after the checked startup has run. */
	for (;;) {
		got = read(fd, buffer, sizeof(buffer));
		if (got < 0 && errno == EINTR)
			continue;
		if (got <= 0)
			break;
		fwrite(buffer, 1, got, out);
	}
	ret = got < 0 ? -errno : 0;
	close(fd);
	return ret;
}
