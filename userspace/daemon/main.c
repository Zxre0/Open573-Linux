// SPDX-License-Identifier: GPL-2.0-only
/* gc573d: command line and lifecycle of the GC573 userspace driver.
 *
 * The main thread waits for signals and control clients; each client is
 * answered on its own thread. A starter thread runs the checked startup
 * (which sleeps for seconds at a time), so status requests keep being
 * answered while the card is brought up or switched to another mode.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>
#include "gc573d.h"

#define PATH_BYTES 512
#define RETRY_SECONDS 3

enum app_state { APP_STARTING, APP_READY, APP_WAITING, APP_STOPPED, APP_TEST_PATTERN };
static const char * const state_names[] = {
	"starting", "ready", "waiting", "stopped", "test-pattern",
};

struct app {
	char config_dir[PATH_BYTES], state_dir[PATH_BYTES], runtime_dir[PATH_BYTES];
	struct gc573_hw *hw;
	struct gc573_pw *pw;
	struct gc573_startup *startup;
	struct gc573_control *control;
	struct gc573_testsrc *testsrc;

	/* Serializes use of the startup object, the loaded card and its engine. */
	pthread_mutex_t device;
	struct gc573_engine *attached; /* engine PipeWire currently uses */
	bool rgb_restored;

	/* Guards the request/result fields below. */
	pthread_mutex_t lock;
	pthread_cond_t changed;
	pthread_t starter;
	bool starter_running, quit;
	enum gc573_mode mode;
	unsigned int requested, handled; /* a start is due while they differ */
	enum app_state state;
	int result;
};

static const char usage[] =
	"Usage: gc573d [--mode MODE] [--bdf ADDRESS]   run the driver\n"
	"       gc573d --test-pattern                  publish synthetic sources; no card needed\n"
	"       gc573d --check                         report whether this system is set up\n"
	"       gc573d --probe NAME [--bdf ADDRESS]    run one diagnostic step and print its status\n"
	"       gc573d status | version | rgb MODE COLOR BRIGHTNESS | mode MODE\n"
	"                                              talk to the running driver\n"
	"MODE is capture, scaled, passthrough or experimental-144hz.\n";

/* ---- Small file helpers ------------------------------------------------- */

static int make_directories(const char *path)
{
	char partial[PATH_BYTES];
	char *slash;

	if ((size_t)snprintf(partial, sizeof(partial), "%s", path) >= sizeof(partial))
		return -ENAMETOOLONG;
	for (slash = partial + 1; (slash = strchr(slash, '/')); slash++) {
		*slash = 0;
		if (mkdir(partial, 0700) && errno != EEXIST)
			return -errno;
		*slash = '/';
	}
	return mkdir(partial, 0700) && errno != EEXIST ? -errno : 0;
}

static int base_directory(char *path, const char *variable, const char *fallback,
			  const char *leaf)
{
	const char *base = getenv(variable), *home = getenv("HOME");
	int used;

	if (base && base[0] == '/')
		used = snprintf(path, PATH_BYTES, "%s/%s", base, leaf);
	else if (fallback && home && home[0] == '/')
		used = snprintf(path, PATH_BYTES, "%s/%s/%s", home, fallback, leaf);
	else
		return -ENOENT;
	return used >= PATH_BYTES ? -ENAMETOOLONG : 0;
}

static int read_small_file(const char *directory, const char *name, char *text, size_t size)
{
	char path[PATH_BYTES + 64];
	ssize_t got;
	int fd;

	snprintf(path, sizeof(path), "%s/%s", directory, name);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	got = read(fd, text, size - 1);
	close(fd);
	if (got < 0)
		return -EIO;
	text[got] = 0;
	return 0;
}

