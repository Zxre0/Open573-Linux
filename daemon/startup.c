// SPDX-License-Identifier: GPL-2.0-only
/* Checked, resumable GC573 startup.
 *
 * Every step loads the card with one set of options, reads the complete
 * status text, checks expected values in it and unloads again, unless the
 * step leaves the capture device loaded. Decisions are made on the same
 * key=value text the hardware-tested tooling checked. A checkpoint records
 * how far the chip startup got, so that a hardware-writing phase is never
 * replayed after an interruption.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include "startup_internal.h"

static void gc573_real_sleep_ms(unsigned int milliseconds)
{
	struct timespec delay = {
		.tv_sec = milliseconds / 1000,
		.tv_nsec = (long)(milliseconds % 1000) * 1000000L,
	};

	while (nanosleep(&delay, &delay) && errno == EINTR)
		;
}

void (*gc573_startup_sleep_ms)(unsigned int milliseconds) = gc573_real_sleep_ms;
const char *gc573_startup_boot_id_path = "/proc/sys/kernel/random/boot_id";

struct gc573_startup {
	struct gc573_hw *hw;
	char *state_dir;
	void (*before_unload)(void *ctx);
	void *ctx;
	struct gc573_card *card;
	char bdf[32], boot[64];
	char checkpoint[PATH_MAX], temporary[PATH_MAX];
	enum gc573_failure failure;
	int error;
	char message[512];
};

static int gc573_fail(struct gc573_startup *s, enum gc573_failure failure, int error,
		      const char *format, ...) __attribute__((format(printf, 4, 5)));
static int gc573_fail(struct gc573_startup *s, enum gc573_failure failure, int error,
		      const char *format, ...)
{
	va_list args;

	va_start(args, format);
	vsnprintf(s->message, sizeof(s->message), format, args);
	va_end(args);
	s->failure = failure;
	s->error = error;
	return -1;
}

enum gc573_failure gc573_startup_failure(struct gc573_startup *s, const char **message)
{
	if (message)
		*message = s->message;
	return s->failure;
}

/* ---- Modes ------------------------------------------------------------- */

static const char *const gc573_mode_names[] = {
	[GC573_MODE_CAPTURE] = "capture",
	[GC573_MODE_SCALED] = "scaled",
	[GC573_MODE_PASSTHROUGH] = "passthrough",
	[GC573_MODE_EXPERIMENTAL_144HZ] = "experimental-144hz",
};

const char *gc573_mode_name(enum gc573_mode mode)
{
	if ((unsigned int)mode >= sizeof(gc573_mode_names) / sizeof(gc573_mode_names[0]))
		return "unknown";
	return gc573_mode_names[mode];
}

int gc573_mode_parse(const char *name, enum gc573_mode *mode)
{
	unsigned int i;

	for (i = 0; name && i < sizeof(gc573_mode_names) / sizeof(gc573_mode_names[0]); i++) {
		if (!strcmp(name, gc573_mode_names[i])) {
			*mode = i;
			return 0;
		}
	}
	return -EINVAL;
}

/* ---- Load modes ------------------------------------------------------- */

enum gc573_action {
#define GC573_ACTION_ENUM(name) GC573_ACTION_##name,
	GC573_ACTIONS(GC573_ACTION_ENUM)
#undef GC573_ACTION_ENUM
	GC573_ACTION_NONE,
};

#define GC573_LOAD_CAPTURE	0x01U
#define GC573_LOAD_SCALED	0x02U
#define GC573_LOAD_PASSTHROUGH	0x04U
#define GC573_LOAD_144HZ	0x08U
#define GC573_LOAD_DEFERRED	0x10U
#define GC573_LOAD_PORT2	0x20U
#define GC573_LOAD_PROBE	0x40U	/* offered by gc573_startup_probe() */

enum gc573_reads { GC573_READ_ID, GC573_READ_FPGA, GC573_READ_BOARD };

struct gc573_load_mode {
	const char *name;
	enum gc573_action action;
	unsigned int flags;
	enum gc573_reads reads;
	const char *note;
};