/* Replace atomically so a crash never leaves a truncated preference. */
static int write_small_file(const char *directory, const char *name, const char *text)
{
	/* Control clients are answered concurrently and share the temporary name. */
	static pthread_mutex_t writing = PTHREAD_MUTEX_INITIALIZER;
	char path[PATH_BYTES + 64], temporary[PATH_BYTES + 72];
	size_t length = strlen(text);
	int fd, ret = 0;

	ret = make_directories(directory);
	if (ret)
		return ret;
	snprintf(path, sizeof(path), "%s/%s", directory, name);
	snprintf(temporary, sizeof(temporary), "%s.tmp", path);
	pthread_mutex_lock(&writing);
	fd = open(temporary, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0) {
		ret = -errno;
		pthread_mutex_unlock(&writing);
		return ret;
	}
	if (write(fd, text, length) != (ssize_t)length)
		ret = -EIO;
	if (close(fd) && !ret)
		ret = -EIO;
	if (!ret && rename(temporary, path))
		ret = -errno;
	if (ret)
		unlink(temporary);
	pthread_mutex_unlock(&writing);
	return ret;
}

static enum gc573_mode saved_mode(struct app *app)
{
	/* Scaled is the profile that also carries native 2560x1440. */
	enum gc573_mode mode = GC573_MODE_SCALED;
	char text[64];

	if (!read_small_file(app->config_dir, "mode", text, sizeof(text))) {
		text[strcspn(text, " \t\r\n")] = 0;
		if (gc573_mode_parse(text, &mode)) {
			gc573_log(LOG_WARNING, "Ignoring unknown saved mode \"%s\"; using scaled", text);
			mode = GC573_MODE_SCALED;
		}
	}
	return mode;
}

/* settings.json is shared with GC573 Control:
 * {"mode": 0, "color": 16777215, "brightness": 100}
 */
static int json_number(const char *text, const char *key, unsigned int limit,
		       unsigned int *value)
{
	char quoted[32], *end;
	const char *at;
	unsigned long parsed;

	snprintf(quoted, sizeof(quoted), "\"%s\"", key);
	at = strstr(text, quoted);
	if (!at)
		return -1;
	at += strlen(quoted);
	at += strspn(at, " \t\r\n");
	if (*at++ != ':')
		return -1;
	at += strspn(at, " \t\r\n");
	if (*at < '0' || *at > '9')
		return -1;
	parsed = strtoul(at, &end, 10);
	if (parsed > limit)
		return -1;
	*value = parsed;
	return 0;
}

static int saved_rgb(struct app *app, unsigned int *mode, unsigned int *color,
		     unsigned int *brightness)
{
	char text[256];

	if (read_small_file(app->config_dir, "settings.json", text, sizeof(text)))
		return -ENOENT;
	if (json_number(text, "mode", 2, mode) || json_number(text, "color", 0xffffff, color) ||
	    json_number(text, "brightness", 100, brightness))
		return -EINVAL;
	return 0;
}

/* ---- Service manager notification ---------------------------------------- */

static void notify(const char *state)
{
	const char *path = getenv("NOTIFY_SOCKET");
	struct sockaddr_un address = { .sun_family = AF_UNIX };
	size_t length;
	int fd;

	if (!path || (path[0] != '/' && path[0] != '@'))
		return;
	length = strlen(path);
	if (length >= sizeof(address.sun_path))
		return;
	memcpy(address.sun_path, path, length);
	if (path[0] == '@')
		address.sun_path[0] = 0;
	fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return;
	sendto(fd, state, strlen(state), MSG_NOSIGNAL, (struct sockaddr *)&address,
	       offsetof(struct sockaddr_un, sun_path) + length);
	close(fd);
}

/* ---- Card, engine and PipeWire ------------------------------------------- */

static struct gc573_engine *loaded_engine(struct app *app)
{
	struct gc573_card *card = app->startup ? gc573_startup_card(app->startup) : NULL;
	struct gc573_engine *engine = card ? gc573_card_engine(card) : NULL;

	return engine && gc573_engine_registered(engine) ? engine : NULL;
}

/* Startup calls this before it unloads a card: PipeWire must let go first. */
static void detach_engine(void *ctx)
{
	struct app *app = ctx;

	if (app->attached)
		gc573_pw_set_source(app->pw, NULL);
	app->attached = NULL;
}

/* Called with the device mutex held after a successful start. */
static void attach_engine(struct app *app)
{
	struct gc573_engine *engine = loaded_engine(app);
	unsigned int mode, color, brightness;
	struct gc573_source source;

	if (!engine || engine == app->attached)
		return;
	/* The FPGA comes up with its default lighting; apply the saved choice
	 * once. Later loads keep whatever the running card was last given.
	 */
	if (!app->rgb_restored && !saved_rgb(app, &mode, &color, &brightness)) {
		int ret = gc573_engine_led(engine, mode, color, brightness);

		if (ret)
			gc573_log(LOG_WARNING, "Saved RGB settings were not restored: %s",
				  strerror(-ret));
	}
	app->rgb_restored = true;
	source = gc573_engine_source(engine);
	gc573_pw_set_source(app->pw, &source);
	app->attached = engine;
}

static void *starter_thread(void *opaque)
{
	struct app *app = opaque;
	struct timespec deadline = { 0 };

	pthread_mutex_lock(&app->lock);
	while (!app->quit) {
		enum gc573_mode mode;
		unsigned int serving;
		char status[96];
		int ret;

		if (app->requested == app->handled) {
			if (app->state != APP_WAITING) {
				pthread_cond_wait(&app->changed, &app->lock);
				continue;
			}
			/* A waiting startup is resumed until the signal appears. */
			if (pthread_cond_timedwait(&app->changed, &app->lock, &deadline) != ETIMEDOUT)
				continue;
		}
		serving = app->requested;
		mode = app->mode;
		app->state = APP_STARTING;
		pthread_mutex_unlock(&app->lock);

		pthread_mutex_lock(&app->device);
		ret = gc573_startup_run(app->startup, mode);
		if (!ret)
			attach_engine(app);
		pthread_mutex_unlock(&app->device);

		pthread_mutex_lock(&app->lock);
		app->result = ret;
		app->state = !ret ? APP_READY : ret == GC573_STARTUP_WAITING ? APP_WAITING : APP_STOPPED;
		app->handled = serving;
		clock_gettime(CLOCK_MONOTONIC, &deadline);
		deadline.tv_sec += RETRY_SECONDS;
		pthread_cond_broadcast(&app->changed);
		snprintf(status, sizeof(status), "STATUS=%s mode: %s", gc573_mode_name(mode),
			 state_names[app->state]);
		notify(status);
	}
	pthread_mutex_unlock(&app->lock);
	return NULL;
}

/* ---- Control handlers (one thread per client) ----------------------------- */

static void handle_status(void *ctx, FILE *out)
{
	struct app *app = ctx;
	char message[256];

	pthread_mutex_lock(&app->lock);
	fprintf(out, "daemon_version=" GC573D_VERSION "\ndaemon_mode=%s\ndaemon_state=%s\n"
		"daemon_result=%d\n", app->state == APP_TEST_PATTERN ? "test-pattern" :
		gc573_mode_name(app->mode), state_names[app->state], app->result);
	pthread_mutex_unlock(&app->lock);
	gc573_log_last_error(message, sizeof(message));
	fprintf(out, "daemon_last_error=%s\n", message);
	gc573_pw_status(app->pw, out);
	/* Startup holds the device for seconds at a time; report that rather
	 * than making every status reader wait.
	 */
	if (pthread_mutex_trylock(&app->device)) {
		fputs("daemon_busy=1\n", out);
		return;
	}
	fputs("daemon_busy=0\n", out);
	if (app->startup && gc573_startup_card(app->startup))
		gc573_card_status(gc573_startup_card(app->startup), out);
	pthread_mutex_unlock(&app->device);
}

static int handle_rgb(void *ctx, unsigned int mode, unsigned int color, unsigned int brightness)
{
	struct app *app = ctx;
	struct gc573_engine *engine;
	char text[96];
	int ret;

	if (pthread_mutex_trylock(&app->device))
		return -EBUSY;
	engine = loaded_engine(app);
	ret = engine ? gc573_engine_led(engine, mode, color, brightness) : -ENODEV;
	pthread_mutex_unlock(&app->device);
	if (ret)
		return ret;
	snprintf(text, sizeof(text), "{\"mode\": %u, \"color\": %u, \"brightness\": %u}\n",
		 mode, color, brightness);
	ret = write_small_file(app->config_dir, "settings.json", text);
	if (ret)
		gc573_log(LOG_WARNING, "RGB applied but not saved: %s", strerror(-ret));
	return 0;
}