#define P GC573_LOAD_PROBE
#define A(name) GC573_ACTION_##name
static const struct gc573_load_mode gc573_load_modes[] = {
	{ "capture-profile", A(restore_capture_profile), P, GC573_READ_ID, NULL },
	{ "scaled-video", A(capture_video), GC573_LOAD_SCALED, GC573_READ_ID, NULL },
	{ "scaled-video-144hz", A(capture_video), GC573_LOAD_SCALED | GC573_LOAD_144HZ, GC573_READ_ID, NULL },
	{ "capture-wait-scaled", A(capture_video), GC573_LOAD_SCALED | GC573_LOAD_DEFERRED, GC573_READ_ID, NULL },
	{ "capture-wait-144hz", A(capture_video), GC573_LOAD_SCALED | GC573_LOAD_DEFERRED | GC573_LOAD_144HZ, GC573_READ_ID, NULL },
	{ "passthrough-video", A(capture_video), GC573_LOAD_PASSTHROUGH, GC573_READ_ID, NULL },
	{ "sink-edid", A(probe_sink), P, GC573_READ_ID, NULL },
	{ "capture-video", A(capture_video), 0, GC573_READ_ID, NULL },
	{ "capture-wait", A(capture_video), GC573_LOAD_DEFERRED, GC573_READ_ID, NULL },
	{ "capture-once", A(capture_once), P, GC573_READ_ID, NULL },
	{ "fpga-status", GC573_ACTION_NONE, P, GC573_READ_FPGA, NULL },
	{ "receiver-output", A(output_receiver_video), P, GC573_READ_ID, NULL },
	{ "receiver-video", A(probe_receiver_video), P, GC573_READ_ID, NULL },
	{ "splitter-port2-output", A(output_splitter_video), P | GC573_LOAD_PORT2, GC573_READ_ID, NULL },
	{ "splitter-port2-activate", A(activate_splitter_port1), P | GC573_LOAD_PORT2, GC573_READ_ID,
	  "Selected transmitter activation prefix only; hpd_poll reports splitter input. Runtime setup and capture remain incomplete." },
	{ "splitter-port1-output", A(output_splitter_video), P, GC573_READ_ID, NULL },
	{ "splitter-port1-setup", A(configure_splitter_video), P, GC573_READ_ID, NULL },
	{ "splitter-port1-clock", A(measure_splitter_video), P, GC573_READ_ID,
	  "TX1 clock counter measurement; configured reference recovered from timer. Capture remains unimplemented." },
	{ "splitter-port1-activate", A(activate_splitter_port1), P, GC573_READ_ID,
	  "Selected transmitter activation prefix only; hpd_poll reports splitter input. Runtime setup and capture remain incomplete." },
	{ "splitter-edid-enable", A(enable_splitter_edid), P, GC573_READ_ID,
	  "EDID checksum/DDC settings and hotplug changes persist; capture remains unimplemented." },
	{ "splitter-edid-read", A(probe_splitter_edid), P, GC573_READ_ID,
	  "Splitter EDID mapping persists; SRAM, DDC and HPD unchanged. Capture remains unimplemented." },
	{ "splitter-input", A(request_splitter_hpd), P, GC573_READ_ID,
	  "One input/HPD request; changes persist, events unacknowledged. Capture remains unimplemented." },
	{ "splitter-link-status", A(probe_splitter_link), P, GC573_READ_ID,
	  "Splitter status reads only; no chip register writes or event acknowledgements. Capture remains unimplemented." },
	{ "splitter-tx-finish", A(finish_splitter_tx), P, GC573_READ_ID,
	  "TX/shared startup settings persist; runtime link management remains pending. Capture remains unimplemented." },
	{ "splitter-tx-initialize", A(initialize_splitter_tx), P, GC573_READ_ID,
	  "Four TX port routines complete only if reported; shared startup tail remains pending. Capture remains unimplemented." },
	{ "splitter-tx-ports", A(initialize_splitter_ports), P, GC573_READ_ID,
	  "Port 0/3 and shared control changes persist; port 1/2 initialization is pending. Capture remains unimplemented." },
	{ "splitter-tx-prepare", A(prepare_splitter_tx), P, GC573_READ_ID,
	  "Shared TX reset completed only if reported; port registers were read only. Settings persist; capture remains unimplemented." },
	{ "splitter-rx-finish", A(finish_splitter_rx), P, GC573_READ_ID,
	  "Splitter RX startup settings persist; transmitter setup remains pending. Capture remains unimplemented." },
	{ "splitter-rx-setup", A(setup_splitter_rx), P, GC573_READ_ID,
	  "Splitter RX control settings persist after unload; later startup steps remain pending. Capture remains unimplemented." },
	{ "splitter-rx-calibrate", A(calibrate_splitter_rx), P, GC573_READ_ID,
	  "One splitter RX reset/calibration attempt; register changes persist after unload. Capture remains unimplemented." },
	{ "splitter-map", A(configure_splitter_map), P, GC573_READ_ID,
	  "Splitter TX address settings persist; splitter RX registers were read only. Capture remains unimplemented." },
	{ "splitter-timing", A(program_splitter_timing), P, GC573_READ_ID,
	  "Splitter clock-dependent settings persist after unload. Capture remains unimplemented." },
	{ "splitter-clock", A(probe_splitter_clock), P, GC573_READ_ID,
	  "Internal splitter reference-clock data only; no timing programming. Capture remains unimplemented." },
	{ "splitter-prepare", A(prepare_splitter), P, GC573_READ_ID,
	  "Splitter control/address changes persist after unload; this is partial initialization. Capture remains unimplemented." },
	{ "splitter-startup", A(start_splitter), P, GC573_READ_ID,
	  "Splitter startup/ID continuation; any GPIO changes persist after unload. Capture remains unimplemented." },
	{ "splitter-id", A(probe_splitter), P, GC573_READ_ID,
	  "Splitter bank/identity reads only; GPIO and receiver settings preserved. Capture remains unimplemented." },
	{ "receiver-input", A(start_input), P, GC573_READ_ID,
	  "Input settings and any asserted HPD persist after unload. Capture remains unimplemented." },
	{ "receiver-edid-configure", A(configure_edid), P, GC573_READ_ID,
	  "EDID checksum/DDC settings persist; HPD is unchanged. Capture remains unimplemented." },
	{ "receiver-edid-read", A(probe_edid), P, GC573_READ_ID,
	  "EDID memory read only; address mapping and clock/timing setup persist. Capture remains unimplemented." },
	{ "receiver-timing", A(program_timing), P, GC573_READ_ID,
	  "Clock-dependent settings persist after unload; receiver outputs remain disabled. Capture is unimplemented." },
	{ "receiver-clock", A(probe_clock), P, GC573_READ_ID,
	  "Internal reference-clock data only; receiver outputs remain disabled. Capture is unimplemented." },
	{ "receiver-calibrate", A(calibrate_receiver), P, GC573_READ_ID,
	  "One CAOF attempt; receiver changes persist after unload. Capture remains unimplemented." },
	{ "receiver-init", A(initialize_receiver), P, GC573_READ_ID,
	  "Receiver table changes persist after unload; this is not complete HDMI initialization." },
	{ "receiver-write-test", A(probe_write), P, GC573_READ_ID, NULL },
	{ "receiver-status", A(probe_signal), P, GC573_READ_ID, NULL },
	{ "receiver-id", A(probe_receiver), P, GC573_READ_ID,
	  "GPIO startup changes persist after unload; only one receiver read is attempted." },
	{ "identity", GC573_ACTION_NONE, P, GC573_READ_ID, NULL },
	{ "i2c-id", A(probe_i2c), P, GC573_READ_ID, NULL },
	{ "i2c-layout", A(inspect_access), P, GC573_READ_ID, NULL },
	{ "block-id", A(probe_block), P, GC573_READ_ID, NULL },
	/* Known vendor-read registers only; exclude RX FIFO and commands. */
	{ "board-state", GC573_ACTION_NONE, P, GC573_READ_BOARD, NULL },
	{ "gpio-prepare", A(prepare_gpio), P, GC573_READ_ID,
	  "If set, GPIO bit 0x08 remains set after unload; no new I2C request was issued." },
};
#undef A
#undef P

static const unsigned int gc573_fpga_reads[] = {
	0, 0x10, 0x1c, 0x300, 0x304, 0x1000, 0x1004, 0x1008, 0x100c, 0x1010, 0x1040,
	0x107c, 0x1088,
};
static const unsigned int gc573_board_reads[] = { 0, 0x10, 0x1c, 0x40, 0x64, 0x180, 0x1a4 };

static const struct gc573_load_mode *gc573_find_mode(const char *name)
{
	size_t i;

	for (i = 0; i < sizeof(gc573_load_modes) / sizeof(gc573_load_modes[0]); i++)
		if (!strcmp(name, gc573_load_modes[i].name))
			return &gc573_load_modes[i];
	return NULL;
}

static void gc573_set_action(struct gc573_options *o, enum gc573_action action)
{
	switch (action) {
#define GC573_ACTION_SET(name) case GC573_ACTION_##name: o->name = true; break;
	GC573_ACTIONS(GC573_ACTION_SET)
#undef GC573_ACTION_SET
	case GC573_ACTION_NONE:
		break;
	}
}

static void gc573_mode_options(const struct gc573_load_mode *m, unsigned int hdmi_phase,
			       struct gc573_options *o)
{
	const unsigned int *reads = (const unsigned int[]){ 0 };
	unsigned int i, count = 1;

	memset(o, 0, sizeof(*o));
	gc573_set_action(o, m->action);
	o->splitter_tx_port = m->flags & GC573_LOAD_PORT2 ? 2 : 1;
	if (m->action == GC573_ACTION_capture_video) {
		o->scaled_capture = m->flags & GC573_LOAD_SCALED;
		o->passthrough_only = m->flags & GC573_LOAD_PASSTHROUGH;
		o->experimental_144hz = m->flags & GC573_LOAD_144HZ;
		o->hdmi_start_phase = m->flags & GC573_LOAD_DEFERRED ? hdmi_phase : 0;
	}
	if (m->reads == GC573_READ_FPGA) {
		reads = gc573_fpga_reads;
		count = sizeof(gc573_fpga_reads) / sizeof(gc573_fpga_reads[0]);
	} else if (m->reads == GC573_READ_BOARD) {
		reads = gc573_board_reads;
		count = sizeof(gc573_board_reads) / sizeof(gc573_board_reads[0]);
	}
	for (i = 0; i < count; i++)
		o->read_offsets[i] = reads[i];
	o->read_count = count;
}

int gc573_startup_options(const char *mode, unsigned int hdmi_phase,
			  struct gc573_options *out)
{
	const struct gc573_load_mode *m = gc573_find_mode(mode);

	if (!m)
		return -EINVAL;
	gc573_mode_options(m, hdmi_phase, out);
	return 0;
}

/* ---- Status fields ----------------------------------------------------- */

static bool gc573_line_break(char c)
{
	/* The ASCII separators of Python's str.splitlines(). */
	return c == '\n' || c == '\r' || c == '\v' || c == '\f' ||
	       c == '\x1c' || c == '\x1d' || c == '\x1e';
}

int gc573_fields_parse(const char *text, size_t length, struct gc573_fields *out)
{
	size_t i, start, count = 0;
	char *copy;

	memset(out, 0, sizeof(*out));
	copy = malloc(length + 1);
	if (!copy)
		return -ENOMEM;
	memcpy(copy, text, length);
	copy[length] = 0;
	for (i = 0; i < length; i++)
		count += copy[i] == '=';
	out->text = copy;
	out->items = calloc(count ? count : 1, sizeof(*out->items));
	if (!out->items) {
		gc573_fields_free(out);
		return -ENOMEM;
	}
	for (start = 0; start <= length; start = i + 1) {
		char *equals;

		for (i = start; i < length && !gc573_line_break(copy[i]); i++)
			;
		copy[i] = 0;
		equals = memchr(copy + start, '=', i - start);
		if (!equals)
			continue;
		*equals = 0;
		out->items[out->count].key = copy + start;
		out->items[out->count].value = equals + 1;
		out->count++;
	}
	return 0;
}