static int handle_mode(void *ctx, enum gc573_mode mode, char *message, size_t size)
{
	struct app *app = ctx;
	unsigned int ticket;
	char text[64];
	int ret;

	if (!app->startup) {
		snprintf(message, size, "the test pattern has no modes");
		return -ENODEV;
	}
	pthread_mutex_lock(&app->lock);
	app->mode = mode;
	ticket = ++app->requested;
	pthread_cond_broadcast(&app->changed);
	/* Later requests supersede this one; any start at or past it answers. */
	while ((int)(app->handled - ticket) < 0 && !app->quit)
		pthread_cond_wait(&app->changed, &app->lock);
	if ((int)(app->handled - ticket) < 0) {
		pthread_mutex_unlock(&app->lock);
		snprintf(message, size, "the driver is stopping");
		return -ECANCELED;
	}
	ret = app->result;
	pthread_mutex_unlock(&app->lock);
	if (ret && ret != GC573_STARTUP_WAITING) {
		gc573_log_last_error(message, size);
		return ret;
	}
	/* Keep the choice for the next start only once the card accepted it. */
	snprintf(text, sizeof(text), "%s\n", gc573_mode_name(mode));
	if (write_small_file(app->config_dir, "mode", text))
		gc573_log(LOG_WARNING, "Mode switched but not saved for the next start");
	if (ret)
		snprintf(message, size, "waiting for the HDMI signal");
	return ret;
}

/* ---- Running ---------------------------------------------------------------- */

static int single_instance(struct app *app)
{
	char path[PATH_BYTES + 16];
	int fd;

	snprintf(path, sizeof(path), "%s/lock", app->runtime_dir);
	fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (fd < 0)
		return -errno;
	if (flock(fd, LOCK_EX | LOCK_NB)) {
		close(fd);
		return -EBUSY;
	}
	return fd; /* held until exit */
}

static int app_paths(struct app *app, bool need_runtime)
{
	const char *service = getenv("RUNTIME_DIRECTORY");

	if (base_directory(app->config_dir, "XDG_CONFIG_HOME", ".config", "gc573-control")) {
		fputs("gc573d: HOME is not set.\n", stderr);
		return -ENOENT;
	}
	if (service && service[0] == '/') {
		/* Started by the system service. Its runtime directory lasts
		 * until reboot, like the card state the checkpoint describes.
		 */
		snprintf(app->runtime_dir, PATH_BYTES, "%.*s", (int)strcspn(service, ":"), service);
		snprintf(app->state_dir, PATH_BYTES, "%s", app->runtime_dir);
		return 0;
	}
	if (base_directory(app->state_dir, "XDG_STATE_HOME", ".local/state", "gc573"))
		return -ENOENT;
	if (base_directory(app->runtime_dir, "XDG_RUNTIME_DIR", NULL, "gc573")) {
		if (need_runtime)
			fputs("gc573d: XDG_RUNTIME_DIR is not set; run it from your desktop session.\n",
			      stderr);
		return need_runtime ? -ENOENT : 0;
	}
	return 0;
}