void gc573_fields_free(struct gc573_fields *fields)
{
	free(fields->items);
	free(fields->text);
	memset(fields, 0, sizeof(*fields));
}

const char *gc573_fields_get(const struct gc573_fields *fields, const char *key)
{
	size_t i;

	for (i = fields->count; i-- > 0;)
		if (!strcmp(fields->items[i].key, key))
			return fields->items[i].value;
	return NULL;
}

static bool gc573_python_space(unsigned char c)
{
	return isspace(c) || (c >= 0x1c && c <= 0x1f);
}

static int gc573_digit(unsigned char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	c = tolower(c);
	return c >= 'a' && c <= 'z' ? c - 'a' + 10 : 99;
}

/* int(TEXT, 0) for values that fit in a long long. */
bool gc573_python_int(const char *text, long long *out)
{
	const unsigned char *p = (const unsigned char *)text;
	unsigned long long value = 0, limit;
	bool negative = false, digit_seen = false, underscore = false, zero_only = false;
	int base = 10, d;

	while (gc573_python_space(*p))
		p++;
	if (*p == '+' || *p == '-')
		negative = *p++ == '-';
	if (p[0] == '0' && (tolower(p[1]) == 'x' || tolower(p[1]) == 'o' || tolower(p[1]) == 'b')) {
		base = tolower(p[1]) == 'x' ? 16 : tolower(p[1]) == 'o' ? 8 : 2;
		p += 2;
		/* "0x_1f" is valid: an underscore may follow the prefix. */
		if (*p == '_')
			p++;
		if (gc573_digit(*p) >= base)
			return false;
	} else if (*p == '0') {
		/* Decimal literals other than zero have no leading zeros. */
		zero_only = true;
	}
	limit = negative ? (unsigned long long)LLONG_MAX + 1 : (unsigned long long)LLONG_MAX;
	for (; *p; p++) {
		if (*p == '_') {
			if (!digit_seen || underscore)
				return false;
			underscore = true;
			continue;
		}
		d = gc573_digit(*p);
		if (d >= base)
			break;
		if (zero_only && d)
			return false;
		if (value > (limit - d) / base)
			return false;
		value = value * base + d;
		digit_seen = true;
		underscore = false;
	}
	if (!digit_seen || underscore)
		return false;
	while (gc573_python_space(*p))
		p++;
	if (*p)
		return false;
	*out = negative ? (long long)(0 - value) : (long long)value;
	return true;
}

long long gc573_fields_number(const struct gc573_fields *fields, const char *key)
{
	const char *value = gc573_fields_get(fields, key);
	long long number;

	return gc573_python_int(value ? value : "0", &number) ? number : 0;
}

static bool gc573_equal(const struct gc573_fields *data, const char *key, const char *value)
{
	const char *actual = gc573_fields_get(data, key);

	return actual && !strcmp(actual, value);
}

/* ---- Decisions ---------------------------------------------------------- */

bool gc573_startup_ready(const struct gc573_fields *data)
{
	return (gc573_equal(data, "capture_error", "0") ||
		gc573_equal(data, "capture_error", "-67")) &&
	       gc573_equal(data, "capture_video_registered", "1") &&
	       gc573_equal(data, "led_error", "0") &&
	       gc573_equal(data, "led_rgb_complete", "1") &&
	       gc573_equal(data, "led_live_divider", "0x000003af") &&
	       gc573_equal(data, "led_live_enabled", "0x0000001f");
}

/* Whether starting MODE will unload a loaded capture device; mirrors the
 * preserve checks in gc573_initialize().
 */
bool gc573_startup_reload_needed(enum gc573_mode mode, const struct gc573_fields *data)
{
	long long scaled, passthrough;
	bool capture_kept;

	if (!data->count)
		return false;
	scaled = gc573_fields_number(data, "scaled_capture");
	passthrough = gc573_fields_number(data, "passthrough_only");
	capture_kept = gc573_startup_ready(data) && !scaled && !passthrough;
	if (mode == GC573_MODE_SCALED)
		/* Scaled mode waits for the first HDMI setup in capture mode first. */
		return !scaled && !(capture_kept && !gc573_equal(data, "hdmi_ready", "1"));
	if (mode == GC573_MODE_PASSTHROUGH)
		return !(gc573_startup_ready(data) && !scaled && passthrough);
	return !capture_kept;
}

bool gc573_startup_input_ready(const struct gc573_fields *data)
{
	long long width = gc573_fields_number(data, "bar0[0x00001008]");
	long long height = gc573_fields_number(data, "bar0[0x0000100c]");

	return (gc573_fields_number(data, "bar0[0x00001004]") & 1) &&
	       ((width == 1920 && height == 1080) || (width == 1280 && height == 720));
}

/* A link can drop between the read-only wait and the output preflight. */
bool gc573_startup_safe_link_race(const char *mode, const struct gc573_fields *data)
{
	const char *prefix = !strcmp(mode, "--splitter-port1-output") ? "splitter_video" :
			     !strcmp(mode, "--receiver-output") ? "receiver_video" : NULL;
	char key[64];

	if (!prefix)
		return false;
	snprintf(key, sizeof(key), "%s_error", prefix);
	if (!gc573_equal(data, key, "-67"))
		return false;
	snprintf(key, sizeof(key), "%s_writes_started", prefix);
	return gc573_equal(data, key, "0");
}

/* ---- Checkpoint --------------------------------------------------------- */