static int run(struct app *app, const char *bdf, bool test_pattern)
{
	const struct gc573_control_handlers handlers = {
		.ctx = app, .status = handle_status, .rgb = handle_rgb, .mode = handle_mode,
	};
	char socket_path[PATH_BYTES], message[512], found[32];
	pthread_condattr_t monotonic;
	struct pollfd fds[2];
	sigset_t signals;
	int lock, ret;

	ret = make_directories(app->runtime_dir);
	if (!ret)
		ret = make_directories(app->state_dir);
	if (ret) {
		fprintf(stderr, "gc573d: cannot create its directories: %s\n", strerror(-ret));
		return 1;
	}
	lock = single_instance(app);
	if (lock < 0) {
		fprintf(stderr, lock == -EBUSY ? "gc573d: already running.\n" :
			"gc573d: cannot take its lock file.\n");
		return 1;
	}
	/* Every thread inherits the mask; the main loop reads the signals. */
	sigemptyset(&signals);
	sigaddset(&signals, SIGINT);
	sigaddset(&signals, SIGTERM);
	pthread_sigmask(SIG_BLOCK, &signals, NULL);
	signal(SIGPIPE, SIG_IGN);
	fds[0].fd = signalfd(-1, &signals, SFD_CLOEXEC);
	fds[0].events = POLLIN;

	pthread_mutex_init(&app->device, NULL);
	pthread_mutex_init(&app->lock, NULL);
	pthread_condattr_init(&monotonic);
	pthread_condattr_setclock(&monotonic, CLOCK_MONOTONIC);
	pthread_cond_init(&app->changed, &monotonic);

	ret = gc573_pw_create(&app->pw);
	if (ret) {
		gc573_log(LOG_ERR, "PipeWire setup failed: %s", strerror(-ret));
		return 1;
	}
	if (test_pattern) {
		struct gc573_source source;

		app->testsrc = gc573_testsrc_create();
		if (!app->testsrc) {
			gc573_pw_destroy(app->pw);
			return 1;
		}
		source = gc573_testsrc_source(app->testsrc);
		gc573_pw_set_source(app->pw, &source);
		app->state = APP_TEST_PATTERN;
		gc573_log(LOG_INFO, "gc573d " GC573D_VERSION ": publishing a test pattern");
	} else {
		if (!bdf) {
			ret = gc573_find_card(found, sizeof(found), message, sizeof(message));
			bdf = found;
		}
		if (!ret)
			ret = gc573_vfio_open(bdf, &app->hw, message, sizeof(message));
		if (ret) {
			gc573_log(LOG_ERR, "%s", message);
			gc573_pw_destroy(app->pw);
			return 1;
		}
		app->startup = gc573_startup_create(app->hw, app->state_dir, detach_engine, app);
		if (!app->startup) {
			app->hw->ops->close(app->hw);
			gc573_pw_destroy(app->pw);
			return 1;
		}
		gc573_log(LOG_INFO, "gc573d " GC573D_VERSION ": card %s, %s mode",
			  app->hw->ops->name(app->hw), gc573_mode_name(app->mode));
		app->requested = 1;
		ret = pthread_create(&app->starter, NULL, starter_thread, app);
		app->starter_running = !ret;
	}
	if (!ret && !gc573_control_path(socket_path, sizeof(socket_path)))
		ret = gc573_control_create(&app->control, socket_path, &handlers);
	if (ret)
		gc573_log(LOG_ERR, "Control socket setup failed: %s", strerror(ret < 0 ? -ret : ret));
	else
		notify("READY=1");

	fds[1].fd = app->control ? gc573_control_fd(app->control) : -1;
	fds[1].events = POLLIN;
	while (!ret) {
		if (poll(fds, 2, -1) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (fds[0].revents)
			break;
		if (fds[1].revents)
			gc573_control_serve(app->control);
	}

	notify("STOPPING=1");
	gc573_log(LOG_INFO, "Stopping");
	if (app->starter_running) {
		pthread_mutex_lock(&app->lock);
		app->quit = true;
		pthread_cond_broadcast(&app->changed);
		pthread_mutex_unlock(&app->lock);
		pthread_join(app->starter, NULL);
	}
	gc573_control_destroy(app->control);
	/* Detach from PipeWire, unload the card (stops DMA and restores the
	 * HDMI profile where the mode changed it), then release the device.
	 */
	gc573_pw_set_source(app->pw, NULL);
	app->attached = NULL;
	if (app->startup)
		gc573_startup_destroy(app->startup);
	if (app->testsrc)
		gc573_testsrc_destroy(app->testsrc);
	if (app->hw)
		app->hw->ops->close(app->hw);
	gc573_pw_destroy(app->pw);
	close(lock);
	return ret ? 1 : 0;
}

static int probe(struct app *app, const char *bdf, const char *name)
{
	struct gc573_startup *startup;
	char message[512], found[32];
	struct gc573_hw *hw;
	int ret = 0;

	if (make_directories(app->state_dir))
		return 1;
	if (!bdf) {
		ret = gc573_find_card(found, sizeof(found), message, sizeof(message));
		bdf = found;
	}
	if (!ret)
		ret = gc573_vfio_open(bdf, &hw, message, sizeof(message));
	if (ret) {
		fprintf(stderr, "gc573d: %s\n", message);
		return 1;
	}
	startup = gc573_startup_create(hw, app->state_dir, NULL, NULL);
	ret = startup ? gc573_startup_probe(startup, name, stdout) : -ENOMEM;
	if (startup)
		gc573_startup_destroy(startup);
	hw->ops->close(hw);
	if (ret == -EINVAL)
		fprintf(stderr, "gc573d: unknown probe \"%s\"; see docs/testing.md\n", name);
	else if (ret)
		fprintf(stderr, "gc573d: probe %s failed: %s\n", name, strerror(-ret));
	return ret ? 1 : 0;
}

/* Send one request to the running daemon; "error" replies fail the command. */
static int request(int count, char **words)
{
	char path[PATH_BYTES], line[256] = "", *reply = NULL;
	size_t length = 0;
	FILE *memory;
	int i, ret;

	for (i = 0; i < count; i++) {
		if (strlen(line) + strlen(words[i]) + 2 > sizeof(line)) {
			fputs("gc573d: request too long\n", stderr);
			return 2;
		}
		if (i)
			strcat(line, " ");
		strcat(line, words[i]);
	}
	memory = open_memstream(&reply, &length);
	if (!memory)
		return 1;
	/* The installed service first, then a daemon started by hand. */
	ret = gc573_control_request(GC573_SERVICE_SOCKET, line, memory);
	if ((ret == -ENOENT || ret == -ECONNREFUSED) && !gc573_control_path(path, sizeof(path)) &&
	    strcmp(path, GC573_SERVICE_SOCKET))
		ret = gc573_control_request(path, line, memory);
	fclose(memory);
	if (ret) {
		fprintf(stderr, ret == -ENOENT || ret == -ECONNREFUSED ?
			"gc573d: the driver is not running (systemctl status gc573d).\n" :
			"gc573d: cannot reach the driver: %s\n", strerror(-ret));
		free(reply);
		return 1;
	}
	fwrite(reply, 1, length, stdout);
	ret = length >= 5 && !strncmp(reply, "error", 5);
	free(reply);
	return ret;
}

int main(int argc, char **argv)
{
	static struct app app;
	const char *bdf = NULL, *probe_name = NULL, *mode_name = NULL;
	bool test_pattern = false, check = false;
	int i;

	if (argc > 1 && argv[1][0] != '-') {
		if (strcmp(argv[1], "status") && strcmp(argv[1], "version") &&
		    strcmp(argv[1], "rgb") && strcmp(argv[1], "mode")) {
			fputs(usage, stderr);
			return 2;
		}
		return request(argc - 1, argv + 1);
	}
	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
			fputs(usage, stdout);
			return 0;
		} else if (!strcmp(argv[i], "--version")) {
			puts("gc573d " GC573D_VERSION);
			return 0;
		} else if (!strcmp(argv[i], "--test-pattern")) {
			test_pattern = true;
		} else if (!strcmp(argv[i], "--check")) {
			check = true;
		} else if (!strcmp(argv[i], "--mode") && i + 1 < argc) {
			mode_name = argv[++i];
		} else if (!strcmp(argv[i], "--bdf") && i + 1 < argc) {
			bdf = argv[++i];
		} else if (!strcmp(argv[i], "--probe") && i + 1 < argc) {
			probe_name = argv[++i];
		} else {
			fputs(usage, stderr);
			return 2;
		}
	}
	if (check + test_pattern + !!probe_name > 1 || (mode_name && (check || test_pattern || probe_name))) {
		fputs(usage, stderr);
		return 2;
	}
	if (geteuid() == 0) {
		fputs("gc573d: run it as your desktop user, not as root; it publishes to that user's PipeWire session.\n",
		      stderr);
		return 1;
	}
	if (check)
		return gc573_vfio_check(stdout) ? 1 : 0;
	if (app_paths(&app, !probe_name))
		return 1;
	if (probe_name)
		return probe(&app, bdf, probe_name);
	if (mode_name) {
		if (gc573_mode_parse(mode_name, &app.mode)) {
			fputs(usage, stderr);
			return 2;
		}
	} else if (!test_pattern) {
		app.mode = saved_mode(&app);
	}
	return run(&app, bdf, test_pattern);
}