static bool gc573_valid_bdf(const char *bdf)
{
	static const char pattern[] = "hhhh:hh:hh.f";
	size_t i;

	if (strlen(bdf) != sizeof(pattern) - 1)
		return false;
	for (i = 0; pattern[i]; i++) {
		char c = bdf[i];

		if (pattern[i] == 'h' && !((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
			return false;
		if (pattern[i] == 'f' && !(c >= '0' && c <= '7'))
			return false;
		if (pattern[i] != 'h' && pattern[i] != 'f' && c != pattern[i])
			return false;
	}
	return true;
}

int gc573_startup_prepare(struct gc573_startup *s)
{
	const char *name = s->hw->ops->name(s->hw);
	char boot[sizeof(s->boot) + 1];
	ssize_t length;
	int fd;

	s->failure = GC573_FAILED_NONE;
	s->message[0] = 0;
	if (!name || !gc573_valid_bdf(name))
		return gc573_fail(s, GC573_FAILED_ERROR, -EINVAL, "Invalid PCI address");
	snprintf(s->bdf, sizeof(s->bdf), "%s", name);
	if (mkdir(s->state_dir, 0700) && errno != EEXIST)
		return gc573_fail(s, GC573_FAILED_ERROR, -errno, "%s: %s", s->state_dir, strerror(errno));
	if ((size_t)snprintf(s->checkpoint, sizeof(s->checkpoint), "%s/startup-%s.json",
			     s->state_dir, s->bdf) >= sizeof(s->checkpoint) ||
	    (size_t)snprintf(s->temporary, sizeof(s->temporary), "%s/startup-%s.tmp",
			     s->state_dir, s->bdf) >= sizeof(s->temporary))
		return gc573_fail(s, GC573_FAILED_ERROR, -ENAMETOOLONG, "%s: %s", s->state_dir,
				  strerror(ENAMETOOLONG));
	fd = open(gc573_startup_boot_id_path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return gc573_fail(s, GC573_FAILED_ERROR, -errno, "%s: %s",
				  gc573_startup_boot_id_path, strerror(errno));
	length = read(fd, boot, sizeof(boot) - 1);
	close(fd);
	if (length < 0)
		return gc573_fail(s, GC573_FAILED_ERROR, -EIO, "%s: %s",
				  gc573_startup_boot_id_path, strerror(EIO));
	boot[length] = 0;
	while (length > 0 && gc573_python_space(boot[length - 1]))
		boot[--length] = 0;
	if (!length || (size_t)length >= sizeof(s->boot))
		return gc573_fail(s, GC573_FAILED_ERROR, -EINVAL, "%s: unexpected contents",
				  gc573_startup_boot_id_path);
	memcpy(s->boot, boot, length + 1);
	return 0;
}

static void gc573_json_string(FILE *out, const char *text)
{
	fputc('"', out);
	for (; *text; text++) {
		unsigned char c = *text;

		if (c == '"' || c == '\\')
			fprintf(out, "\\%c", c);
		else if (c < 0x20)
			fprintf(out, "\\u%04x", c);
		else
			fputc(c, out);
	}
	fputc('"', out);
}

int gc573_startup_save_checkpoint(struct gc573_startup *s, unsigned int next, bool pending)
{
	char *text = NULL;
	size_t length = 0, done = 0;
	FILE *out;
	char *slash;
	int fd, dir, error;

	out = open_memstream(&text, &length);
	if (!out)
		return gc573_fail(s, GC573_FAILED_ERROR, -ENOMEM, "%s", strerror(ENOMEM));
	fputs("{\"version\": 1, \"boot\": ", out);
	gc573_json_string(out, s->boot);
	fputs(", \"bdf\": ", out);
	gc573_json_string(out, s->bdf);
	fprintf(out, ", \"next\": %u, \"pending\": %s}", next, pending ? "true" : "false");
	if (fclose(out)) {
		free(text);
		return gc573_fail(s, GC573_FAILED_ERROR, -ENOMEM, "%s", strerror(ENOMEM));
	}
	fd = open(s->temporary, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0)
		goto fail;
	if (fchmod(fd, 0600))
		goto fail_close;
	while (done < length) {
		ssize_t written = write(fd, text + done, length - done);

		if (written < 0 && errno == EINTR)
			continue;
		if (written <= 0) {
			if (!written)
				errno = EIO;
			goto fail_close;
		}
		done += written;
	}
	if (fsync(fd))
		goto fail_close;
	if (close(fd)) {
		fd = -1;
		goto fail;
	}
	free(text);
	if (rename(s->temporary, s->checkpoint))
		return gc573_fail(s, GC573_FAILED_ERROR, -errno, "%s: %s", s->checkpoint,
				  strerror(errno));
	/* The state directory survives reboots; make the rename durable. */
	slash = strrchr(s->checkpoint, '/');
	*slash = 0;
	dir = open(s->checkpoint, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	*slash = '/';
	if (dir >= 0) {
		fsync(dir);
		close(dir);
	}
	return 0;
fail_close:
	error = errno;
	close(fd);
	errno = error;
fail:
	error = errno ? errno : EIO;
	free(text);
	return gc573_fail(s, GC573_FAILED_ERROR, -error, "%s: %s", s->temporary, strerror(error));
}

/* Just enough JSON for the checkpoint object. */
enum gc573_json_type {
	GC573_JSON_OTHER, GC573_JSON_STRING, GC573_JSON_INT, GC573_JSON_FLOAT,
	GC573_JSON_TRUE, GC573_JSON_FALSE,
};
struct gc573_json_value {
	enum gc573_json_type type;
	long long integer;	/* INT; overflow leaves OTHER-like INT_MIN */
	double number;
	char string[128];
	size_t length;		/* SIZE_MAX when the string did not fit */
};

static void gc573_json_space(const char **p)
{
	while (**p == ' ' || **p == '\t' || **p == '\n' || **p == '\r')
		(*p)++;
}

static void gc573_json_put(struct gc573_json_value *v, unsigned int code)
{
	unsigned char bytes[4];
	size_t i, count;

	if (code < 0x80) {
		bytes[0] = code;
		count = 1;
	} else if (code < 0x800) {
		bytes[0] = 0xc0 | (code >> 6);
		bytes[1] = 0x80 | (code & 0x3f);
		count = 2;
	} else if (code < 0x10000) {
		bytes[0] = 0xe0 | (code >> 12);
		bytes[1] = 0x80 | ((code >> 6) & 0x3f);
		bytes[2] = 0x80 | (code & 0x3f);
		count = 3;
	} else {
		bytes[0] = 0xf0 | (code >> 18);
		bytes[1] = 0x80 | ((code >> 12) & 0x3f);
		bytes[2] = 0x80 | ((code >> 6) & 0x3f);
		bytes[3] = 0x80 | (code & 0x3f);
		count = 4;
	}
	for (i = 0; i < count; i++) {
		if (v->length == SIZE_MAX)
			return;
		if (v->length + 1 >= sizeof(v->string)) {
			v->length = SIZE_MAX;
			return;
		}
		v->string[v->length++] = bytes[i];
		v->string[v->length] = 0;
	}
}

static int gc573_json_hex(const char **p, unsigned int *code)
{
	unsigned int i;

	*code = 0;
	for (i = 0; i < 4; i++) {
		int d = gc573_digit((*p)[i]);

		if (d >= 16)
			return -1;
		*code = *code * 16 + d;
	}
	*p += 4;
	return 0;
}

static int gc573_json_parse_string(const char **p, struct gc573_json_value *v)
{
	unsigned int code, low;

	v->type = GC573_JSON_STRING;
	v->length = 0;
	v->string[0] = 0;
	if (**p != '"')
		return -1;
	for ((*p)++; **p != '"'; ) {
		unsigned char c = **p;

		if (!c || c < 0x20)
			return -1;
		(*p)++;
		if (c != '\\') {
			gc573_json_put(v, c);
			continue;
		}
		c = *(*p)++;
		switch (c) {
		case '"': case '\\': case '/': gc573_json_put(v, c); break;
		case 'b': gc573_json_put(v, '\b'); break;
		case 'f': gc573_json_put(v, '\f'); break;
		case 'n': gc573_json_put(v, '\n'); break;
		case 'r': gc573_json_put(v, '\r'); break;
		case 't': gc573_json_put(v, '\t'); break;
		case 'u':
			if (gc573_json_hex(p, &code))
				return -1;
			if (code >= 0xd800 && code < 0xdc00 && (*p)[0] == '\\' && (*p)[1] == 'u') {
				const char *q = *p + 2;

				if (!gc573_json_hex(&q, &low) && low >= 0xdc00 && low < 0xe000) {
					code = 0x10000 + ((code - 0xd800) << 10) + (low - 0xdc00);
					*p = q;
				}
			}
			gc573_json_put(v, code);
			break;
		default:
			return -1;
		}
	}
	(*p)++;
	return 0;
}

static int gc573_json_parse_value(const char **p, struct gc573_json_value *v, unsigned int depth);

static int gc573_json_parse_container(const char **p, unsigned int depth, char close,
				      int (*member)(const char **p, void *ctx, const char *key,
						    size_t length), void *ctx)
{
	struct gc573_json_value item;

	if (depth > 32)
		return -1;
	(*p)++;
	gc573_json_space(p);
	if (**p == close) {
		(*p)++;
		return 0;
	}
	for (;;) {
		if (close == '}') {
			struct gc573_json_value key;

			if (gc573_json_parse_string(p, &key))
				return -1;
			gc573_json_space(p);
			if (*(*p)++ != ':')
				return -1;
			gc573_json_space(p);
			if (member) {
				if (member(p, ctx, key.string, key.length))
					return -1;
			} else if (gc573_json_parse_value(p, &item, depth + 1)) {
				return -1;
			}
		} else if (gc573_json_parse_value(p, &item, depth + 1)) {
			return -1;
		}
		gc573_json_space(p);
		if (**p == ',') {
			(*p)++;
			gc573_json_space(p);
			continue;
		}
		if (**p != close)
			return -1;
		(*p)++;
		return 0;
	}
}

static int gc573_json_parse_number(const char **p, struct gc573_json_value *v)
{
	const char *start = *p, *q = *p;
	bool fraction = false;
	char *end;

	if (*q == '-')
		q++;
	if (*q == '0')
		q++;
	else if (*q >= '1' && *q <= '9')
		while (*q >= '0' && *q <= '9')
			q++;
	else
		return -1;
	if (*q == '.') {
		fraction = true;
		q++;
		if (!(*q >= '0' && *q <= '9'))
			return -1;
		while (*q >= '0' && *q <= '9')
			q++;
	}
	if (*q == 'e' || *q == 'E') {
		fraction = true;
		q++;
		if (*q == '+' || *q == '-')
			q++;
		if (!(*q >= '0' && *q <= '9'))
			return -1;
		while (*q >= '0' && *q <= '9')
			q++;
	}
	*p = q;
	if (fraction) {
		v->type = GC573_JSON_FLOAT;
		v->number = strtod(start, &end);
		return 0;
	}
	errno = 0;
	v->type = GC573_JSON_INT;
	v->integer = strtoll(start, &end, 10);
	if (errno == ERANGE)
		v->integer = LLONG_MIN;	/* out of every range checked here */
	return 0;
}

static int gc573_json_parse_value(const char **p, struct gc573_json_value *v, unsigned int depth)
{
	static const struct { const char *word; enum gc573_json_type type; } words[] = {
		{ "true", GC573_JSON_TRUE }, { "false", GC573_JSON_FALSE },
		{ "null", GC573_JSON_OTHER }, { "NaN", GC573_JSON_FLOAT },
		{ "Infinity", GC573_JSON_FLOAT }, { "-Infinity", GC573_JSON_FLOAT },
	};
	size_t i;

	memset(v, 0, sizeof(*v));
	if (**p == '"')
		return gc573_json_parse_string(p, v);
	if (**p == '{')
		return gc573_json_parse_container(p, depth, '}', NULL, NULL);
	if (**p == '[')
		return gc573_json_parse_container(p, depth, ']', NULL, NULL);
	for (i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
		size_t length = strlen(words[i].word);

		if (!strncmp(*p, words[i].word, length)) {
			*p += length;
			v->type = words[i].type;
			return 0;
		}
	}
	return gc573_json_parse_number(p, v);
}

struct gc573_checkpoint_json {
	struct gc573_json_value version, boot, bdf, next, pending;
	bool has_version, has_boot, has_bdf, has_next, has_pending;
};

static int gc573_checkpoint_member(const char **p, void *ctx, const char *key, size_t length)
{
	struct gc573_checkpoint_json *c = ctx;
	struct gc573_json_value value;

	if (gc573_json_parse_value(p, &value, 1))
		return -1;
	if (length == SIZE_MAX || strlen(key) != length)
		return 0;
	/* Later duplicates replace earlier ones, as in Python's json module. */
	if (!strcmp(key, "version")) {
		c->version = value;
		c->has_version = true;
	} else if (!strcmp(key, "boot")) {
		c->boot = value;
		c->has_boot = true;
	} else if (!strcmp(key, "bdf")) {
		c->bdf = value;
		c->has_bdf = true;
	} else if (!strcmp(key, "next")) {
		c->next = value;
		c->has_next = true;
	} else if (!strcmp(key, "pending")) {
		c->pending = value;
		c->has_pending = true;
	}
	return 0;
}

static bool gc573_json_equals(const struct gc573_json_value *v, const char *text)
{
	return v->type == GC573_JSON_STRING && v->length == strlen(text) &&
	       !memcmp(v->string, text, v->length);
}

int gc573_startup_read_checkpoint(struct gc573_startup *s, struct gc573_checkpoint *out)
{
	struct gc573_checkpoint_json c = { 0 };
	char text[4096];
	const char *p = text;
	ssize_t length;
	bool version;
	int fd, ret;

	fd = open(s->checkpoint, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0 && errno == ENOENT)
		return 0;
	if (fd < 0)
		return gc573_fail(s, GC573_FAILED_ERROR, -errno, "%s: %s", s->checkpoint,
				  strerror(errno));
	length = read(fd, text, sizeof(text) - 1);
	ret = length < 0 ? errno : 0;
	close(fd);
	if (ret)
		return gc573_fail(s, GC573_FAILED_ERROR, -ret, "%s: %s", s->checkpoint, strerror(ret));
	text[length] = 0;
	gc573_json_space(&p);
	if ((size_t)length == sizeof(text) - 1 || strlen(text) != (size_t)length || *p != '{' ||
	    gc573_json_parse_container(&p, 0, '}', gc573_checkpoint_member, &c))
		goto invalid;
	gc573_json_space(&p);
	if (*p)
		goto invalid;
	/* Run by hand, the state directory outlives a boot: an earlier boot's
	 * checkpoint describes hardware state that power cycling has since reset.
	 */
	if (c.has_boot && c.boot.type == GC573_JSON_STRING && !gc573_json_equals(&c.boot, s->boot)) {
		if (unlink(s->checkpoint) && errno != ENOENT)
			return gc573_fail(s, GC573_FAILED_ERROR, -errno, "%s: %s", s->checkpoint,
					  strerror(errno));
		gc573_log(LOG_INFO, "Removed the startup checkpoint of an earlier boot");
		return 0;
	}
	/* Python compares version with ==, where true and 1.0 equal 1. */
	version = c.has_version &&
		((c.version.type == GC573_JSON_INT && c.version.integer == 1) ||
		 c.version.type == GC573_JSON_TRUE ||
		 (c.version.type == GC573_JSON_FLOAT && c.version.number == 1.0));
	if (!version || !c.has_boot || !gc573_json_equals(&c.boot, s->boot) ||
	    !c.has_bdf || !gc573_json_equals(&c.bdf, s->bdf) ||
	    !c.has_next || c.next.type != GC573_JSON_INT || c.next.integer < 0 ||
	    c.next.integer > GC573_STARTUP_PHASES || !c.has_pending ||
	    (c.pending.type != GC573_JSON_TRUE && c.pending.type != GC573_JSON_FALSE))
		goto invalid;
	out->next = c.next.integer;
	out->pending = c.pending.type == GC573_JSON_TRUE;
	return 1;
invalid:
	return gc573_fail(s, GC573_FAILED_ERROR, -EPERM,
			  "Invalid or stale startup checkpoint; refusing to replay hardware writes");
}

int gc573_startup_clear_checkpoint(struct gc573_startup *s)
{
	if (unlink(s->checkpoint) && errno != ENOENT)
		return gc573_fail(s, GC573_FAILED_ERROR, -errno, "%s: %s", s->checkpoint,
				  strerror(errno));
	return 0;
}

/* ---- Loads -------------------------------------------------------------- */

struct gc573_expect {
	const char *key, *value;
};

static void gc573_unload(struct gc573_startup *s)
{
	if (!s->card)
		return;
	if (gc573_card_engine(s->card) && s->before_unload)
		s->before_unload(s->ctx);
	gc573_card_unload(s->card);
	s->card = NULL;
}

static int gc573_card_fields(struct gc573_card *card, struct gc573_fields *out, char **text)
{
	size_t length = 0;
	FILE *stream;
	int ret;

	*text = NULL;
	stream = open_memstream(text, &length);
	if (!stream)
		return -ENOMEM;
	gc573_card_status(card, stream);
	if (fclose(stream)) {
		free(*text);
		*text = NULL;
		return -ENOMEM;
	}
	ret = gc573_fields_parse(*text, length, out);
	if (ret) {
		free(*text);
		*text = NULL;
	}
	return ret;
}

/* The status of the loaded capture device; empty when nothing is loaded. */
static int gc573_current(struct gc573_startup *s, struct gc573_fields *out)
{
	char *text;
	int ret;

	memset(out, 0, sizeof(*out));
	if (!s->card)
		return 0;
	ret = gc573_card_fields(s->card, out, &text);
	free(text);
	if (ret)
		return gc573_fail(s, GC573_FAILED_ERROR, ret, "%s", strerror(-ret));
	return 0;
}

static void gc573_log_text(int priority, const char *mode, const char *text)
{
	const char *line, *end;

	for (line = text; *line; line = *end ? end + 1 : end) {
		end = strchrnul(line, '\n');
		if (end > line)
			gc573_log(priority, "%s: %.*s", mode, (int)(end - line), line);
	}
}

/* The phase a deferred capture load continues at, from the checkpoint. */
static int gc573_handoff_phase(struct gc573_startup *s, unsigned int *phase)
{
	struct gc573_checkpoint checkpoint;
	int ret = gc573_startup_read_checkpoint(s, &checkpoint);

	if (ret < 0)
		return ret;
	if (!ret || !checkpoint.pending || checkpoint.next < 6 || checkpoint.next > 18)
		return gc573_fail(s, GC573_FAILED_ERROR, -EPERM, "No checked deferred startup handoff");
	*phase = checkpoint.next;
	return 0;
}

static int gc573_require(struct gc573_startup *s, const char *mode, const struct gc573_fields *data,
			 const struct gc573_expect *expected)
{
	size_t i;

	for (; expected && expected->key; expected++) {
		const char *value = gc573_fields_get(data, expected->key);

		if (value && !strcmp(value, expected->value))
			continue;
		for (i = 0; i < data->count; i++)
			gc573_log(LOG_INFO, "%s: %s=%s", mode, data->items[i].key, data->items[i].value);
		return gc573_fail(s, GC573_FAILED_STEP, -EIO, "%s: expected %s, got %s",
				  expected->key, expected->value, value ? value : "missing");
	}
	return 0;
}

/* Load with the options of load mode MODE ("--receiver-id"), read the
 * status into DATA (freed by the caller) and check EXPECTED in it.
 */
static int gc573_step(struct gc573_startup *s, const char *mode,
		      const struct gc573_expect *expected, struct gc573_fields *data)
{
	const struct gc573_load_mode *m = gc573_find_mode(mode + 2);
	struct gc573_options options;
	struct gc573_card *card;
	unsigned int phase = 0;
	char *text;
	int ret;

	memset(data, 0, sizeof(*data));
	if (!m)
		return gc573_fail(s, GC573_FAILED_ERROR, -EINVAL, "%s: unknown mode", mode);
	if (m->flags & GC573_LOAD_DEFERRED) {
		if (gc573_handoff_phase(s, &phase))
			return -1;
		if ((m->flags & GC573_LOAD_144HZ) && phase != 6)
			return gc573_fail(s, GC573_FAILED_ERROR, -EPERM,
					  "Experimental input requires the checked phase6 cold handoff.");
	}
	gc573_mode_options(m, phase, &options);
	gc573_unload(s);
	gc573_log(LOG_INFO, "Loading %s", mode);
	ret = gc573_card_load(s->hw, &options, &card);
	if (ret)
		return gc573_fail(s, GC573_FAILED_ERROR, ret, "%s: card load failed: %s (%d)",
				  mode, strerror(-ret), ret);
	ret = gc573_card_fields(card, data, &text);
	if (options.capture_video)
		s->card = card;
	else
		gc573_card_unload(card);
	if (ret)
		return gc573_fail(s, GC573_FAILED_ERROR, ret, "%s: %s", mode, strerror(-ret));
	gc573_log_text(LOG_DEBUG, mode, text);
	free(text);
	return gc573_require(s, mode, data, expected);
}

static int gc573_step_only(struct gc573_startup *s, const char *mode,
			   const struct gc573_expect *expected)
{
	struct gc573_fields data;
	int ret = gc573_step(s, mode, expected, &data);

	gc573_fields_free(&data);
	return ret;
}

#define EXPECT(...) ((const struct gc573_expect[]){ __VA_ARGS__, { NULL, NULL } })

/* ---- Waits ------------------------------------------------------------- */

typedef bool (*gc573_predicate)(const struct gc573_fields *data);

/* Read-only observations: never replay GPIO/reset/calibration while waiting. */
static int gc573_poll(struct gc573_startup *s, const char *mode,
		      const struct gc573_expect *expected, gc573_predicate predicate,
		      const char *description)
{
	unsigned int attempt;

	for (attempt = 0; attempt < 10; attempt++) {
		struct gc573_fields data;
		bool done;

		if (gc573_step(s, mode, expected, &data)) {
			gc573_fields_free(&data);
			return -1;
		}
		done = predicate(&data);
		gc573_fields_free(&data);
		if (done)
			return 0;
		if (attempt != 9)
			gc573_startup_sleep_ms(1000);
	}
	return gc573_fail(s, GC573_FAILED_WAIT, 0, "%s", description);
}

static bool gc573_splitter_powered(const struct gc573_fields *data)
{
	return gc573_fields_number(data, "splitter_link_rx13") & 1;
}

static bool gc573_splitter_locked(const struct gc573_fields *data)
{
	return (gc573_fields_number(data, "splitter_link_tx1_reg03") & 7) == 7 &&
	       (gc573_fields_number(data, "splitter_link_rx13") & 0x10) &&
	       (gc573_fields_number(data, "splitter_link_rx19") & 0x80);
}

int gc573_startup_wait_splitter(struct gc573_startup *s, bool power_only)
{
	return gc573_poll(s, "--splitter-link-status",
			  EXPECT({ "splitter_link_error", "0" }, { "splitter_link_complete", "1" }),
			  power_only ? gc573_splitter_powered : gc573_splitter_locked,
			  power_only ? "Waiting for HDMI source power" : "Waiting for HDMI link lock");
}

static bool gc573_receiver_powered(const struct gc573_fields *data)
{
	return gc573_equal(data, "port0_5v", "1");
}

static bool gc573_receiver_locked(const struct gc573_fields *data)
{
	return gc573_equal(data, "port0_clock_valid", "1") && gc573_equal(data, "scdt", "1");
}

static int gc573_wait_receiver(struct gc573_startup *s, bool power_only)
{
	return gc573_poll(s, "--receiver-status", EXPECT({ "signal_error", "0" }),
			  power_only ? gc573_receiver_powered : gc573_receiver_locked,
			  power_only ? "Waiting for receiver source power" :
				       "Waiting for capture receiver lock");
}

/* ---- Startup sequence --------------------------------------------------- */

struct gc573_phase {
	const char *mode;
	const struct gc573_expect *expected;
};

/* Advance only after each checked operation succeeds. Wait stages can be resumed. */
static const struct gc573_phase gc573_phases[GC573_STARTUP_PHASES] = {
	{ "--receiver-id", EXPECT({ "block_error", "0" }, { "receiver_setup_complete", "1" }) },
	{ "--receiver-init", EXPECT({ "init_error", "0" }, { "init_table_complete", "1" }) },
	{ "--receiver-calibrate", EXPECT({ "cal_error", "0" }, { "cal_completion_seen", "1" },
					 { "cal_cleanup_complete", "1" }) },
	{ "--splitter-startup", EXPECT({ "splitter_error", "0" }, { "splitter_start_complete", "1" }) },
	{ "--splitter-prepare", EXPECT({ "splitter_prepare_error", "0" },
				       { "splitter_prepare_complete", "1" }) },
	{ "--splitter-tx-finish", EXPECT({ "splitter_ports_error", "0" },
					 { "splitter_ports_tail_complete", "1" }) },
	{ "wait-receiver-power", NULL },
	{ "--receiver-input", EXPECT({ "input_error", "0" }, { "input_setup_complete", "1" },
				     { "input_hpd_verified", "1" }) },
	{ "wait-source-power", NULL },
	{ "--splitter-input", EXPECT({ "splitter_hpd_error", "0" },
				     { "splitter_hpd_setup_complete", "1" }) },
	{ "--splitter-edid-enable", EXPECT({ "splitter_hpd_error", "0" },
					   { "splitter_ddc_configured", "1" }) },
	{ "wait-link", NULL },
	{ "--splitter-port1-activate", EXPECT({ "splitter_hpd_error", "0" },
					      { "splitter_hpd_setup_complete", "1" }) },
	{ "wait-link", NULL },
	{ "--splitter-port1-output", EXPECT({ "splitter_video_error", "0" },
					    { "splitter_video_output_enabled", "1" }) },
	{ "wait-receiver", NULL },
	{ "--receiver-output", EXPECT({ "receiver_video_error", "0" },
				      { "receiver_video_output_enabled", "1" }) },
	{ "wait-fpga", NULL },
};

static const struct gc573_expect *const gc573_capture_expected =
	EXPECT({ "capture_error", "0" }, { "capture_video_registered", "1" },
	       { "led_error", "0" }, { "led_rgb_complete", "1" });
static const struct gc573_expect *const gc573_passthrough_expected =
	EXPECT({ "capture_video_registered", "1" }, { "passthrough_only", "1" },
	       { "led_error", "0" }, { "led_rgb_complete", "1" });
static const struct gc573_expect *const gc573_capture_wait_expected =
	EXPECT({ "capture_error", "0" }, { "capture_video_registered", "1" },
	       { "led_error", "0" }, { "led_rgb_complete", "1" }, { "hdmi_deferred", "1" });

static int gc573_run_phase(struct gc573_startup *s, const struct gc573_phase *phase,
			   struct gc573_fields *data)
{
	memset(data, 0, sizeof(*data));
	if (!strcmp(phase->mode, "wait-link"))
		return gc573_startup_wait_splitter(s, false);
	if (!strcmp(phase->mode, "wait-source-power"))
		return gc573_startup_wait_splitter(s, true);
	if (!strcmp(phase->mode, "wait-receiver-power"))
		return gc573_wait_receiver(s, true);
	if (!strcmp(phase->mode, "wait-receiver"))
		return gc573_wait_receiver(s, false);
	if (!strcmp(phase->mode, "wait-fpga"))
		return gc573_poll(s, "--fpga-status", NULL, gc573_startup_input_ready,
				  "Waiting for supported 720p/1080p FPGA input");
	return gc573_step(s, phase->mode, phase->expected, data);
}

/* Leaving passthrough or scaled mode: relock the splitter once and hand the
 * receiver/input sequence to the HDMI worker.
 */
static int gc573_capture_handoff(struct gc573_startup *s, const struct gc573_fields *current)
{
	struct gc573_fields board;
	long long gpio;
	/* Phase 7 can reject a newly selected source format after restoring
	 * bank zero and before output programming. This is not a bus failure.
	 */
	bool rejected_format = gc573_fields_number(current, "external_error") == -95 &&
		gc573_fields_number(current, "external_video_phase") == 7 &&
		gc573_fields_number(current, "external_video_last_reg") == 0x13 &&
		(gc573_equal(current, "external_video_expected", "0") ||
		 gc573_equal(current, "external_video_expected", "0x00")) &&
		(gc573_equal(current, "external_video_observed", "0") ||
		 gc573_equal(current, "external_video_observed", "0x00")) &&
		gc573_fields_number(current, "external_last_status") == 4;

	if ((gc573_fields_number(current, "external_error") && !rejected_format) ||
	    gc573_fields_number(current, "external_phase") != 3)
		return gc573_fail(s, GC573_FAILED_ERROR, -EPERM,
				  "Passthrough initialization did not finish; inspect diagnostics before switching");
	/* Leaving a high TMDS ratio needs receiver relocking, not just SRAM
	 * restoration. Use the existing checked splitter startup once, then
	 * hand off the established receiver/input sequence to the worker.
	 */
	if (gc573_startup_save_checkpoint(s, 5, true) ||
	    gc573_step_only(s, "--splitter-tx-finish",
			    EXPECT({ "splitter_ports_error", "0" }, { "splitter_ports_tail_complete", "1" })) ||
	    gc573_step_only(s, "--splitter-link-status",
			    EXPECT({ "splitter_link_error", "0" }, { "splitter_link_complete", "1" })))
		return -1;
	if (gc573_step(s, "--board-state", NULL, &board)) {
		gc573_fields_free(&board);
		return -1;
	}
	gpio = gc573_fields_number(&board, "bar0[0x00000040]");
	gc573_fields_free(&board);
	if (gpio == 0 || gpio == 0xffffffff || gpio == 0xeeeeeeee)
		return gc573_fail(s, GC573_FAILED_ERROR, -ENODEV,
				  "Invalid board state during capture handoff");
	/* GPIO HPD bit 2 means the internal receiver already completed input
	 * setup; its DDC preflight deliberately forbids repeating that phase.
	 */
	if (gc573_startup_save_checkpoint(s, gpio & 4 ? 9 : 6, true) ||
	    gc573_step_only(s, "--capture-wait", gc573_capture_wait_expected))
		return -1;
	gc573_log(LOG_INFO, "Capture devices restored; HDMI is reacquiring the 1080p signal.");
	return 0;
}

static int gc573_cold_start(struct gc573_startup *s, bool passthrough,
			    bool experimental_144hz, bool scaled)
{
	struct gc573_checkpoint checkpoint;
	struct gc573_fields data;
	unsigned int index;
	int ret;

	if (gc573_step(s, "--board-state", NULL, &data)) {
		gc573_fields_free(&data);
		return -1;
	}
	ret = gc573_equal(&data, "bar0[0x00000040]", "0x0001f850");
	gc573_fields_free(&data);
	if (ret) {
		index = 0;
		if (gc573_startup_save_checkpoint(s, index, false))
			return -1;
	} else {
		ret = gc573_startup_read_checkpoint(s, &checkpoint);
		if (ret < 0)
			return -1;
		if (!ret)
			return gc573_fail(s, GC573_FAILED_ERROR, -EPERM,
					  "Partially initialized card without a startup checkpoint; refusing cold resets");
		if (checkpoint.pending)
			return gc573_fail(s, GC573_FAILED_ERROR, -EPERM,
					  "A hardware-writing startup phase was interrupted; automatic replay refused");
		index = checkpoint.next;
		gc573_log(LOG_INFO, "Resuming checked startup at phase %u", index);
	}
	for (; index < GC573_STARTUP_PHASES; index++) {
		const struct gc573_phase *phase = &gc573_phases[index];

		if (index >= 6) {
			/* Devices and RGB are independent of the source. The worker
			 * continues the remaining phases without unloading open nodes.
			 */
			if (experimental_144hz && index != 6)
				return gc573_fail(s, GC573_FAILED_ERROR, -EPERM,
						  "Experimental cold handoff requires checked phase6, not a later checkpoint");
			if (gc573_startup_save_checkpoint(s, index, true))
				return -1;
			if (experimental_144hz)
				ret = gc573_step_only(s, "--capture-wait-144hz",
					EXPECT({ "capture_error", "0" }, { "capture_video_registered", "1" },
					       { "led_error", "0" }, { "led_rgb_complete", "1" },
					       { "hdmi_deferred", "1" }, { "scaled_capture", "1" },
					       { "capture_experimental_144hz", "1" }));
			else if (passthrough)
				ret = gc573_step_only(s, "--passthrough-video", gc573_passthrough_expected);
			else if (scaled && index == 6)
				/* Load scaled capture once; the worker finishes HDMI setup
				 * whenever the source appears, so no reload is needed later.
				 */
				ret = gc573_step_only(s, "--capture-wait-scaled",
					EXPECT({ "capture_error", "0" }, { "capture_video_registered", "1" },
					       { "led_error", "0" }, { "led_rgb_complete", "1" },
					       { "hdmi_deferred", "1" }, { "scaled_capture", "1" }));
			else
				ret = gc573_step_only(s, "--capture-wait", gc573_capture_wait_expected);
			if (ret)
				return -1;
			gc573_log(LOG_INFO, "GC573 devices and RGB are ready; HDMI setup continues in the background.");
			return 1;
		}
		if (gc573_startup_save_checkpoint(s, index, !strncmp(phase->mode, "--", 2)))
			return -1;
		ret = gc573_run_phase(s, phase, &data);
		if (ret && s->failure == GC573_FAILED_STEP &&
		    gc573_startup_safe_link_race(phase->mode, &data)) {
			gc573_fields_free(&data);
			if (gc573_startup_save_checkpoint(s, index, false))
				return -1;
			return gc573_fail(s, GC573_FAILED_WAIT, 0, "HDMI link changed before output setup");
		}
		gc573_fields_free(&data);
		if (ret || gc573_startup_save_checkpoint(s, index + 1, false))
			return -1;
	}
	return 0;
}

static int gc573_initialize(struct gc573_startup *s, bool passthrough,
			    bool experimental_144hz, bool scaled)
{
	struct gc573_fields current, data;
	bool input;
	int ret;

	if (gc573_current(s, &current))
		return -1;
	if (experimental_144hz && gc573_fields_number(&current, "capture_video_registered")) {
		if (!gc573_fields_number(&current, "capture_experimental_144hz"))
			ret = gc573_fail(s, GC573_FAILED_ERROR, -EBUSY,
					 "A different capture profile is already loaded; do not replace an active device");
		else if (gc573_fields_number(&current, "hdmi_error") ||
			 gc573_fields_number(&current, "combined_error"))
			ret = gc573_fail(s, GC573_FAILED_ERROR, -EPERM,
					 "Experimental input initialization stopped; automatic replay refused");
		else if (!gc573_startup_ready(&current))
			ret = gc573_fail(s, GC573_FAILED_ERROR, -EIO,
					 "Experimental capture device is not healthy; inspect diagnostics");
		else {
			gc573_log(LOG_INFO, "Experimental input-only capture is already loaded; preserving the device.");
			ret = 0;
		}
		gc573_fields_free(&current);
		return ret;
	}
	if (gc573_startup_ready(&current) && !gc573_fields_number(&current, "scaled_capture") &&
	    !!gc573_fields_number(&current, "passthrough_only") == passthrough) {
		gc573_fields_free(&current);
		/* Keep the guard against reloading an interrupted writing phase
		 * until the HDMI worker has completed; restarting the daemon is safe.
		 */
		if (gc573_current(s, &current))
			return -1;
		ret = 0;
		if (!gc573_fields_get(&current, "hdmi_ready") || gc573_equal(&current, "hdmi_ready", "1"))
			ret = gc573_startup_clear_checkpoint(s);
		gc573_fields_free(&current);
		if (ret)
			return -1;
		gc573_log(LOG_INFO, "GC573 requested mode and RGB are already loaded; preserving the open device.");
		return 0;
	}
	if (passthrough && gc573_startup_ready(&current)) {
		gc573_fields_free(&current);
		return gc573_step_only(s, "--passthrough-video", gc573_passthrough_expected);
	}
	if (!passthrough && (gc573_fields_number(&current, "passthrough_only") ||
			     gc573_fields_number(&current, "scaled_capture"))) {
		ret = gc573_capture_handoff(s, &current);
		gc573_fields_free(&current);
		return ret;
	}
	gc573_fields_free(&current);
	if (gc573_step(s, "--fpga-status", NULL, &data)) {
		gc573_fields_free(&data);
		return -1;
	}
	input = gc573_startup_input_ready(&data);
	gc573_fields_free(&data);
	if (!input) {
		ret = gc573_cold_start(s, passthrough, experimental_144hz, scaled);
		if (ret)
			return ret < 0 ? -1 : 0;
	}
	if (passthrough)
		ret = gc573_step_only(s, "--passthrough-video", gc573_passthrough_expected);
	else
		ret = gc573_step_only(s, "--capture-video", gc573_capture_expected);
	if (ret || gc573_startup_clear_checkpoint(s))
		return -1;
	gc573_log(LOG_INFO, "GC573 native capture and RGB lighting are ready.");
	return 0;
}

static int gc573_initialize_scaled(struct gc573_startup *s)
{
	struct gc573_fields current;
	bool scaled, hdmi_ready;
	int ret;

	if (gc573_current(s, &current))
		return -1;
	if (gc573_fields_number(&current, "scaled_capture")) {
		ret = 0;
		if (gc573_fields_number(&current, "combined_error") ||
		    gc573_fields_number(&current, "external_error"))
			ret = gc573_fail(s, GC573_FAILED_ERROR, -EIO,
					 "Scaled capture stopped; inspect its diagnostics before retrying");
		else
			gc573_log(LOG_INFO, "Scaled capture is already loaded; preserving the device.");
		gc573_fields_free(&current);
		return ret;
	}
	gc573_fields_free(&current);
	if (gc573_initialize(s, false, false, true))
		return -1;
	if (!s->card)
		return gc573_fail(s, GC573_FAILED_ERROR, -ENODEV, "No capture device is loaded");
	if (gc573_current(s, &current))
		return -1;
	scaled = gc573_fields_number(&current, "scaled_capture");
	hdmi_ready = gc573_equal(&current, "hdmi_ready", "1");
	gc573_fields_free(&current);
	if (scaled)
		return 0;	/* A cold start loaded scaled capture directly. */
	/* A capture-mode device that was already loaded is switched once HDMI is up. */
	if (!hdmi_ready)
		return gc573_fail(s, GC573_FAILED_WAIT, 0,
				  "Waiting for the initial HDMI setup before enabling scaled capture");
	return gc573_step_only(s, "--scaled-video",
		EXPECT({ "capture_video_registered", "1" }, { "scaled_capture", "1" },
		       { "capture_error", "0" }, { "led_error", "0" }));
}

/* ---- Interface ---------------------------------------------------------- */

struct gc573_startup *gc573_startup_create(struct gc573_hw *hw, const char *state_dir,
	void (*before_unload)(void *ctx), void *ctx)
{
	struct gc573_startup *s = calloc(1, sizeof(*s));

	if (!s)
		return NULL;
	s->state_dir = strdup(state_dir);
	if (!s->state_dir) {
		free(s);
		return NULL;
	}
	s->hw = hw;
	s->before_unload = before_unload;
	s->ctx = ctx;
	return s;
}

static int gc573_finish(struct gc573_startup *s, int ret)
{
	if (!ret)
		return 0;
	if (s->failure == GC573_FAILED_WAIT) {
		gc573_log(LOG_NOTICE, "GC573 startup waiting: %s (temporary).", s->message);
		return GC573_STARTUP_WAITING;
	}
	gc573_log(LOG_ERR, "GC573 startup stopped: %s", s->message);
	return s->error < 0 ? s->error : -EIO;
}

int gc573_startup_run(struct gc573_startup *s, enum gc573_mode mode)
{
	struct gc573_fields current;
	int ret;

	if (gc573_startup_prepare(s))
		return gc573_finish(s, -1);
	if (s->card && mode != GC573_MODE_EXPERIMENTAL_144HZ) {
		if (gc573_current(s, &current))
			return gc573_finish(s, -1);
		if (gc573_startup_reload_needed(mode, &current))
			gc573_log(LOG_INFO, "Starting %s mode replaces the loaded capture device",
				  gc573_mode_name(mode));
		gc573_fields_free(&current);
	}
	switch (mode) {
	case GC573_MODE_SCALED:
		ret = gc573_initialize_scaled(s);
		break;
	case GC573_MODE_PASSTHROUGH:
		ret = gc573_initialize(s, true, false, false);
		break;
	case GC573_MODE_EXPERIMENTAL_144HZ:
		ret = gc573_initialize(s, false, true, false);
		break;
	case GC573_MODE_CAPTURE:
		ret = gc573_initialize(s, false, false, false);
		break;
	default:
		ret = gc573_fail(s, GC573_FAILED_ERROR, -EINVAL, "Unknown mode");
		break;
	}
	return gc573_finish(s, ret);
}

int gc573_startup_probe(struct gc573_startup *s, const char *name, FILE *out)
{
	const struct gc573_load_mode *m = gc573_find_mode(name);
	struct gc573_options options;
	struct gc573_card *card;
	int ret;

	if (!m || !(m->flags & GC573_LOAD_PROBE))
		return -EINVAL;
	if (s->card) {
		gc573_log(LOG_ERR, "The capture device is loaded; %s would replace it", name);
		return -EBUSY;
	}
	gc573_mode_options(m, 0, &options);
	gc573_log(LOG_INFO, "Loading --%s", name);
	ret = gc573_card_load(s->hw, &options, &card);
	if (ret) {
		gc573_log(LOG_ERR, "--%s: card load failed: %s (%d)", name, strerror(-ret), ret);
		return ret;
	}
	gc573_card_status(card, out);
	if (m->note)
		fprintf(out, "%s\n", m->note);
	gc573_card_unload(card);
	return 0;
}

struct gc573_card *gc573_startup_card(struct gc573_startup *s)
{
	return s->card;
}

void gc573_startup_destroy(struct gc573_startup *s)
{
	if (!s)
		return;
	gc573_unload(s);
	free(s->state_dir);
	free(s);
}
